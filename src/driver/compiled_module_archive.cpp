#include "compiled_module_archive.h"
#include "gti/compiled_interface_names.h"
#include "gti/compiled_template_body.h"
#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/llvm_backend.h"
#include "gti/module_name.h"
#include "gti/region_link_records.h"
#include "sha256.h"
#include <algorithm>
#include <charconv>
#include <limits>
#include <mutex>

namespace lang::driver::compiled_module {
std::string hash(std::string_view bytes) {
  Sha256 h;
  h.update(bytes);
  return h.finishHex();
}
void field(std::string &out, std::string_view bytes) {
  char digits[std::numeric_limits<std::size_t>::digits10 + 2];
  auto end = std::to_chars(digits, digits + sizeof(digits), bytes.size()).ptr;
  *end++ = ':';
  out.append(digits, end);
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
PackageBodyContext packageBodyContext(const CompilationRequest &request,
                                      const CompilationInputs &inputs,
                                      std::vector<SourceUnitId> pending,
                                      bool relocateOwner,
                                      PackageBodyRows *shared) {
  if (pending.empty())
    return {};
  const auto &graph = inputs.sourceGraph;
  const auto *root = graph.findUnit(pending.front());
  if (!root)
    return {};
  // Only the archive's own source tree can move. Keep all other dependency
  // identities, compiler inputs, active tokens and directed edges exact.
  const auto local = [&](const SourceUnit &u) {
    return relocateOwner && root->packageIdentity && u.packageRelativePath &&
           u.packageIdentity == root->packageIdentity;
  };
  // The standard library is a toolchain input named by its module, wherever
  // this toolchain keeps it. Its rows still hold its exact contents.
  const auto pathKey = [&](const SourceUnit &u) {
    if (graph.isCompilerTrusted(u.id)) {
      if (u.standardLibraryName)
        return "@std/" + *u.standardLibraryName;
      if (u.prelude)
        return std::string("@std");
    }
    return local(u) ? "@self/" + *u.packageRelativePath : u.path.string();
  };
  std::map<std::string, std::string> rows;
  std::set<SourceUnitId> seen;
  std::set<std::string> preludes;
  for (const auto &unit : graph.sourceUnits())
    if (unit.prelude) {
      pending.push_back(unit.id);
      preludes.insert(pathKey(unit));
    }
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
    std::string *known =
        shared && !relocateOwner ? &(*shared)[unit->id] : nullptr;
    const bool hashed = known && !known->empty();
    if (!hashed)
      field(row, moduleSourceIdentity(*source, *unit));
    field(row, local(*unit) ? "@self" : unit->packageIdentity.value_or(""));
    field(row, unit->standardLibraryName.value_or(""));
    field(row, std::to_string(static_cast<unsigned>(unit->role)));
    if (const auto *module = graph.findModule(graph.moduleForUnit(id))) {
      field(row, local(*unit) ? "@self" : module->ownerIdentity);
      field(row, module->name);
    }
    // The loader applies cfg before parsing. Preserve positions and kinds as
    // well as spellings so identical text under different flags cannot alias.
    if (unit->tokens && !hashed) {
      const auto number = [&](std::size_t value) {
        char digits[std::numeric_limits<std::size_t>::digits10 + 1];
        const auto end =
            std::to_chars(digits, digits + sizeof(digits), value).ptr;
        field(row, {digits, static_cast<std::size_t>(end - digits)});
      };
      row.reserve(row.size() + unit->tokens->size() * 24);
      for (const auto &token : *unit->tokens) {
        number(static_cast<unsigned>(token.kind));
        number(token.position);
        field(row, token.lexeme);
      }
    }
    for (const auto &edge : graph.dependencyEdges())
      if (edge.source == id) {
        field(row, std::to_string(static_cast<unsigned>(edge.kind)));
        field(row, pathKey(*graph.findUnit(edge.target)));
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
      field(row, pathKey(*graph.findUnit(other)));
      pending.push_back(other);
    }
    auto digest = hashed ? *known : hash(row);
    if (known)
      *known = digest;
    if (!rows.emplace(pathKey(*unit), std::move(digest)).second)
      return {};
  }
  // Direct imports can omit the umbrella module. Bind each row to the
  // configuration and implicit roots as well as its explicit outgoing edges.
  // Matching *all* rows in the transitive walk then covers cycles too.
  PackageBodyContext result;
  const auto limits = compileLimitsIdentity(request.compileLimits());
  std::string context = "gti.package-body-unit.1";
  field(context, limits);
  for (const auto &name : preludes)
    field(context, name);
  const auto prefix = hash(context);
  std::string bytes = "gti.package-body-closure.1";
  field(bytes, limits);
  for (const auto &[name, digest] : rows) {
    field(bytes, name);
    field(bytes, digest);
    result.units.insert(hash(prefix + name + digest));
  }
  result.closure = std::move(seen);
  result.digest = hash(bytes);
  return result;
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
  field(bytes, archive.version);
  field(bytes, archive.sourceRoot);
  for (const auto &[name, path] : archive.modules) {
    field(bytes, name);
    field(bytes, path);
  }
  field(bytes, "");
  for (const auto &[name, paths] : archive.implementations)
    for (const auto &path : paths) {
      field(bytes, name);
      field(bytes, path);
    }
  field(bytes, "");
  for (const auto &[alias, dep] : archive.dependencies) {
    field(bytes, alias);
    field(bytes, dep.name);
    field(bytes, dep.version);
  }
  field(bytes, "");
  for (const auto &[name, contents] : archive.assets) {
    field(bytes, name);
    field(bytes, contents);
  }
  field(bytes, "");
  const auto checkedBegin = bytes.size();
  field(bytes, archive.nativeClosure);
  for (const auto &[function, retention] : archive.retentions) {
    field(bytes, function);
    field(bytes, retention);
  }
  field(bytes, "");
  for (const auto &[symbol, relations] : archive.relations) {
    field(bytes, symbol);
    field(bytes, encodeRegionRelations(relations));
  }
  field(bytes, "");
  for (const auto &[function, effects] : archive.storage) {
    field(bytes, function);
    for (const auto &[root, write] : effects) {
      field(bytes, root);
      field(bytes, write ? "w" : "r");
    }
    field(bytes, "");
  }
  field(bytes, "");
  for (const auto &unit : archive.checkedUnits)
    field(bytes, unit);
  field(bytes, "");
  field(bytes, archive.verifiedBodies);
  field(bytes, archive.hirExpressions);
  for (const auto &[key, program] : archive.stagedPrograms) {
    field(bytes, key);
    field(bytes, program);
  }
  field(bytes, "");
  for (const auto &[path, functions] : archive.checkedFunctions) {
    field(bytes, path);
    for (const auto &[offset, function] : functions) {
      field(bytes, std::to_string(offset));
      // Bit 0: the C thread runtime requirement; bit 1: a native entry; bit 2:
      // one that may access program storage.
      field(bytes, std::to_string(int(function.requiresCThreadRuntime) |
                                  int(function.nativeEntry) << 1 |
                                  int(function.accessesStorage) << 2));
      field(bytes, function.borrowContract);
      // The retired ownerless text parameter list (L-OWN-02 phase 4): empty.
      field(bytes, "");
    }
    field(bytes, "");
  }
  field(bytes, "");
  for (const auto &[file, types] : archive.checkedTypes) {
    field(bytes, file);
    for (const auto &[offset, traits] : types.classes) {
      field(bytes, std::to_string(offset));
      const auto &[ownership, drop, copy, move, assign, moveAssign, borrows,
                   transfer, share, relocation] = traits;
      const char flags[] = {char(ownership), char(drop),     char(copy),
                            char(move),      char(assign),   char(moveAssign),
                            char(borrows),   char(transfer), char(share),
                            char(relocation)};
      field(bytes, std::string_view(flags, sizeof(flags)));
    }
    field(bytes, "");
  }
  field(bytes, "");
  // This field is covered by the enclosing bundle integrity check and travels
  // with its native closure. A missing field in older formats remains unknown.
  if (archive.regionLinkInventory &&
      (archive.checkedClosure.empty() || archive.nativeClosure.empty()))
    throw std::invalid_argument(
        "region inventory without a native package closure");
  field(bytes, encodeRegionLinkRecords(archive.regionLinkInventory,
                                       archive.regionLinkRows));
  const auto checkedEnd = bytes.size();
  for (const auto &symbol : archive.symbols)
    field(bytes, symbol);
  // The object's foreign imports follow the inventory, marked so that they
  // survive the reduced format below.
  for (const auto &symbol : archive.foreignImports)
    field(bytes, "!" + symbol);
  // Optional acceleration must not make a formerly admissible interface too
  // large.
  if (bytes.size() > libraryBundleTemplateInterfaceLimit) {
    bytes.erase(checkedBegin, checkedEnd - checkedBegin);
    bytes.replace(0, packageMagic.size(), "gti.package-code.3\n");
  }
  return bytes;
}

PackageArchive readPackage(const LibraryBundle &bundle) {
  auto bytes = std::string_view(bundle.interfaceMetadata);
  constexpr std::string_view legacyMagic = "gti.package-code.2\n";
  const bool current = bytes.starts_with(packageMagic);
  const bool linkInventory =
      current || bytes.starts_with(inventoryPackageMagic);
  const bool relations = linkInventory ||
                         bytes.starts_with(completeStoresPackageMagic) ||
                         bytes.starts_with(relationPackageMagic);
  const bool retentions = relations ||
                          bytes.starts_with(namedStoresPackageMagic) ||
                          bytes.starts_with(retentionPackageMagic);
  const bool effects = retentions || bytes.starts_with(effectPackageMagic);
  const bool records = effects || bytes.starts_with(entryPackageMagic);
  const bool indexed = records || bytes.starts_with(indexedPackageMagic);
  const bool typed = indexed || bytes.starts_with(typedPackageMagic);
  const bool checked = typed || bytes.starts_with("gti.package-code.4\n");
  const bool detached = checked || bytes.starts_with("gti.package-code.3\n");
  if (!bundle.packageCode || (!detached && !bytes.starts_with(legacyMagic)) ||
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
    if (name.is_absolute() ||
        name.generic_string().find('\0') != std::string::npos ||
        name.lexically_normal() != name || *name.begin() == ".." ||
        name.extension() != ".gti" || result.sources.size() >= 4096 ||
        !result.sources
             .emplace(name.generic_string(),
                      takeField(bytes, libraryBundleTemplateInterfaceLimit))
             .second)
      throw std::invalid_argument("invalid compiled package source inventory");
  }
  if (detached) {
    const auto relativePath = [](std::string_view value) {
      const std::filesystem::path path(value);
      return !value.empty() && value.find('\0') == value.npos &&
             !path.has_root_path() && path.lexically_normal() == path &&
             *path.begin() != "..";
    };
    result.version = takeField(bytes);
    result.sourceRoot = takeField(bytes);
    if (!relativePath(result.sourceRoot))
      throw std::invalid_argument("invalid compiled package source root");
    for (;;) {
      const auto name = takeField(bytes);
      if (name.empty())
        break;
      const std::string path(takeField(bytes));
      if (!isModuleName(name) || !result.sources.contains(path) ||
          result.modules.size() >= libraryBundleEntryLimit ||
          !result.modules.emplace(name, path).second)
        throw std::invalid_argument("invalid compiled package module map");
    }
    if (!result.modules.contains(result.module))
      throw std::invalid_argument("missing compiled package root module");
    std::set<std::string> implementations;
    for (;;) {
      const std::string name(takeField(bytes));
      if (name.empty())
        break;
      const std::string path(takeField(bytes));
      if (!result.modules.contains(name) || !result.sources.contains(path) ||
          !implementations.insert(path).second)
        throw std::invalid_argument(
            "invalid compiled package implementation map");
      result.implementations[name].push_back(path);
    }
    for (;;) {
      const auto alias = takeField(bytes);
      if (alias.empty())
        break;
      PackageDependency dep{std::string(takeField(bytes)),
                            std::string(takeField(bytes))};
      if (!isModuleNameComponent(alias) || dep.name.empty() ||
          result.dependencies.size() >= libraryBundleEntryLimit ||
          !result.dependencies.emplace(alias, std::move(dep)).second)
        throw std::invalid_argument("invalid compiled package dependency map");
    }
    for (;;) {
      const auto name = takeField(bytes);
      if (name.empty())
        break;
      if (!relativePath(name) ||
          result.assets.size() >= libraryBundleEntryLimit ||
          !result.assets
               .emplace(name, takeField(bytes, compiledEmbeddedFileLimit))
               .second)
        throw std::invalid_argument("invalid compiled package embedded input");
    }
  }
  auto indexOf = [](std::string_view field, std::size_t bound) {
    std::size_t value = 0;
    auto [end, ec] =
        std::from_chars(field.data(), field.data() + field.size(), value);
    if (ec != std::errc{} || end != field.data() + field.size() ||
        value >= bound)
      throw std::invalid_argument("invalid checked package function index");
    return value;
  };
  if (records) {
    result.nativeClosure = takeField(bytes, 64);
    if (!result.nativeClosure.empty() &&
        (result.checkedClosure.empty() || result.nativeClosure.size() != 64 ||
         result.nativeClosure.find_first_not_of("0123456789abcdef") !=
             std::string::npos))
      throw std::invalid_argument("invalid native package closure");
  }
  if (retentions) {
    for (;;) {
      std::string name(takeField(bytes, 128));
      if (name.empty())
        break;
      std::string retention(takeField(bytes, 64U * 1024U));
      if (result.nativeClosure.empty() || retention.empty() ||
          result.retentions.size() >= packageSymbolLimit ||
          !result.retentions.emplace(std::move(name), std::move(retention))
               .second)
        throw std::invalid_argument("invalid checked package retention");
    }
  }
  if (relations) {
    for (;;) {
      std::string name(takeField(bytes, 128));
      if (name.empty())
        break;
      auto row = decodeRegionRelations(takeField(bytes, 64U * 1024U));
      if (result.nativeClosure.empty() ||
          result.relations.size() >= packageSymbolLimit ||
          !result.relations.emplace(std::move(name), std::move(row)).second)
        throw std::invalid_argument("invalid checked package relations");
    }
  }
  if (effects) {
    for (;;) {
      std::string name(takeField(bytes, 128));
      if (name.empty())
        break;
      if (result.nativeClosure.empty() ||
          !name.starts_with(compiledModuleFunctionPrefix) ||
          result.storage.size() >= packageSymbolLimit ||
          result.storage.contains(name))
        throw std::invalid_argument("invalid checked storage function");
      auto &row = result.storage[name];
      for (;;) {
        std::string root(takeField(bytes, 128));
        if (root.empty())
          break;
        auto mode = takeField(bytes, 1);
        if ((!root.starts_with(compiledModuleDataPrefix) &&
             root != packageAnyStorage) ||
            (mode != "w" && mode != "r") || row.size() >= 256 ||
            !row.emplace(root, mode == "w").second)
          throw std::invalid_argument("invalid checked storage effect");
      }
      if (row.empty())
        throw std::invalid_argument("empty checked storage effect");
    }
  }
  if (indexed) {
    for (;;) {
      auto digest = takeField(bytes, 64);
      if (digest.empty())
        break;
      if (result.checkedClosure.empty() || digest.size() != 64 ||
          digest.find_first_not_of("0123456789abcdef") != digest.npos ||
          result.checkedUnits.size() >= maxCheckedUnits ||
          !result.checkedUnits.emplace(digest).second)
        throw std::invalid_argument("invalid checked package unit digest");
    }
  }
  if (checked) {
    result.verifiedBodies = takeField(bytes, 3U * 1024U * 1024U);
    result.hirExpressions = takeField(bytes, 4U * 1024U * 1024U);
    std::size_t totalBytes = 0;
    for (;;) {
      auto key = takeField(bytes, 128);
      if (key.empty())
        break;
      auto program = takeField(bytes, libraryBundleMirLimit);
      totalBytes += program.size();
      if (result.checkedClosure.empty() || program.empty() ||
          totalBytes > libraryBundleMirLimit ||
          result.stagedPrograms.size() >= 64 ||
          !result.stagedPrograms.emplace(key, program).second)
        throw std::invalid_argument("invalid compiled package staged program");
    }
    for (;;) {
      std::string path(takeField(bytes));
      if (path.empty())
        break;
      auto source = result.sources.find(path);
      if (result.checkedClosure.empty() || source == result.sources.end() ||
          result.checkedFunctions.contains(path))
        throw std::invalid_argument("invalid checked package function source");
      auto &functions = result.checkedFunctions[path];
      for (;;) {
        auto offset = takeField(bytes);
        if (offset.empty())
          break;
        auto pos = indexOf(offset, source->second.size());
        auto thread = takeField(bytes);
        auto [row, fresh] = functions.try_emplace(pos);
        if (!fresh || thread.size() != 1 || thread[0] < '0' ||
            thread[0] > (effects ? '7' : '1') || functions.size() > 65536)
          throw std::invalid_argument("invalid checked package function");
        row->second.requiresCThreadRuntime = (thread[0] - '0') & 1;
        row->second.nativeEntry = (thread[0] - '0') & 2;
        row->second.accessesStorage = (thread[0] - '0') & 4;
        if (effects) {
          auto &contract = row->second.borrowContract;
          contract = takeField(bytes, 64);
          if (!contract.empty() &&
              (contract.size() != 64 ||
               contract.find_first_not_of("0123456789abcdef") !=
                   std::string::npos))
            throw std::invalid_argument("invalid checked borrow contract");
        }
        // Retired ownerless text parameters, validated and discarded.
        std::vector<std::size_t> formals;
        for (;;) {
          auto formal = takeField(bytes);
          if (formal.empty())
            break;
          auto index = indexOf(formal, 65536);
          if (!formals.empty() && formals.back() >= index)
            throw std::invalid_argument(
                "invalid checked package function contract");
          formals.push_back(index);
        }
      }
    }
  }
  if (typed) {
    for (;;) {
      std::string path(takeField(bytes));
      if (path.empty())
        break;
      auto src = result.sources.find(path);
      if (result.checkedClosure.empty() || src == result.sources.end() ||
          result.checkedTypes.contains(path))
        throw std::invalid_argument("invalid checked package type source");
      auto &classes = result.checkedTypes[path].classes;
      for (;;) {
        auto offset = takeField(bytes);
        if (offset.empty())
          break;
        auto pos = indexOf(offset, src->second.size());
        auto flags = takeField(bytes, 10);
        if (flags.size() != 10 ||
            static_cast<unsigned char>(flags[0]) >
                unsigned(OwnershipKind::Shared) ||
            static_cast<unsigned char>(flags[9]) >
                unsigned(RelocationKind::Bitwise) ||
            std::ranges::any_of(flags.substr(1, 8),
                                [](unsigned char c) { return c > 1; }) ||
            classes.size() >= 65536)
          throw std::invalid_argument("invalid compiled package type traits");
        SemanticTypeTraits traits{
            OwnershipKind(flags[0]), DropKind(flags[1]), bool(flags[2]),
            bool(flags[3]),          bool(flags[4]),     bool(flags[5]),
            bool(flags[6]),          bool(flags[7]),     bool(flags[8]),
            RelocationKind(flags[9])};
        if (!classes.emplace(pos, traits).second)
          throw std::invalid_argument("duplicate compiled package type traits");
      }
    }
  }
  if (linkInventory) {
    const auto encoded = takeField(bytes, regionLinkRecordsLimit);
    auto [inventory, rows] = decodeRegionLinkRecords(encoded);
    if (inventory &&
        (result.checkedClosure.empty() || result.nativeClosure.empty()))
      throw std::invalid_argument(
          "region inventory without a native package closure");
    result.regionLinkInventory = std::move(inventory);
    result.regionLinkRows = std::move(rows);
  }
  while (!bytes.empty()) {
    auto symbol = takeField(bytes);
    if (symbol.starts_with('!')) {
      // An extern C symbol: a C identifier that names no GTI definition.
      symbol.remove_prefix(1);
      if (symbol.empty() || symbol.size() > 256 ||
          symbol.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") !=
              std::string_view::npos ||
          (symbol.front() >= '0' && symbol.front() <= '9') ||
          symbol.starts_with("__gti") || result.foreignImports.size() >= 4096 ||
          !result.foreignImports.emplace(symbol).second)
        throw std::invalid_argument("invalid compiled package foreign import");
      continue;
    }
    if (!result.foreignImports.empty())
      throw std::invalid_argument(
          "invalid compiled package function inventory");
    auto prefix =
        symbol.starts_with(compiledModuleDataPrefix) && (effects || !checked)
            ? compiledModuleDataPrefix
            : compiledModuleFunctionPrefix;
    if (!symbol.starts_with(prefix) || symbol.size() != prefix.size() + 64 ||
        symbol.substr(prefix.size()).find_first_not_of("0123456789abcdef") !=
            std::string_view::npos ||
        result.symbols.size() >= packageSymbolLimit ||
        !result.symbols.emplace(symbol).second)
      throw std::invalid_argument(
          "invalid compiled package function inventory");
  }
  for (const auto &[name, row] : result.storage)
    if (!result.symbols.contains(name) ||
        std::ranges::any_of(row, [&](const auto &effect) {
          return effect.first != packageAnyStorage &&
                 !result.symbols.contains(effect.first);
        }))
      throw std::invalid_argument("unbound checked storage inventory");
  for (const auto &[name, retention] : result.retentions)
    if (!result.symbols.contains(name))
      throw std::invalid_argument("unbound checked package retention");
  for (const auto &[name, row] : result.relations)
    if (!result.symbols.contains(name))
      throw std::invalid_argument("unbound checked package relations");
  // An older archive does not say what its functions keep, whether they name
  // every store, whether they put text in storage whose layout does not show
  // it, or what they require of their callers.
  if (!current) {
    result.nativeClosure.clear();
    result.storage.clear();
    result.retentions.clear();
    result.relations.clear();
    result.regionLinkInventory.reset();
    result.regionLinkRows.clear();
  }
  if (result.sources.empty())
    throw std::invalid_argument("empty compiled package source inventory");
  return result;
}

std::filesystem::path registerDetachedPackage(
    const PackageArchive &archive, const CompiledLibraryImport &selection,
    std::string_view digest, std::vector<PackageSourceRoot> &sources,
    std::unordered_map<std::string, std::string> &overlays,
    ArchivedPackageInputs &embedded, DetachedPackageGraph &dependencies) {
  const SourceOwnerRegistry registry(sources);
  const auto *consumer = registry.ownerForPath(selection.interfacePath);
  if (!consumer || consumer->kind != SourceOwnerKind::Package ||
      !archive.modules.contains(archive.module))
    throw std::invalid_argument("detached package requires a registered "
                                "consumer and an archived module map");

  auto alias = selection.package;
  if (!isModuleNameComponent(alias) || alias == "std")
    alias = archive.module.substr(0, archive.module.find('.'));
  const auto hasAlias = [&](const auto &edge) { return edge.alias == alias; };
  if (std::ranges::any_of(consumer->dependencies, hasAlias) ||
      std::ranges::any_of(consumer->modules, [&](const auto &module) {
        return module.first == alias;
      }))
    throw std::invalid_argument("detached package alias conflicts with a "
                                "registered dependency or module");

  // The source loader dispatches by owner. Give the archive a private
  // virtual directory so local quoted imports and equal filenames in
  // distinct packages resolve exactly as they did in the producer.
  SourceOwnerDescriptor owner;
  owner.identity = "compiled-package:" + std::string(digest);
  owner.name = selection.package;
  owner.packageVersion = archive.version;
  owner.packageRoot = selection.interfacePath.parent_path() /
                      (".gti-package-" + std::string(digest));
  owner.sourceRoot =
      (owner.packageRoot / archive.sourceRoot).lexically_normal();
  owner.defaultModule = archive.module;
  std::error_code error;
  const auto status = std::filesystem::symlink_status(owner.packageRoot, error);
  if (status.type() != std::filesystem::file_type::not_found ||
      (error && error != std::errc::no_such_file_or_directory))
    throw std::invalid_argument(
        "archived package overlaps an existing filesystem entry");
  for (const auto &[name, path] : archive.modules)
    owner.modules.emplace_back(name, owner.packageRoot / path);
  for (const auto &[name, paths] : archive.implementations) {
    auto &group = owner.moduleImplementations.emplace_back().second;
    owner.moduleImplementations.back().first = name;
    for (const auto &path : paths)
      group.push_back(owner.packageRoot / path);
  }
  dependencies.emplace(
      owner.identity,
      DetachedPackageDependencies{consumer->identity, archive.dependencies});
  if (!overlays
           .emplace(selection.interfacePath.string(),
                    "export import " + alias + ";\n")
           .second)
    throw std::invalid_argument("conflicting detached package facade");
  for (const auto &[name, contents] : archive.assets)
    embedded.files.emplace((owner.packageRoot / name).string(),
                           std::make_shared<const std::string>(contents));
  for (const auto &[name, source] : archive.sources)
    embedded.units.insert((owner.packageRoot / name).string());
  auto root = owner.packageRoot;
  for (auto &item : sources)
    if (item.identity == consumer->identity) {
      item.dependencies.push_back({alias, owner.identity, owner.defaultModule});
      break;
    }
  sources.push_back(std::move(owner));
  return root;
}

// The manifest may list a package before an archive that supplies one of
// its dependencies. Resolve edges only after registering all selected
// owners.
void resolveDetachedDependencies(std::vector<PackageSourceRoot> &owners,
                                 const DetachedPackageGraph &packages) {
  if (packages.empty())
    return;
  const SourceOwnerRegistry registry(owners);
  for (auto &owner : owners) {
    const auto package = packages.find(owner.identity);
    if (package == packages.end())
      continue;
    const auto *consumer = registry.find(package->second.consumer);
    for (const auto &[name, required] : package->second.requirements) {
      const PackageSourceDependency *match = nullptr;
      for (const auto &edge : consumer->dependencies) {
        const auto *target = registry.find(edge.targetIdentity);
        if (!target || target->kind != SourceOwnerKind::Package ||
            target->name != required.name ||
            target->packageVersion.value_or("") != required.version)
          continue;
        if (match && match->targetIdentity != edge.targetIdentity)
          throw std::invalid_argument(
              "ambiguous detached package dependency: " + name);
        match = &edge;
      }
      if (!match)
        throw std::invalid_argument("missing detached package dependency: " +
                                    required.name + " " + required.version);
      owner.dependencies.push_back(
          {name, match->targetIdentity, match->defaultModule});
    }
  }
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

// A package frontend can finish before an application frontend even
// starts. Both belong to the same compiler command. Keep only the
// source producer's sealed bytes here. This table is never serialized,
// populated by a dependency archive or shared with the language server.
void PackageStagedPrograms::bindProducers(MirVerificationCache &cache,
                                          bool source) {
  class Live final : public StagedMacroStore {
    mutable std::mutex mutex;
    mutable std::map<std::string, std::string, std::less<>> rows;
    mutable std::size_t bytes = 0;

  public:
    std::optional<std::string> read(std::string_view key) const override {
      const std::scoped_lock lock(mutex);
      auto it = rows.find(key);
      if (it == rows.end())
        return {};
      return it->second;
    }
    void write(std::string_view key, std::string_view value) const override {
      constexpr std::size_t budget = 256U << 20;
      const std::scoped_lock lock(mutex);
      if (value.empty() || value.size() > budget - bytes)
        return;
      if (rows.try_emplace(std::string(key), value).second)
        bytes += value.size();
    }
  };
  static auto live = std::make_shared<Live>();
  cache.commandProducers = live;
  cache.sourcePackage = source;
}
void PackageStagedPrograms::unbindProducers(MirVerificationCache &cache) {
  cache.commandProducers.reset();
  cache.sourcePackage = false;
}

PackageStagedPrograms::PackageStagedPrograms(
    std::map<std::string, std::string> programs,
    std::shared_ptr<StagedMacroStore> fallback)
    : rows(std::move(programs)), project(std::move(fallback)) {
  for (const auto &[key, bytes] : rows)
    size += bytes.size();
}
std::optional<std::string>
PackageStagedPrograms::read(std::string_view key) const {
  if (auto it = rows.find(std::string(key)); it != rows.end())
    return it->second;
  return project ? project->read(key) : std::nullopt;
}
void PackageStagedPrograms::write(std::string_view key,
                                  std::string_view bytes) const {
  if (project) {
    project->write(key, bytes);
    return;
  }
  if (key.empty() || key.size() > 128 || bytes.empty() || rows.size() >= 64 ||
      size >= libraryBundleMirLimit ||
      bytes.size() > libraryBundleMirLimit - size)
    return;
  if (rows.try_emplace(std::string(key), bytes).second)
    size += bytes.size();
}

void PackageStagedPrograms::writeRetryHint(std::string_view key,
                                           std::string_view hint) const {
  if (project)
    project->writeRetryHint(key, hint);
}

std::optional<CheckedPackageFunction> checkedFunction(const FunctionInfo &fn) {
  // Facts referring to this compilation's symbol or place IDs stay in
  // the ordinary analysis path until their referents can be rebound.
  std::string contract;
  if (fn.returnBorrowOrigin != BorrowOriginKind::None ||
      !fn.returnBorrowParameters.empty() || !fn.returnBorrowFields.empty() ||
      fn.completeReturnBorrow || fn.explicitReturnBorrowOrigin) {
    contract = packageBorrowContract(fn);
    if (contract.empty())
      return std::nullopt;
  }
  if (!fn.publishedTextFields.empty() || fn.returnedTextReference ||
      fn.dependentTextReturn || !fn.rawBorrowContracts.empty() ||
      fn.returnBorrowPlace || fn.restoresReferenceResult ||
      !fn.restoredBorrowFields.empty() || fn.ownedPointeeProjection)
    return std::nullopt;
  return CheckedPackageFunction{fn.requiresCThreadRuntime, std::move(contract)};
}

bool checkedFunctionSuffices(const FunctionInfo &fn,
                             const HirFunctionInstance &instance) {
  const auto text = [](const SemanticType &type) {
    return type.kind == SemanticType::StringView ||
           type.kind == SemanticType::CString;
  };
  // A moved parameter only shapes the return borrow of a result that can
  // carry one; a scalar or enumeration result has none.
  const auto kind = instance.returnType.kind;
  const bool movedResult =
      !(kind == SemanticType::Void || kind == SemanticType::Enum ||
        (kind >= SemanticType::Int8 && kind <= SemanticType::Char)) &&
      std::ranges::any_of(instance.parameterTypes, [&](const auto &p) {
        return p == instance.returnType ||
               (p.kind == SemanticType::Reference && p.arguments.size() == 1 &&
                p.arguments.front() == instance.returnType);
      });
  // Body facts a caller reads that the row does not carry: callable
  // contracts, the moved parameter a by-value result returns, the text
  // contract HIR publishes with its proof, and the text field contracts a
  // caller relays a value through. Caller location and foreign linkage keep
  // their ordinary path.
  return fn.bodyDeclaration() && fn.genericParameters.empty() &&
         !fn.parameterPack && !fn.virtualMethod && !fn.tracksCaller &&
         !fn.constexprFunction && fn.linkage == LanguageLinkage::Gti &&
         fn.callableParameters.empty() && fn.publishedTextFields.empty() &&
         !fn.dependentTextReturn &&
         std::ranges::none_of(instance.parameterTypes, text) && !movedResult;
}

void collectCheckedFunctions(PackageArchive &archive,
                             const FrontendResult &frontend,
                             const CompiledLibraryTarget &target,
                             const LlvmPackageCode &code) {
  const auto &owner = packageOwner(frontend.sourceGraph, target);
  for (const auto &instance : frontend.hir.classInstances()) {
    const auto *type = frontend.semantics.findClassType(instance.declaration);
    const auto *unit = frontend.sourceGraph.findUnit(instance.sourceUnit);
    if (!unit || !code.sourceScopes.contains(unit->id) || !type ||
        !type->declaration || type->enclosingClass ||
        type->exactSpecializationPrimary || type->definitionFamilyPrimary ||
        !type->genericParameters.empty() || !instance.typeArguments.empty() ||
        !instance.valueArguments.empty() ||
        type->declaration->name().generated ||
        type->declaration->name().source.text() != unit->path.native() ||
        type->traits != instance.traits)
      continue;
    auto &rows =
        archive
            .checkedTypes[unit->path.lexically_relative(owner.packageRoot)
                              .generic_string()]
            .classes;
    if (rows.size() < 65536)
      rows.emplace(type->declaration->name().position, type->traits);
  }
  for (const auto &[id, scope] : code.sourceScopes) {
    const auto *unit = frontend.sourceGraph.findUnit(id);
    const auto path =
        unit->path.lexically_relative(owner.packageRoot).generic_string();
    for (auto *fn : frontend.semantics.registeredSignatures(id).functions) {
      const auto *body = fn->bodyDeclaration();
      if (!body || !body->body() || body->name().generated ||
          !frontend.semantics.hasAnalyzedFunctionBody(*body))
        continue;
      const auto row = checkedFunction(*fn);
      if (!row)
        continue;
      auto file = path;
      if (fn->definition) {
        // Only the definition's file has a row, and the declaration's unit
        // does not read it.
        const auto *home = frontend.sourceGraph.findUnit(
            frontend.sourceGraph.sourceUnitForPath(body->name().source.text()));
        if (!home || !code.sourceScopes.contains(home->id) ||
            fn->virtualMethod || row->requiresCThreadRuntime)
          continue;
        file =
            home->path.lexically_relative(owner.packageRoot).generic_string();
      } else if (body->name().source.text() != unit->path.string()) {
        continue;
      }
      auto &rows = archive.checkedFunctions[file];
      if (rows.size() < 65536)
        rows.emplace(body->name().position, *row);
    }
  }
}
NativeEntryRows nativeEntryCandidates(const PackageArchive &archive,
                                      const FrontendResult &frontend,
                                      const CompiledLibraryTarget &target,
                                      const LlvmPackageCode &code) {
  const auto &owner = packageOwner(frontend.sourceGraph, target);
  const auto &functions = frontend.hir.functionInstances();
  const auto &classes = frontend.hir.classInstances();
  NativeEntryRows result;
  for (const auto &[id, name] : code.checkedEntries) {
    const auto &instance = functions.at(id - 1);
    if (!instance.typeArguments.empty() || !instance.valueArguments.empty() ||
        (instance.owner &&
         (!classes.at(*instance.owner - 1).typeArguments.empty() ||
          !classes.at(*instance.owner - 1).valueArguments.empty())))
      continue;
    const auto *fn = frontend.semantics.findFunction(instance.declaration);
    if (!fn || !checkedFunctionSuffices(*fn, instance))
      continue;
    const auto *unit = frontend.sourceGraph.findUnit(
        fn->definition ? frontend.sourceGraph.sourceUnitForPath(
                             fn->definition->name().source.text())
                       : instance.sourceUnit);
    if (!unit)
      continue;
    const auto path =
        unit->path.lexically_relative(owner.packageRoot).generic_string();
    const auto rows = archive.checkedFunctions.find(path);
    const auto position = fn->bodyDeclaration()->name().position;
    if (rows != archive.checkedFunctions.end() &&
        rows->second.contains(position))
      result.emplace(name, std::pair{path, position});
  }
  return result;
}

void markNativeEntries(PackageArchive &archive, const NativeEntryRows &rows) {
  for (const auto &[name, row] : rows) {
    if (!archive.symbols.contains(name))
      continue;
    auto &function = archive.checkedFunctions.at(row.first).at(row.second);
    function.nativeEntry = true;
    function.accessesStorage = archive.storage.contains(name);
  }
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
    for (const auto &input : unit.embeddedFiles) {
      const auto path = input.lookupPath.lexically_relative(owner.packageRoot);
      if (!input.bytes || path.empty() || path.is_absolute() ||
          *path.begin() == "..")
        throw std::invalid_argument("unowned embedded package input");
      auto [it, inserted] =
          archive.assets.try_emplace(path.generic_string(), *input.bytes);
      if (!inserted && it->second != *input.bytes)
        throw std::invalid_argument("inconsistent embedded package input");
    }
    code.sourceScopes.emplace(unit.id, identity);
    files.push_back(unit.path);
  }
  archive.version = owner.packageVersion.value_or("");
  archive.sourceRoot =
      owner.sourceRoot.lexically_relative(owner.packageRoot).generic_string();
  for (const auto &[name, path] : owner.modules) {
    const auto relative =
        path.lexically_relative(owner.packageRoot).generic_string();
    if (archive.sources.contains(relative))
      archive.modules.emplace(name, relative);
  }
  // A library target may name a module root directly without an entry in
  // the manifest's public module map.
  const auto root = graph.findUnit(graph.entryUnit())
                        ->path.lexically_relative(owner.packageRoot)
                        .generic_string();
  const auto [module, inserted] =
      archive.modules.try_emplace(archive.module, root);
  if (!inserted && module->second != root)
    throw std::invalid_argument(
        "compiled package target conflicts with its module map");
  for (const auto &[name, paths] : owner.moduleImplementations) {
    if (!archive.modules.contains(name))
      continue;
    for (const auto &path : paths) {
      const auto relative =
          path.lexically_relative(owner.packageRoot).generic_string();
      if (archive.sources.contains(relative))
        archive.implementations[name].push_back(relative);
    }
  }
  for (const auto &edge : owner.dependencies) {
    const auto *dep = graph.sourceOwners()->find(edge.targetIdentity);
    if (!dep || dep->kind != SourceOwnerKind::Package)
      continue;
    archive.dependencies.emplace(
        edge.alias,
        PackageDependency{dep->name, dep->packageVersion.value_or("")});
  }
  if (archive.sources.empty())
    throw std::invalid_argument("empty compiled package");
  return archive;
}
} // namespace lang::driver::compiled_module
