#pragma once

#include "gti/driver/compilation.h"
#include "gti/driver/compiled_library.h"
#include "gti/driver/library_bundle.h"
#include "gti/mir_verification_cache.h"
#include "gti/source_loader.h"
#include <map>
#include <optional>
#include <set>
#include <span>

namespace lang {
struct FrontendResult;
}
namespace lang::driver::compiled_module {
std::string hash(std::string_view bytes);
void field(std::string &out, std::string_view value);
std::string_view takeField(std::string_view &bytes,
                           std::size_t limit = 1024U * 1024U);
void appendEmbeddedInputs(std::string &, std::span<const EmbeddedFile>);
std::string moduleSourceIdentity(std::string_view, const SourceUnit &);

// All of one length: the reader takes the magic off by its size.
inline constexpr std::string_view packageMagic = "gti.package-code.E\n";
inline constexpr std::string_view inventoryPackageMagic =
    "gti.package-code.D\n";
inline constexpr std::string_view completeStoresPackageMagic =
    "gti.package-code.C\n";
inline constexpr std::string_view relationPackageMagic = "gti.package-code.B\n";
inline constexpr std::string_view namedStoresPackageMagic =
    "gti.package-code.A\n";
inline constexpr std::string_view retentionPackageMagic =
    "gti.package-code.9\n";
inline constexpr std::string_view effectPackageMagic = "gti.package-code.8\n";
inline constexpr std::string_view entryPackageMagic = "gti.package-code.7\n";
inline constexpr std::string_view indexedPackageMagic = "gti.package-code.6\n";
inline constexpr std::size_t maxCheckedUnits = 8192;
inline constexpr std::string_view typedPackageMagic = "gti.package-code.5\n";
struct PackageDependency {
  std::string name;
  std::string version;
};
struct PackageArchive {
  std::string module;
  std::string checkedClosure;
  std::string nativeClosure;
  PackageStorageEffects storage;
  PackageRetentions retentions;
  PackageRelations relations;
  // Authenticated producer inventory, not a final-link verdict. Absence is
  // unknown, distinct from a present inventory with no bodies or conversions.
  std::optional<RegionLinkInventory> regionLinkInventory;
  // Exact rows for all inventory bodies, including private/structural bodies.
  // Separate from the exported-symbol relations used by ordinary native calls.
  PackageRelations regionLinkRows;
  std::set<std::string> checkedUnits;
  std::map<std::string, CheckedPackageFunctions> checkedFunctions;
  std::map<std::string, CheckedPackageTypes> checkedTypes;
  std::string verifiedBodies;
  std::string hirExpressions;
  std::map<std::string, std::string> stagedPrograms;
  std::map<std::string, std::string> sources;
  std::set<std::string> symbols;
  // Extern C symbols the object imports (LlvmPackageCode::foreignImports).
  std::set<std::string> foreignImports;
  std::string sourceRoot;
  std::string version;
  std::map<std::string, std::string> modules;
  std::map<std::string, std::vector<std::string>> implementations;
  std::map<std::string, PackageDependency> dependencies;
  std::map<std::string, std::string> assets;
};

struct DetachedPackageDependencies {
  std::string consumer;
  std::map<std::string, PackageDependency> requirements;
};
using DetachedPackageGraph = std::map<std::string, DetachedPackageDependencies>;
void resolveDetachedDependencies(std::vector<PackageSourceRoot> &,
                                 const DetachedPackageGraph &);
std::filesystem::path registerDetachedPackage(
    const PackageArchive &, const CompiledLibraryImport &,
    std::string_view digest, std::vector<PackageSourceRoot> &owners,
    std::unordered_map<std::string, std::string> &overlays,
    ArchivedPackageInputs &embedded, DetachedPackageGraph &dependencies);
std::string encodePackage(const PackageArchive &);
PackageArchive readPackage(const LibraryBundle &);
struct PackageBodyContext {
  std::string digest;
  std::set<std::string> units;
  std::set<SourceUnitId> closure;
};
// What each unit contributes to the context of every package that reaches it.
using PackageBodyRows = std::map<SourceUnitId, std::string>;
PackageBodyContext packageBodyContext(const CompilationRequest &,
                                      const CompilationInputs &,
                                      std::vector<SourceUnitId> roots,
                                      bool relocateOwner = false,
                                      PackageBodyRows *shared = nullptr);
// Only verified bytecode is retained. Unfinished staging attempts never
// become part of a reusable package.
class PackageStagedPrograms final : public StagedMacroStore {
public:
  explicit PackageStagedPrograms(
      std::map<std::string, std::string> rows = {},
      std::shared_ptr<StagedMacroStore> project = {});
  static void bindProducers(MirVerificationCache &, bool source);
  static void unbindProducers(MirVerificationCache &);
  void includeConstantSource(std::string path) {
    sources.insert(std::move(path));
  }
  bool cachesPackageConstants() const override { return !sources.empty(); }
  bool containsPackageProgram(std::string_view key) const override {
    return project && !key.empty() && rows.contains(std::string(key));
  }
  bool containsPackageSource(std::string_view path) const override {
    return sources.contains(path);
  }
  std::optional<std::string> read(std::string_view) const override;
  void write(std::string_view, std::string_view) const override;
  void writeRetryHint(std::string_view, std::string_view) const override;
  std::map<std::string, std::string> take() { return std::move(rows); }

private:
  std::set<std::string, std::less<>> sources;
  mutable std::map<std::string, std::string> rows;
  mutable std::size_t size = 0;
  std::shared_ptr<StagedMacroStore> project;
};
// What a caller reads from a function's body, if it is portable.
std::optional<CheckedPackageFunction> checkedFunction(const FunctionInfo &);
// Whether that is everything callers of this instance read.
bool checkedFunctionSuffices(const FunctionInfo &, const HirFunctionInstance &);
void collectCheckedFunctions(PackageArchive &, const FrontendResult &,
                             const CompiledLibraryTarget &,
                             const LlvmPackageCode &);
// Checked rows whose definition has one candidate native entry, by symbol:
// a non-generic instance whose callers read no body fact the row omits.
using NativeEntryRows =
    std::map<std::string, std::pair<std::string, std::size_t>>;
NativeEntryRows nativeEntryCandidates(const PackageArchive &,
                                      const FrontendResult &,
                                      const CompiledLibraryTarget &,
                                      const LlvmPackageCode &);
// Marks the candidates the backend exported without persistent storage
// effects; call it after archive.symbols and archive.storage are final.
void markNativeEntries(PackageArchive &, const NativeEntryRows &);
PackageArchive snapshotPackage(const CompilationInputs &,
                               const CompiledLibraryTarget &,
                               const std::string &identity, LlvmPackageCode &,
                               std::vector<std::filesystem::path> &files);
} // namespace lang::driver::compiled_module
