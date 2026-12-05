#include "compiled_module_archive.h"
#include "gti/compiled_interface_names.h"
#include "gti/llvm_backend.h"
#include "sha256.h"
#include <charconv>

namespace lang::driver::compiled_module {
std::string hash(std::string_view bytes) {
  Sha256 h;
  h.update(bytes);
  return h.finishHex();
}
void field(std::string &out, std::string_view bytes) {
  out += std::to_string(bytes.size());
  out += ':';
  out += bytes;
}
std::string_view takeField(std::string_view &bytes, std::size_t limit) {
  const auto colon = bytes.find(':');
  std::size_t size = 0;
  if (colon == bytes.npos || colon == 0 || colon > 8)
    throw std::invalid_argument("malformed callable interface field");
  const auto [end, error] =
      std::from_chars(bytes.data(), bytes.data() + colon, size);
  if (error != std::errc{} || end != bytes.data() + colon || size > limit ||
      size > bytes.size() - colon - 1)
    throw std::invalid_argument("malformed callable interface field");
  bytes.remove_prefix(colon + 1);
  const auto result = bytes.substr(0, size);
  bytes.remove_prefix(size);
  return result;
}
void appendEmbeddedInputs(std::string &identity,
                          std::span<const EmbeddedFile> files) {
  field(identity, std::to_string(files.size()));
  for (const auto &file : files) {
    field(identity, std::to_string(file.keyword.position));
    field(identity, std::to_string(file.storageOffset));
    field(identity, file.spelling);
    field(identity, file.bytes ? hash(*file.bytes) : "missing");
  }
}
std::string moduleSourceIdentity(std::string_view source,
                                 const SourceUnit &unit) {
  auto digest = hash(source);
  if (unit.embeddedFiles.empty())
    return digest;
  std::string material = "gti.module-source-with-embedded-inputs.1";
  field(material, digest);
  appendEmbeddedInputs(material, unit.embeddedFiles);
  return hash(material);
}
// A producer verifies all its concrete source bodies. A consumer may schedule
// those bodies on demand only when the producer's entire visible input closure
// is the same. Incoming imports from the new app are intentionally irrelevant.
std::string packageBodyContext(const CompilationRequest &request,
                               const CompilationInputs &inputs,
                               SourceUnitId root) {
  const auto &graph = inputs.sourceGraph;
  std::vector<SourceUnitId> pending{root};
  std::map<std::string, std::string> rows;
  std::set<SourceUnitId> seen;
  for (const auto &unit : graph.sourceUnits())
    if (unit.prelude)
      pending.push_back(unit.id);
  while (!pending.empty()) {
    auto id = pending.back();
    pending.pop_back();
    if (!seen.insert(id).second)
      continue;
    const auto *unit = graph.findUnit(id);
    if (!unit)
      return {};
    const auto name = unit->path.string();
    const auto *source = inputs.sources.find(name);
    if (!source || unit->compiledScalarInterface || unit->compiledTemplate)
      return {};
    std::string row;
    field(row, moduleSourceIdentity(*source, *unit));
    field(row, unit->packageIdentity.value_or(""));
    field(row, unit->standardLibraryName.value_or(""));
    field(row, std::to_string(static_cast<unsigned>(unit->role)));
    if (const auto *module = graph.findModule(graph.moduleForUnit(id))) {
      field(row, module->ownerIdentity);
      field(row, module->name);
    }
    // The loader applies cfg before parsing. Preserve positions and kinds as
    // well as spellings so identical text under different flags cannot alias.
    if (unit->tokens)
      for (const auto &token : *unit->tokens) {
        field(row, std::to_string(static_cast<unsigned>(token.kind)));
        field(row, std::to_string(token.position));
        field(row, token.lexeme);
      }
    for (const auto &edge : graph.dependencyEdges())
      if (edge.source == id) {
        field(row, std::to_string(static_cast<unsigned>(edge.kind)));
        field(row, graph.findUnit(edge.target)->path.string());
        pending.push_back(edge.target);
      }
    for (const auto &link : graph.moduleImplementations()) {
      SourceUnitId other = 0;
      if (link.interfaceUnit == id)
        other = link.implementationUnit;
      if (link.implementationUnit == id)
        other = link.interfaceUnit;
      if (!other)
        continue;
      field(row, graph.findUnit(other)->path.string());
      pending.push_back(other);
    }
    rows.emplace(name, hash(row));
  }
  std::string bytes = "gti.package-body-closure.1";
  field(bytes, compileLimitsIdentity(request.compileLimits()));
  for (const auto &[name, digest] : rows) {
    field(bytes, name);
    field(bytes, digest);
  }
  return hash(bytes);
}

std::string encodePackage(const PackageArchive &archive) {
  std::string bytes(packageMagic);
  field(bytes, archive.module);
  field(bytes, archive.checkedClosure);
  for (const auto &[name, source] : archive.sources) {
    field(bytes, name);
    field(bytes, source);
  }
  field(bytes, "");
  for (const auto &symbol : archive.symbols)
    field(bytes, symbol);
  return bytes;
}

PackageArchive readPackage(const LibraryBundle &bundle) {
  auto bytes = std::string_view(bundle.interfaceMetadata);
  if (!bundle.packageCode || !bytes.starts_with(packageMagic) ||
      bundle.templateOnly || !bundle.optimizationBodies.empty() ||
      bundle.objects.size() != 1 || bundle.objects.front().name != "package.o")
    throw std::invalid_argument("invalid compiled package envelope");
  bytes.remove_prefix(packageMagic.size());
  PackageArchive result;
  result.module = takeField(bytes);
  result.checkedClosure = takeField(bytes);
  if (!result.checkedClosure.empty() &&
      (result.checkedClosure.size() != 64 ||
       result.checkedClosure.find_first_not_of("0123456789abcdef") !=
           std::string::npos))
    throw std::invalid_argument("invalid package body verification digest");
  for (;;) {
    std::filesystem::path name(takeField(bytes));
    if (name.empty())
      break;
    if (name.is_absolute() || name.lexically_normal() != name ||
        *name.begin() == ".." || name.extension() != ".gti" ||
        result.sources.size() >= 4096 ||
        !result.sources
             .emplace(name.generic_string(),
                      takeField(bytes, libraryBundleTemplateInterfaceLimit))
             .second)
      throw std::invalid_argument("invalid compiled package source inventory");
  }
  while (!bytes.empty()) {
    auto symbol = takeField(bytes);
    if (!symbol.starts_with(compiledModuleFunctionPrefix) ||
        symbol.size() != compiledModuleFunctionPrefix.size() + 64 ||
        symbol.substr(compiledModuleFunctionPrefix.size())
                .find_first_not_of("0123456789abcdef") !=
            std::string_view::npos ||
        result.symbols.size() >= 4096 || !result.symbols.emplace(symbol).second)
      throw std::invalid_argument(
          "invalid compiled package function inventory");
  }
  if (result.sources.empty())
    throw std::invalid_argument("empty compiled package source inventory");
  return result;
}

const SourceOwnerDescriptor &packageOwner(const SourceGraph &graph,
                                          const CompiledLibraryTarget &target) {
  const auto *entry = graph.findUnit(graph.entryUnit());
  const auto *owner = entry && graph.sourceOwners()
                          ? graph.sourceOwners()->ownerForPath(entry->path)
                          : nullptr;
  if (!owner || owner->name != target.package || !entry->moduleDeclaration)
    throw std::invalid_argument(
        "a package library requires a registered module root");
  return *owner;
}

PackageArchive snapshotPackage(const CompilationInputs &inputs,
                               const CompiledLibraryTarget &target,
                               const std::string &identity,
                               LlvmPackageCode &code,
                               std::vector<std::filesystem::path> &files) {
  const auto &graph = inputs.sourceGraph;
  const auto &owner = packageOwner(graph, target);
  PackageArchive archive;
  archive.module = graph.findUnit(graph.entryUnit())->moduleDeclaration->lexeme;
  for (const auto &unit : graph.sourceUnits()) {
    if (unit.role != SourceUnitRole::Application ||
        unit.packageIdentity != owner.identity)
      continue;
    const auto name = unit.path.lexically_relative(owner.packageRoot);
    const auto *source = inputs.sources.find(unit.path.string());
    if (!source || name.empty() || name.is_absolute() ||
        *name.begin() == ".." || name.extension() != ".gti")
      throw std::invalid_argument("unowned compiled package source");
    archive.sources.emplace(name.generic_string(), *source);
    code.sourceScopes.emplace(unit.id, identity);
    files.push_back(unit.path);
  }
  if (archive.sources.empty())
    throw std::invalid_argument("empty compiled package");
  return archive;
}
} // namespace lang::driver::compiled_module
