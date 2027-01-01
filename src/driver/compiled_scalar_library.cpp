#include "gti/driver/compiled_scalar_library.h"
#include "../compiler/verified_macro_unit.h"
#include "build_source_identity.h"
#include "compilation_pipeline.h"
#include "compiled_module_archive.h"
#include "compiled_scalar_support.h"
#include "file_digest.h"
#include "gti/build_inputs.h"
#include "gti/compiled_interface_names.h"
#include "gti/compiled_interface_types.h"
#include "gti/compiled_scalar_unit.h"
#include "gti/compiled_template_body.h"
#include "gti/driver/native_toolchain.h"
#include "gti/driver/project.h"
#include "gti/hir_expression_cache.h"
#include "gti/persistent_declaration.h"
#include "gti/project_template.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "gti/source_loader.h"
#include "gti/staged_dependency_cache.h"
#include "sha256.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>
namespace lang::driver {
// A distinct row in the same bounded, authenticated package section as
// staged MIR. Its decoded contents are scoped to the exact producer graph.
// Named for the engine that made the expansions, so that a consumer can tell
// its own from the other's.
static constexpr std::string_view expansionRows = "package-expansions-";
static std::string expansionRow() {
  return std::string(expansionRows) + "v2:" + proceduralEngine();
}
using compiled_module::appendEmbeddedInputs;
using compiled_module::encodePackage;
using compiled_module::field;
using compiled_module::hash;
using compiled_module::moduleSourceIdentity;
using compiled_module::packageBodyContext;
using compiled_module::packageMagic;
using compiled_module::readPackage;
using compiled_module::snapshotPackage;
using compiled_module::takeField;

std::string RegionSelectedNativeUnit::digest() const {
  std::string identity;
  for (const auto *part :
       {&library, &artifactDigest, &nativeClosure, &objectName, &objectDigest})
    field(identity, *part);
  field(identity, encodeRegionLinkRecords(records.first, records.second));
  for (const auto &edge : dependencies) {
    field(identity, edge.library);
    field(identity, edge.bundle);
  }
  return hash(identity);
}

void RegionSelectedNativeUnit::bindClosure(std::string_view current) {
  selectionDigest.clear();
  if (records.first && !current.empty() && current == nativeClosure)
    selectionDigest = digest();
}

bool completeRegionNativeSelection(
    std::span<const LibraryBundleMember> objects,
    std::span<const RegionSelectedNativeUnit> units) {
  if (objects.size() != units.size())
    return false;
  const auto digest = [](std::string_view value) {
    return value.size() == 64 &&
           value.find_first_not_of("0123456789abcdef") == value.npos;
  };
  std::set<std::pair<std::string, std::string>> actual, covered;
  std::map<std::string, std::string> artifacts;
  for (const auto &object : objects)
    if (!actual.emplace(object.name, hash(object.bytes)).second)
      return false;
  for (const auto &unit : units) {
    if (!digest(unit.library) || !digest(unit.artifactDigest) ||
        !digest(unit.nativeClosure) || !digest(unit.objectDigest) ||
        !unit.records.first ||
        !artifacts.emplace(unit.library, unit.artifactDigest).second ||
        !covered.emplace(unit.objectName, unit.objectDigest).second)
      return false;
    try {
      if (unit.digest() != unit.selectionDigest)
        return false;
    } catch (const std::invalid_argument &) {
      return false;
    }
  }
  if (actual != covered)
    return false;
  for (const auto &unit : units) {
    std::set<std::string> seen;
    for (const auto &dependency : unit.dependencies) {
      const auto selected = artifacts.find(dependency.library);
      if (!seen.insert(dependency.library).second ||
          selected == artifacts.end() || selected->second != dependency.bundle)
        return false;
    }
  }
  return true;
}

bool matchStagedRegionObjects(const NativeLinkRequest &request,
                              const CompilationResult &result,
                              std::span<const LibraryBundleMember> imports,
                              std::span<const RegionSelectedNativeUnit> units) {
  const auto *app = selectedApplicationRegionLinkRecords(result);
  if (!app || app->objectDigests.size() != request.objects().size() ||
      !completeRegionNativeSelection(imports, units))
    return false;
  std::set<std::filesystem::path> seen;
  const auto matches = [&](const std::filesystem::path &path,
                           const std::string &expected) {
    if (path.empty() || !seen.insert(path).second)
      return false;
    std::string error;
    const auto file = digestFile(path, error);
    return file && file->size && file->hash == expected;
  };
  for (std::size_t i = 0; i < app->objectDigests.size(); ++i)
    if (!matches(request.objects()[i], app->objectDigests[i]))
      return false;

  // Native compilation places C/C++ objects before the package members.
  // Without their own coverage, keep that arrangement pending. In either
  // representation the declared order determines which members we observe.
  const auto &inputs = request.inputs();
  const auto &ordered = inputs.orderedLinkOperands;
  if ((ordered.empty() ? inputs.libraryFiles.size() : ordered.size()) !=
      imports.size())
    return false;
  for (std::size_t i = 0; i < imports.size(); ++i) {
    if (!ordered.empty() && ordered[i].kind != NativeLinkOperandKind::File)
      return false;
    const std::filesystem::path path =
        ordered.empty() ? inputs.libraryFiles[i]
                        : std::filesystem::path(ordered[i].value);
    if (!matches(path, hash(imports[i].bytes)))
      return false;
  }
  return true;
}

namespace {
std::string readCompiledLibraryFileBounded(const std::filesystem::path &path,
                                           std::size_t limit) {
  BuildInputs::note(path);
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error)
    throw std::invalid_argument(
        "compiled library input must be a regular file");
  const auto size = std::filesystem::file_size(path, error);
  if (error || size > limit)
    throw std::invalid_argument(
        "compiled library input exceeds the bundle size limit");
  std::ifstream file(path, std::ios::binary);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      file.peek() != std::char_traits<char>::eof() || file.bad())
    throw std::invalid_argument(
        "compiled library input changed or could not be read completely");
  return bytes;
}
} // namespace
std::string readCompiledLibraryFile(const std::filesystem::path &path) {
  return readCompiledLibraryFileBounded(path, libraryBundleByteLimit);
}
void CompiledLibrarySnapshots::retain(
    const std::filesystem::path &path, CompiledLibrarySnapshot snapshot,
    std::vector<std::filesystem::path> sourceFiles,
    LocalPackageProof packageProof) {
  if (path.empty() || !snapshot || snapshot->size() > libraryBundleByteLimit)
    throw std::invalid_argument("invalid compiled library snapshot");
  const auto key = std::filesystem::absolute(path).lexically_normal();
  if (const auto found = artifacts.find(key); found != artifacts.end()) {
    if (found->second.bytes != snapshot && *found->second.bytes != *snapshot)
      throw std::invalid_argument(
          "compiled library selection changed within one build");
    if (!sourceFiles.empty())
      found->second.sourceFiles = std::move(sourceFiles);
    if (packageProof)
      found->second.packageProof = std::move(packageProof);
    return;
  }
  if (artifacts.size() >= 64 ||
      snapshot->size() > libraryBundleByteLimit - bytes)
    throw std::invalid_argument(
        "compiled library snapshots exceed build limits");
  bytes += snapshot->size();
  artifacts.emplace(key, ProjectLibrarySnapshot{std::move(snapshot),
                                                std::move(sourceFiles),
                                                std::move(packageProof)});
}
std::vector<CompiledLibraryImport> CompiledLibrarySnapshots::select(
    std::span<const CompiledLibraryImport> inputs) {
  if (inputs.size() > 64)
    throw std::invalid_argument(
        "at most 64 compiled libraries may be imported");
  std::vector<CompiledLibraryImport> selected(inputs.begin(), inputs.end());
  for (auto &input : selected) {
    if (input.artifact.empty())
      throw std::invalid_argument(
          "compiled library snapshot needs an artifact path");
    const auto key =
        std::filesystem::absolute(input.artifact).lexically_normal();
    if (input.snapshot) {
      retain(key, input.snapshot, input.sourceFiles, input.packageProof);
    } else if (!artifacts.contains(key)) {
      if (artifacts.size() >= 64)
        throw std::invalid_argument(
            "compiled library snapshots exceed build limits");
      std::error_code error;
      const auto size = std::filesystem::file_size(input.artifact, error);
      if (error)
        throw std::invalid_argument("compiled dependency artifact is missing; "
                                    "build its library target first");
      if (size > libraryBundleByteLimit - bytes)
        throw std::invalid_argument(
            "combined compiled libraries exceed the bundle size limit");
      retain(key,
             std::make_shared<const std::string>(readCompiledLibraryFileBounded(
                 input.artifact, libraryBundleByteLimit - bytes)));
    }
    input.snapshot = artifacts.at(key).bytes;
    input.sourceFiles = artifacts.at(key).sourceFiles;
    input.packageProof = artifacts.at(key).packageProof;
  }
  return selected;
}
std::optional<std::string>
compiledScalarProducerInputDiagnostic(const NativeInputs &n) {
  if (!n.cSources.empty() || !n.cppSources.empty() || !n.libraryFiles.empty() ||
      !n.finalLibraryFiles.empty() || !n.libraries.empty() ||
      !n.frameworks.empty() || !n.compilerArguments.empty() ||
      !n.cCompilerArguments.empty() || !n.linkerArguments.empty() ||
      !n.trailingArguments.empty() || !n.orderedLinkOperands.empty() ||
      std::any_of(n.dependencyGroups.begin(), n.dependencyGroups.end(),
                  [](const auto &group) {
                    return !group.cSources.empty() ||
                           !group.cppSources.empty() ||
                           !group.linkOperands.empty() ||
                           !group.includeDirectories.empty() ||
                           !group.libraryDirectories.empty();
                  }) ||
      !n.includeDirectories.empty() || !n.libraryDirectories.empty())
    return "producer must be self-contained and cannot declare native inputs "
           "in this profile";
  return std::nullopt;
}
namespace {
std::string hashFile(const std::filesystem::path &path) {
  std::string error;
  auto digest = digestFile(path, error);
  if (!digest)
    throw std::invalid_argument("cannot hash compatibility input: " + error);
  return digest->hash;
}
std::vector<std::string> runtimeImports(const std::filesystem::path &path,
                                        const TargetInfo &target,
                                        const std::string &expectedDigest) {
  const auto bytes = readCompiledLibraryFile(path);
  if (hash(bytes) != expectedDigest)
    throw std::invalid_argument(
        "compiled library runtime changed during admission");
  return compiledLibrarySupportSymbols(bytes, target);
}
std::vector<CompiledScalarSignature>
legacySignatures(const std::vector<std::string> &keys) {
  if (keys.empty() || keys.size() > 256)
    throw std::invalid_argument("invalid scalar interface count");
  std::size_t total = 0;
  for (const auto &key : keys) {
    if (key.size() > 16384 || key.size() > 1024U * 1024U - total)
      throw std::invalid_argument("scalar interface exceeds metadata limit");
    total += key.size();
  }
  std::vector<CompiledScalarSignature> signatures;
  for (const auto &key : keys)
    signatures.push_back({key, SemanticType::Int32});
  return signatures;
}
std::string recipe(const CompiledScalarSignature &signature) {
  return signature.resultRecipe.empty()
             ? writePersistentType(signature.result, PersistentTypeRegistry{})
             : signature.resultRecipe;
}
PersistentFunctionKey decodedKey(const CompiledScalarSignature &signature) {
  return readPersistentFunctionKey(
      signature.key,
      compiledInterfaceSyntheticRegistry(signature.typeMetadata));
}
constexpr std::string_view interfaceMagic = "gti.callable-interface.4\n";
constexpr std::string_view storageInterfaceMagic = "gti.callable-interface.5\n";
// Each function also says whether its borrow relations are known. In an older
// interface they are not.
constexpr std::string_view relationInterfaceMagic =
    "gti.callable-interface.6\n";
std::string interface(const std::vector<CompiledScalarSignature> &signatures) {
  if (signatures.empty() || signatures.size() > 256)
    throw std::invalid_argument("invalid callable interface count");
  std::size_t total = 0;
  for (const auto &signature : signatures) {
    for (const auto *value :
         {&signature.key, &signature.typeMetadata, &signature.resultRecipe}) {
      if (value->size() > 1024U * 1024U - total)
        throw std::invalid_argument(
            "callable interface exceeds metadata limit");
      total += value->size();
    }
    if (signature.key.size() > 16384)
      throw std::invalid_argument("callable key exceeds metadata limit");
  }
  auto sorted = signatures;
  std::sort(sorted.begin(), sorted.end(),
            [](const auto &a, const auto &b) { return a.key < b.key; });
  const bool hasStorageContracts =
      std::ranges::any_of(sorted, &CompiledScalarSignature::noAmbientStorage);
  const bool hasRelations =
      std::ranges::any_of(sorted, [](const auto &signature) {
        return !signature.relationPositions.empty();
      });
  std::string out(hasRelations          ? relationInterfaceMagic
                  : hasStorageContracts ? storageInterfaceMagic
                                        : interfaceMagic);
  std::string previous;
  for (const auto &signature : sorted) {
    if (signature.key == previous)
      throw std::invalid_argument("duplicate callable interface declaration");
    previous = signature.key;
    (void)compiledInterfaceCallableSource(signature);
    field(out, signature.key);
    field(out, recipe(signature));
    field(out, signature.typeMetadata);
    field(out, signature.borrow.origin == BorrowOriginKind::None ? "none"
                                                                 : "argument");
    field(out, std::to_string(signature.borrow.parameter));
    field(out,
          signature.borrow.access == AccessMode::ReadOnly ? "read" : "mut");
    field(out, signature.codegenAttributes.inlining == FunctionInlining::Default
                   ? "default"
               : signature.codegenAttributes.inlining == FunctionInlining::Hint
                   ? "hint"
                   : "never");
    field(out, signature.codegenAttributes.cold ? "1" : "0");
    if (hasStorageContracts || hasRelations)
      field(out, signature.noAmbientStorage ? "none" : "unknown");
    if (hasRelations)
      field(out, signature.relationPositions);
    out += '\n';
    if (out.size() > 1024U * 1024U)
      throw std::invalid_argument("callable interface exceeds metadata limit");
  }
  return out;
}
std::vector<CompiledScalarSignature> readInterface(std::string_view bytes) {
  const bool hasRelations = bytes.starts_with(relationInterfaceMagic);
  const bool hasStorageContracts =
      hasRelations || bytes.starts_with(storageInterfaceMagic);
  const std::string_view header = hasRelations          ? relationInterfaceMagic
                                  : hasStorageContracts ? storageInterfaceMagic
                                                        : interfaceMagic;
  if (bytes.size() > 1024U * 1024U || !bytes.starts_with(header))
    throw std::invalid_argument("unsupported compiled interface profile");
  auto rest = bytes.substr(header.size());
  std::vector<CompiledScalarSignature> signatures;
  while (!rest.empty()) {
    if (signatures.size() >= 256)
      throw std::invalid_argument("invalid callable interface count");
    CompiledScalarSignature signature;
    signature.key = takeField(rest);
    signature.resultRecipe = takeField(rest);
    signature.typeMetadata = takeField(rest);
    signature.result = readPersistentType(
        signature.resultRecipe,
        compiledInterfaceSyntheticRegistry(signature.typeMetadata));
    const auto origin = takeField(rest);
    if (origin != "none" && origin != "argument")
      throw std::invalid_argument("invalid compiled borrow origin");
    signature.borrow.origin =
        origin == "none" ? BorrowOriginKind::None : BorrowOriginKind::Argument;
    const auto parameter = takeField(rest);
    const auto [end, error] =
        std::from_chars(parameter.data(), parameter.data() + parameter.size(),
                        signature.borrow.parameter);
    if (error != std::errc{} || end != parameter.data() + parameter.size() ||
        signature.borrow.parameter > 256)
      throw std::invalid_argument("invalid compiled borrow parameter");
    const auto access = takeField(rest);
    if (access != "read" && access != "mut")
      throw std::invalid_argument("invalid compiled borrow access");
    signature.borrow.access =
        access == "read" ? AccessMode::ReadOnly : AccessMode::Mutable;
    const auto inlining = takeField(rest);
    if (inlining != "default" && inlining != "hint" && inlining != "never")
      throw std::invalid_argument("invalid compiled inlining policy");
    signature.codegenAttributes.inlining =
        inlining == "default" ? FunctionInlining::Default
        : inlining == "hint"  ? FunctionInlining::Hint
                              : FunctionInlining::Never;
    const auto cold = takeField(rest);
    if (cold != "0" && cold != "1")
      throw std::invalid_argument("invalid compiled cold policy");
    signature.codegenAttributes.cold = cold == "1";
    if (hasStorageContracts) {
      const auto storage = takeField(rest);
      if (storage != "none" && storage != "unknown")
        throw std::invalid_argument(
            "invalid compiled persistent storage contract");
      signature.noAmbientStorage = storage == "none";
    }
    if (hasRelations) {
      signature.relationPositions = takeField(rest);
      if (!signature.relationPositions.empty()) {
        const auto row = decodeRegionRelations(signature.relationPositions);
        if (!row.determined || !row.pairs.empty())
          throw std::invalid_argument("invalid compiled borrow relations");
      }
    }
    if (rest.empty() || rest.front() != '\n')
      throw std::invalid_argument("malformed callable interface");
    rest.remove_prefix(1);
    signatures.push_back(std::move(signature));
  }
  if (interface(signatures) != bytes)
    throw std::invalid_argument("noncanonical callable interface");
  return signatures;
}
std::string
libraryIdentity(const std::vector<CompiledScalarSignature> &signatures) {
  const auto owner = decodedKey(signatures.front()).owner;
  for (const auto &signature : signatures) {
    const auto candidate = decodedKey(signature).owner;
    if (candidate.package != owner.package || candidate.target != owner.target)
      throw std::invalid_argument(
          "compiled library keys must belong to one package target");
  }
  std::string identity = "gti.scalar-library.1";
  field(identity, owner.package);
  field(identity, owner.target);
  return hash(identity);
}
struct InstalledModule {
  std::string_view target;
  std::string_view entry;
  std::string_view facade;
};
constexpr InstalledModule installedModules[] = {
#include "gti/installed_stdlib_modules.inc"
};
constexpr std::string_view toolchainPackageName = "gti-std";
enum class LibraryProfile { Project, InstalledStdlib, ToolchainPackage };
LibraryProfile producerProfile(const SourceGraph &graph,
                               const CompiledLibraryTarget *target) {
  const auto *root = graph.findUnit(graph.entryUnit());
  if (target && target->package == toolchainPackageName && target->packageCode)
    return LibraryProfile::ToolchainPackage;
  if (!target || target->package != toolchainPackageName || !root ||
      root->role != SourceUnitRole::StandardLibrary)
    return LibraryProfile::Project;
  // Installed modules can be shared across unrelated application defines only
  // when the entire producer closure neither reads nor writes such flags.
  for (const auto &unit : graph.sourceUnits()) {
    if (unit.role == SourceUnitRole::Application ||
        std::ranges::any_of(unit.configurationTokens, [](const auto &token) {
          return token.kind == ConfigurationTokenKind::Flag;
        }))
      throw std::invalid_argument(
          "an installed standard library must have a toolchain-owned, "
          "flag-independent source closure");
  }
  return LibraryProfile::InstalledStdlib;
}
LlvmBackendOptions libraryBackendOptions(const CompilationRequest &request,
                                         LibraryProfile profile) {
  auto options = llvmBackendOptions(request);
  options.distributedLibrary = profile != LibraryProfile::Project;
  return options;
}
// Native code for standard-library functions, built with the toolchain from
// cmake/precompiled-stdlib. A build that cannot use it compiles the same
// functions from source.
struct ToolchainPackage {
  std::string digest;
  std::shared_ptr<const CheckedPackageEntries> entries;
  std::set<std::string> units;
  LibraryBundleMember object;
  std::string library;
  std::string nativeClosure;
  std::vector<LibraryBundleDependency> dependencies;
};
std::shared_ptr<const ToolchainPackage>
toolchainPackage(const CompilationRequest &, const std::filesystem::path &,
                 std::string *unused = nullptr);
std::string templateLibraryIdentity(const CompiledLibraryTarget &target);
LibraryBundleIdentity
environment(const CompilationRequest &request,
            const std::filesystem::path &runtime,
            LibraryProfile profile = LibraryProfile::Project,
            std::string *otherEngine = nullptr) {
  if (request.backend() != BackendKind::Llvm || request.debugInfo() ||
      request.llvmInstrumentation() != LlvmInstrumentationMode::None ||
      request.program().kind != ProgramKind::Executable ||
      request.program().testSuite)
    throw std::invalid_argument(
        "unsupported compiled scalar build configuration");
  std::string error;
  auto backend = queryLlvmBackendIdentity(
      request.target(), libraryBackendOptions(request, profile), error);
  if (!backend)
    throw std::invalid_argument(error);
  LibraryBundleIdentity id;
  id.target = backend->triple;
  if (auto image = digestCompilerImage(backend->compilerExecutable, error))
    id.toolchain = std::move(image->hash);
  else
    throw std::invalid_argument("cannot hash compatibility input: " + error);
  id.runtime = hashFile(runtime);
  std::string config;
  for (const auto &s : {backend->schema, backend->llvmVersion, backend->triple,
                        backend->dataLayout, backend->cpu, backend->tuneCpu,
                        backend->features, backend->instrumentation})
    field(config, s);
  for (auto value : {backend->privateAbi, backend->relocation,
                     backend->codeModel, backend->codegenOptimization})
    field(config, std::to_string(value));
  field(config, std::to_string(
                    static_cast<unsigned>(request.target().executionProfile)));
  if (profile == LibraryProfile::InstalledStdlib) {
    field(config, "gti.flag-independent-stdlib.1");
  } else if (profile == LibraryProfile::ToolchainPackage) {
    // The archive's unit digests cover whatever flags selected.
    field(config, "gti.toolchain-package.1");
  } else {
    field(config, request.target().build.key());
    field(config, std::to_string(request.configurationFlags().size()));
    for (const auto &flag : request.configurationFlags())
      field(config, flag);
    field(config, std::to_string(request.declaredConfigurationFlags().size()));
    for (const auto &flag : request.declaredConfigurationFlags())
      field(config, flag);
  }
  field(config, std::to_string(static_cast<unsigned>(request.optimization())));
  field(config, request.target().runtimeCapabilities.threads ? "threads"
                                                             : "no-threads");
  // A per-function row says nothing about the producer's other bodies.
  // Require the complete producer check for every bundle in the closure,
  // including either macro engine and imports reached only for their effects.
  if (request.borrowCheck().needsProof()) {
    field(config, "gti.required-regions");
    field(config, regionRulesVersion);
  }
  if (request.borrowCheck().enforce) {
    field(config, "gti.native-caller-store");
    field(config, regionRulesVersion);
  }
  // A package object can call the toolchain's package, and so needs the same
  // one wherever it links.
  if (profile == LibraryProfile::Project)
    if (const auto package = toolchainPackage(request, runtime)) {
      field(config, "toolchain-package");
      field(config, package->digest);
    }
  // A project's library holds what its macros expanded to. The toolchain's own
  // serves programs of both engines.
  if (profile == LibraryProfile::Project) {
    const std::string_view engine = proceduralEngine();
    if (otherEngine) {
      auto other = config;
      field(other, "macro-engine");
      field(other, engine == "aot" ? "interpreter" : "aot");
      *otherEngine = hash(other);
    }
    field(config, "macro-engine");
    field(config, engine);
  }
  id.configuration = hash(config);
  return id;
}
std::shared_ptr<const ToolchainPackage>
toolchainPackage(const CompilationRequest &request,
                 const std::filesystem::path &runtime, std::string *unused) {
  const auto &target = request.target();
  // The package has no region rows, and a build that keeps rows needs those of
  // every body. Such a build has cache keys of its own.
  if (request.borrowCheck().records() != RegionRecordMode::Disabled ||
      !request.standardLibrary().useInstalledBundles ||
      request.backend() != BackendKind::Llvm ||
      (request.optimization() != OptimizationLevel::O0 &&
       request.optimization() != OptimizationLevel::O3) ||
      request.debugInfo() ||
      request.llvmInstrumentation() != LlvmInstrumentationMode::None ||
      request.program().kind != ProgramKind::Executable ||
      request.program().testSuite ||
      target.executionProfile != ExecutionProfile::SingleThreaded ||
      !target.runtimeCapabilities.threads)
    return {};
  const auto *profile =
      request.optimization() == OptimizationLevel::O3 ? "release" : "dev";
  const auto relative = std::filesystem::path("precompiled-stdlib") /
                        "packages" / targetTriple(target) / profile /
                        "std.gtilib";
  // Beside the installed sources, or beside a compiler in its build tree.
  std::error_code error;
  auto artifact =
      std::filesystem::weakly_canonical(request.standardLibrary().root, error)
          .parent_path() /
      relative;
  if (!std::filesystem::is_regular_file(artifact, error)) {
    std::string unavailable;
    const auto backend = queryLlvmBackendIdentity(
        target, libraryBackendOptions(request, LibraryProfile::Project),
        unavailable);
    if (!backend)
      return {};
    artifact =
        std::filesystem::path(backend->compilerExecutable).parent_path() /
        relative;
    if (!std::filesystem::is_regular_file(artifact, error))
      return {};
  }
  const auto stamp = std::filesystem::last_write_time(artifact, error);
  if (error)
    return {};
  // One build asks for every target it makes.
  static std::mutex mutex;
  struct Loaded {
    std::shared_ptr<const ToolchainPackage> package;
    std::string unused;
  };
  static std::map<std::string, Loaded> loaded;
  std::string key;
  field(key, artifact.string());
  field(key, std::to_string(static_cast<long long>(
                 std::chrono::duration_cast<std::chrono::nanoseconds>(
                     stamp.time_since_epoch())
                     .count())));
  field(key, runtime.string());
  const std::lock_guard lock(mutex);
  const auto [found, added] = loaded.try_emplace(key);
  auto &result = found->second.package;
  auto &reason = found->second.unused;
  if (added) {
    reason = "its archive is damaged";
    try {
      const auto bytes = readCompiledLibraryFile(artifact);
      auto digest = hash(bytes);
      // Executable input: require the receipt its producer wrote with it.
      if (readCompiledLibraryFileBounded(artifact.string() + ".sha256", 65) !=
          digest + "\n")
        throw std::invalid_argument("damaged toolchain package");
      auto bundle = decodeLibraryBundle(bytes);
      auto expected =
          environment(request, runtime, LibraryProfile::ToolchainPackage);
      CompiledLibraryTarget producer;
      producer.package = toolchainPackageName;
      producer.target = "std";
      expected.library = templateLibraryIdentity(producer);
      expected.sources = bundle.identity.sources;
      reason = "another compiler, runtime or configuration built it";
      requireLibraryBundleCompatibility(bundle, expected, {});
      reason = "its archive is damaged";
      auto package = readPackage(bundle);
      if (package.nativeClosure.empty() || package.symbols.empty()) {
        reason = "its archive holds no usable functions";
        throw std::invalid_argument("incomplete toolchain package");
      }
      if (!package.storage.empty()) {
        reason = "one of its functions may access program storage";
        throw std::invalid_argument("toolchain package accesses storage");
      }
      auto imports = runtimeImports(runtime, target, expected.runtime);
      imports.insert(imports.end(), package.foreignImports.begin(),
                     package.foreignImports.end());
      verifyCompiledScalarObject(
          bundle.objects.front().bytes, target,
          {package.symbols.begin(), package.symbols.end()}, imports);
      auto entries = std::make_shared<CheckedPackageEntries>();
      entries->scope = expected.library + package.nativeClosure;
      entries->symbols = std::move(package.symbols);
      entries->retentions = std::move(package.retentions);
      entries->relations = std::move(package.relations);
      entries->regionLinkInventory = std::move(package.regionLinkInventory);
      entries->regionLinkRows = std::move(package.regionLinkRows);
      entries->toolchain = true;
      result = std::make_shared<const ToolchainPackage>(ToolchainPackage{
          std::move(digest), std::move(entries),
          std::move(package.checkedUnits), std::move(bundle.objects.front()),
          expected.library, std::move(package.nativeClosure),
          std::move(bundle.dependencies)});
      reason.clear();
    } catch (const std::exception &) {
      // The program compiles from source.
    }
  }
  if (unused)
    *unused = reason;
  return result;
}
// Offers the package's definitions to the standard library this program
// loaded, if those are the sources that built it.
bool attachToolchainPackage(const CompilationRequest &request,
                            const ToolchainPackage &package,
                            CompilationInputs &inputs) {
  auto &graph = inputs.sourceGraph;
  if (!inputs.succeeded() || graph.isCompilerTrusted(graph.entryUnit()))
    return false;
  std::vector<SourceUnitId> roots;
  for (const auto &unit : graph.sourceUnits())
    if (graph.isCompilerTrusted(unit.id))
      roots.push_back(unit.id);
  const auto current = packageBodyContext(request, inputs, roots);
  if (current.digest.empty() ||
      !std::ranges::includes(package.units, current.units))
    return false;
  for (const auto id : roots)
    graph.attachPackageEntries(id, package.entries);
  return true;
}
struct ScalarSelection {
  std::vector<CompiledInterfaceUnit> units;
  std::map<SourceUnitId, std::vector<SourceSpan>> declarations;
  std::vector<std::string> functions;
  bool needsDependencySource = false;
};
class ScalarBackend final : public Backend {
public:
  ScalarBackend(std::vector<CompiledScalarSignature> signatures,
                SourceUnitId root, Backend &backend,
                std::optional<ScalarSelection> selection = {},
                std::vector<CompiledScalarImport> imported = {},
                CompiledMirBodies *mirOutput = nullptr)
      : signatures(std::move(signatures)), imports(std::move(imported)),
        root(root), producer(true), backend(backend),
        selection(std::move(selection)), mirOutput(mirOutput) {}
  ScalarBackend(std::vector<CompiledScalarImport> imports, Backend &backend)
      : imports(std::move(imports)), backend(backend) {}
  void selectModule(std::string identity, std::string rootPath,
                    std::map<std::string, std::string> dependencies) {
    moduleDependencies_ = std::move(dependencies);
    moduleIdentity = std::move(identity);
    stdlibRoot = std::filesystem::weakly_canonical(rootPath).string();
  }
  const auto &selectedModuleData() const { return moduleData; }
  void importModuleEntries(std::vector<CompiledModuleImport> entries,
                           std::string rootPath) {
    moduleImports = std::move(entries);
    if (!moduleImports.empty())
      stdlibRoot = std::filesystem::weakly_canonical(rootPath).string();
  }
  const auto &selectedModuleEntries() const { return moduleEntries; }
  bool interfaceNeedsSource() const { return needsSource; }
  const std::vector<CompiledScalarSignature> &selectedSignatures() const {
    return signatures;
  }
  std::string_view name() const override { return "llvm-compiled-scalar"; }
  bool reachedCodeOnly() const override { return backend.reachedCodeOnly(); }
  BackendArtifact generate(LoweredProgram program) override {
    std::optional<LoweredProgram> bound;
    try {
      if (!moduleIdentity.empty()) {
        moduleEntries = CompiledScalarUnitBuilder().selectModuleEntries(
            program, root, selection->functions, moduleIdentity);
        std::vector<CompiledModuleImport> scoped;
        auto scope = std::make_shared<CompiledModuleScope>(
            CompiledModuleScope{moduleIdentity, {}, moduleDependencies_});
        for (const auto &entry : moduleEntries)
          scoped.push_back({root, entry, scope});
        bound = CompiledScalarUnitBuilder().bindModuleEntries(
            std::move(program), scoped, true, stdlibRoot);
        for (const auto &[id, symbol] : bound->compiledModuleStorage())
          moduleData.push_back(symbol);
        std::ranges::sort(moduleData);
      } else if (producer) {
        std::vector<CompiledScalarImport> exports;
        if (selection) {
          try {
            if (selection->needsDependencySource)
              throw std::invalid_argument(
                  "public library or its implementation requires a dependency "
                  "source interface");
            for (const auto &unit : selection->units) {
              const auto &surface = selection->declarations.at(unit.sourceUnit);
              if (surface.empty() && selection->functions.empty())
                continue;
              auto group = CompiledScalarUnitBuilder().selectExports(
                  program, unit.sourceUnit, unit.owner, selection->functions,
                  imports, surface, selection->units);
              for (auto &signature : group) {
                exports.push_back({signature, unit.sourceUnit});
                signatures.push_back(std::move(signature));
              }
            }
            if (exports.empty())
              throw std::invalid_argument("public interface requires source: "
                                          "no representable callables");
          } catch (const std::invalid_argument &) {
            needsSource = selection->functions.empty();
            throw;
          }
        } else {
          for (const auto &signature : signatures)
            exports.push_back({signature, root});
        }
        (void)interface(signatures);
        (void)libraryIdentity(signatures);
        bound = CompiledScalarUnitBuilder().bindScoped(std::move(program),
                                                       exports, imports);
        if (!selection)
          CompiledScalarUnitBuilder::addRelations(*bound, signatures);
        if (mirOutput) {
          for (const auto &binding : bound->compiledScalarBindings()) {
            if (binding.imported)
              continue;
            const auto *function =
                bound->mir().findFunctionInstance(binding.function);
            if (auto body = projectCompiledMir(bound->mir(), *function))
              mirOutput->emplace(binding.symbol, std::move(body));
          }
        }
      } else {
        bound = CompiledScalarUnitBuilder().bindImports(std::move(program),
                                                        imports);
        bound = CompiledScalarUnitBuilder().bindModuleEntries(
            std::move(*bound), moduleImports, false, stdlibRoot);
      }
    } catch (const std::invalid_argument &error) {
      throw BackendUnsupportedError(error.what());
    }
    return backend.generate(std::move(*bound));
  }

private:
  std::vector<CompiledScalarSignature> signatures;
  std::vector<CompiledScalarImport> imports;
  SourceUnitId root = 0;
  bool producer = false;
  bool needsSource = false;
  Backend &backend;
  std::optional<ScalarSelection> selection;
  CompiledMirBodies *mirOutput = nullptr;
  std::map<std::string, std::string> moduleDependencies_;
  std::string moduleIdentity;
  std::string stdlibRoot;
  std::vector<std::string> moduleData;
  std::vector<CompiledModuleEntry> moduleEntries;
  std::vector<CompiledModuleImport> moduleImports;
};
std::string templateLibraryIdentity(const CompiledLibraryTarget &target) {
  std::string identity = "gti.generic-library.1";
  field(identity, target.package);
  field(identity, target.target);
  return hash(identity);
}

constexpr std::string_view nativeModuleMagic = "gti.module-native.1\n";
using ModuleDependencies = std::map<std::string, std::string>;
std::string dependencyFields(const ModuleDependencies &dependencies) {
  std::string bytes;
  for (const auto &[path, digest] : dependencies) {
    field(bytes, path);
    field(bytes, digest);
  }
  return bytes;
}
ModuleDependencies moduleDependencies(const FrontendResult &frontend,
                                      const std::filesystem::path &rootPath) {
  // SourceGraph paths are canonical, including for a symlinked sysroot.
  const auto root = std::filesystem::weakly_canonical(rootPath);
  ModuleDependencies dependencies;
  for (const auto &unit : frontend.sourceGraph.sourceUnits()) {
    if (unit.id == frontend.sourceGraph.entryUnit() &&
        unit.role != SourceUnitRole::StandardLibrary)
      continue;
    auto path = unit.path.lexically_relative(root);
    const auto *source = frontend.sources.find(unit.path.string());
    if (path.empty() || path.is_absolute() || *path.begin() == ".." ||
        !source ||
        std::ranges::any_of(unit.configurationTokens, [](const auto &t) {
          return t.kind == ConfigurationTokenKind::Flag;
        }))
      throw std::invalid_argument("native module requires a self-contained, "
                                  "flag-independent toolchain dependency");
    dependencies.emplace(path.generic_string(),
                         moduleSourceIdentity(*source, unit));
  }
  return dependencies;
}
void validateModuleDependencies(const CompiledLibraryInputs &inputs,
                                const std::filesystem::path &rootPath) {
  if (!inputs.compilation.succeeded() || inputs.moduleImports.empty())
    return;
  const auto root = std::filesystem::weakly_canonical(rootPath);
  std::set<const CompiledModuleScope *> checked;
  std::map<std::string, std::string> observed;
  for (const auto &binding : inputs.moduleImports) {
    if (!checked.insert(binding.scope.get()).second)
      continue;
    for (const auto &[name, digest] : binding.scope->dependencies) {
      auto [it, fresh] = observed.try_emplace(name);
      if (fresh) {
        const auto path = (root / name).string();
        const auto &graph = inputs.compilation.sourceGraph;
        const auto *unit = graph.findUnit(graph.sourceUnitForPath(path));
        if (unit && unit->compiledTemplate)
          it->second = unit->compiledTemplate->installedSourceDigest;
        else if (unit) {
          if (auto source = inputs.compilation.sources.find(path))
            it->second = moduleSourceIdentity(*source, *unit);
        }
      }
      if (it->second != digest)
        throw std::invalid_argument(
            "native module dependency differs from producer: " + name);
    }
  }
}
std::string nativeModuleIdentity(const LibraryBundleIdentity &id,
                                 std::string_view recipe,
                                 const ModuleDependencies &deps) {
  std::string identity;
  field(identity, id.library);
  field(identity, id.sources);
  field(identity, hash(recipe));
  field(identity, dependencyFields(deps));
  return hash(identity);
}
std::string nativeModuleInterface(std::string_view recipe,
                                  std::span<const CompiledModuleEntry> entries,
                                  std::span<const std::string> data,
                                  const ModuleDependencies &deps) {
  std::string out(nativeModuleMagic);
  field(out, recipe);
  field(out, dependencyFields(deps));
  std::string storage;
  for (const auto &symbol : data)
    field(storage, symbol);
  field(out, storage);
  for (const auto &entry : entries) {
    field(out, entry.name);
    field(out, std::to_string(entry.offset));
    field(out, entry.mayFail ? "status" : "value");
  }
  return out;
}
struct NativeModule {
  std::string_view recipe;
  std::shared_ptr<const CompiledModuleScope> scope;
  std::vector<CompiledModuleEntry> entries;
  std::vector<std::string> symbols;
};
NativeModule readNativeModule(const LibraryBundle &bundle) {
  auto bytes = std::string_view(bundle.interfaceMetadata);
  if (!bytes.starts_with(nativeModuleMagic) || bundle.templateOnly ||
      !bundle.optimizationBodies.empty() || !bundle.dependencies.empty() ||
      bundle.objects.size() != 1 || bundle.objects.front().name != "unit.o")
    throw std::invalid_argument("invalid native module envelope");
  bytes.remove_prefix(nativeModuleMagic.size());
  NativeModule module{takeField(bytes)};
  auto scope = std::make_shared<CompiledModuleScope>();
  auto deps = takeField(bytes);
  while (!deps.empty()) {
    auto path = takeField(deps);
    auto digest = takeField(deps);
    const std::filesystem::path relative(path);
    if (path.empty() || relative.is_absolute() ||
        relative.lexically_normal() != relative || *relative.begin() == ".." ||
        relative.extension() != ".gti" ||
        path.find_first_of("\\:") != path.npos || digest.size() != 64 ||
        digest.find_first_not_of("0123456789abcdef") != digest.npos ||
        scope->dependencies.size() >= 256 ||
        !scope->dependencies.emplace(path, digest).second)
      throw std::invalid_argument("invalid native module dependency identity");
  }
  const auto identity =
      nativeModuleIdentity(bundle.identity, module.recipe, scope->dependencies);
  scope->identity = identity;
  auto storage = takeField(bytes);
  while (!storage.empty()) {
    auto symbol = takeField(storage);
    constexpr auto prefix = compiledModuleDataPrefix;
    if (scope->dataSymbols.size() >= 256 || !symbol.starts_with(prefix) ||
        symbol.size() != prefix.size() + 64 ||
        symbol.substr(prefix.size()).find_first_not_of("0123456789abcdef") !=
            symbol.npos ||
        (!scope->dataSymbols.empty() && symbol <= scope->dataSymbols.back()))
      throw std::invalid_argument("invalid native module storage symbol");
    scope->dataSymbols.emplace_back(symbol);
    module.symbols.emplace_back(symbol);
  }
  module.scope = std::move(scope);
  while (!bytes.empty()) {
    auto name = takeField(bytes);
    auto number = takeField(bytes);
    auto failure = takeField(bytes);
    std::size_t offset = 0;
    auto [end, ec] =
        std::from_chars(number.data(), number.data() + number.size(), offset);
    if (!isCompiledInterfaceName(name) || ec != std::errc{} ||
        end != number.data() + number.size() ||
        (!module.entries.empty() && offset <= module.entries.back().offset) ||
        (failure != "status" && failure != "value") ||
        module.entries.size() >= 256)
      throw std::invalid_argument("invalid native module entry");
    auto symbol =
        compiledModuleSymbol(identity, name, offset, failure == "status");
    module.symbols.push_back(symbol);
    module.entries.push_back(
        {std::string(name), offset, failure == "status", std::move(symbol)});
  }
  if (module.entries.empty() ||
      nativeModuleInterface(
          module.recipe, module.entries, module.scope->dataSymbols,
          module.scope->dependencies) != bundle.interfaceMetadata)
    throw std::invalid_argument("noncanonical native module interface");
  return module;
}
bool requestsNativeModule(const FrontendResult &frontend,
                          const CompiledLibraryTarget *target) {
  if (!target || target->functions.empty() || !frontend.canGenerateCode())
    return false;
  const auto needsRecipe = [&](const SemanticType &type) {
    const auto &value =
        type.kind == SemanticType::Reference && type.arguments.size() == 1
            ? type.arguments.front()
            : type;
    if (!isCompiledScalarResultType(value))
      return true;
    if (value.kind != SemanticType::Class)
      return false;
    const auto &classes = frontend.mir.classInstances();
    const auto owner =
        std::ranges::find(classes, value, &MirClassInstance::type);
    return owner != classes.end() &&
           (owner->requiresActiveCleanup ||
            owner->copyConstructor != SpecialMemberStatus::Generated ||
            owner->destructorStatus != SpecialMemberStatus::Generated);
  };
  for (const auto &f : frontend.mir.functionInstances()) {
    const auto *decl = frontend.semantics.findFunction(f.declaration);
    if (decl && decl->sourceUnit == frontend.sourceGraph.entryUnit() &&
        std::ranges::find(target->functions, decl->qualifiedName) !=
            target->functions.end() &&
        (f.owner || needsRecipe(f.returnType) ||
         std::ranges::any_of(f.parameterTypes, needsRecipe)))
      return true;
  }
  return false;
}
bool exportsGeneric(std::span<const StmtPtr> declarations,
                    bool exported = false) {
  for (const auto &declaration : declarations) {
    const bool visible = exported || declaration->exportKeyword().has_value();
    if (const auto *ns = stmtAs<NamespaceDecl>(declaration.get())) {
      if (exportsGeneric(ns->declarations(), visible))
        return true;
    } else if (visible) {
      if (const auto *type = stmtAs<ClassDecl>(declaration.get());
          type && !type->genericParameters().empty())
        return true;
      if (const auto *function = stmtAs<FunctionDecl>(declaration.get());
          function && !function->genericParameters().empty())
        return true;
    }
  }
  return false;
}

std::optional<std::string> projectModuleMetadata(
    const FrontendResult &frontend, const CompiledLibraryTarget *target,
    LibraryProfile profile, bool compiledDependencies, bool native = false) {
  if (!target || (!native && !target->functions.empty()) ||
      !frontend.canGenerateCode())
    return {};
  const auto &graph = frontend.sourceGraph;
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry)
    return {};
  auto declarations =
      std::span(frontend.program.declarations())
          .subspan(entry->declarationStart, entry->declarationCount);
  if (profile == LibraryProfile::Project && !native &&
      !exportsGeneric(declarations))
    return {};
  if (!entry->moduleDeclaration)
    throw std::invalid_argument(
        "compiled library root must declare a module interface");
  if (compiledDependencies)
    throw std::invalid_argument(
        "dependent module requires a separately packaged dependency closure");
  if (profile == LibraryProfile::Project &&
      std::ranges::any_of(graph.sourceUnits(), [&](const auto &unit) {
        return unit.id != entry->id && unit.role == SourceUnitRole::Application;
      }))
    throw std::invalid_argument(
        "generic module requires a separately packaged project source closure");
  const auto *source = frontend.sources.find(entry->path.string());
  if (!source)
    throw std::invalid_argument("missing generic library source snapshot");
  auto recipe = compileTemplateModule(
      declarations, *source,
      entry->lifetimeNames ? *entry->lifetimeNames : LifetimeNames{},
      entry->embeddedFiles);
  if (profile == LibraryProfile::InstalledStdlib) {
    recipe.installedSourceDigest = moduleSourceIdentity(*source, *entry);
    return encodeTemplateModule(recipe);
  }
  return encodeProjectTemplate(recipe, *source);
}

std::optional<ScalarSelection>
producerSelection(const FrontendResult &frontend,
                  const CompiledLibraryTarget *target, LibraryProfile profile) {
  if (!target || !frontend.sourceValid)
    return std::nullopt;
  const auto &graph = frontend.sourceGraph;
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry || !entry->moduleDeclaration)
    throw std::invalid_argument(
        "compiled library root must declare a module interface");
  if (!frontend.canGenerateCode())
    return std::nullopt;
  ScalarSelection selection;
  selection.functions = target->functions;
  if (selection.functions.empty()) {
    for (const auto &unit : graph.sourceUnits())
      if (unit.packageIdentity &&
          unit.packageIdentity != entry->packageIdentity &&
          unit.role == SourceUnitRole::Application &&
          !unit.compiledScalarInterface)
        selection.needsDependencySource = true;
  }
  std::vector<SourceUnitId> pending{entry->id};
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (selection.declarations.contains(id))
      continue;
    const auto &unit = *graph.findUnit(id);
    if (unit.packageIdentity != entry->packageIdentity ||
        unit.compiledScalarInterface ||
        (unit.role == SourceUnitRole::StandardLibrary &&
         profile != LibraryProfile::InstalledStdlib) ||
        !unit.moduleDeclaration) {
      selection.needsDependencySource = true;
      continue;
    }
    selection.declarations.emplace(id, unit.exportedDeclarations);
    selection.units.push_back({id,
                               {target->package, target->target,
                                unit.moduleDeclaration->lexeme, ""}});
    if (selection.functions.empty())
      for (const auto &edge : graph.dependencyEdges())
        if (edge.source == id &&
            edge.kind == SourceDependencyKind::ExportImport)
          pending.push_back(edge.target);
  }
  return selection;
}

enum class StandardLibraryInput { Source, Installed };
// Whether this program links the toolchain's package: never, when it binds a
// definition, or always because a dependency's object may call one.
enum class ToolchainPackageUse { None, Binding, Dependencies };
CompiledLibraryInputs loadExecutableInputs(
    const CompilationRequest &, const std::filesystem::path &,
    ProgressObserver *, std::unordered_map<std::string, std::string> overlays,
    ToolchainPackageUse, std::span<const std::string> archivedInputs = {},
    std::shared_ptr<const ArchivedPackageInputs> detachedInputs = {});
CompiledLibraryInputs prepareScalarConsumer(
    const CompilationRequest &, std::span<const CompiledLibraryImport>,
    const std::filesystem::path &, ProgressObserver *progress = nullptr,
    StandardLibraryInput standardLibrary = StandardLibraryInput::Source);
std::vector<std::filesystem::path>
producerImplementations(const SourceGraph &graph) {
  std::vector<std::filesystem::path> result;
  for (const auto &unit : graph.sourceUnits())
    if (unit.role == SourceUnitRole::Application &&
        !unit.compiledScalarInterface)
      result.push_back(unit.path);
  return result;
}
std::string producerSources(const CompilationRequest &request,
                            const CompilationInputs &inputs,
                            const CompiledLibraryTarget *target) {
  std::string sources = "gti.compiled-source-graph.3";
  if (target && target->packageCode) {
    field(sources, compileLimitsIdentity(request.compileLimits()));
    field(sources,
          std::to_string(static_cast<unsigned>(request.rawPointerAudit())));
    field(sources, request.rawPointerAuditLibraryFindings() ? "audit-libraries"
                                                            : "normal");
    field(sources, request.requiresFunctionDefinitions() ? "definitions"
                                                         : "declarations");
    const auto &warnings = request.packageWarnings();
    field(sources,
          warnings.dependencyWarnings() ? "dependencies" : "selected-warnings");
    field(sources, warnings.selectedPackage());
    field(sources, std::to_string(warnings.dependencyPackages().size()));
    for (const auto &name : warnings.dependencyPackages())
      field(sources, name);
    field(sources, std::to_string(request.warnings().disabledGroups().size()));
    for (const auto &name : request.warnings().disabledGroups())
      field(sources, name);
  }
  const auto &graph = inputs.sourceGraph;
  field(sources, graph.sourceOwners()
                     ? graph.sourceOwners()->resolutionIdentity()
                     : std::string{});
  auto names = inputs.sources.names();
  std::sort(names.begin(), names.end());
  field(sources, std::to_string(names.size()));
  for (const auto &name : names) {
    field(sources, name);
    field(sources, *inputs.sources.find(name));
    const auto *unit = graph.findUnit(graph.sourceUnitForPath(name));
    field(sources, unit ? unit->packageIdentity.value_or("") : "");
    field(sources,
          unit ? std::to_string(static_cast<unsigned>(unit->role)) : "");
    field(sources,
          unit && unit->compiledScalarInterface ? "compiled" : "source");
    field(sources, unit && unit->entry ? "entry" : "dependency");
    field(sources, unit && unit->prelude ? "prelude" : "ordinary");
    // Embedded inputs are producer dependencies even when the GTI source and
    // configured tokens are unchanged. Hash the immutable loader snapshot,
    // never reopen the path after checking it.
    appendEmbeddedInputs(
        sources, unit ? std::span<const EmbeddedFile>(unit->embeddedFiles)
                      : std::span<const EmbeddedFile>{});
    // Include the actual configured token stream, not a lossy cache digest.
    field(sources,
          std::to_string(unit && unit->tokens ? unit->tokens->size() : 0));
    if (unit && unit->tokens)
      for (const auto &token : *unit->tokens) {
        field(sources, std::to_string(static_cast<unsigned>(token.kind)));
        field(sources, token.lexeme);
      }
  }
  field(sources, std::to_string(target ? target->functions.size() : 0));
  if (target) {
    auto selected = target->functions;
    std::sort(selected.begin(), selected.end());
    for (const auto &name : selected)
      field(sources, name);
  }
  return hash(sources);
}
CompiledScalarLibraryResult
buildScalarLibrary(const CompilationRequest &originalRequest,
                   const std::vector<std::string> &keys,
                   const std::filesystem::path &runtime,
                   const CompiledLibraryTarget *target,
                   std::span<const CompiledLibraryImport> imports = {}) {
  const auto request = target && target->packageCode
                           ? originalRequest.withPackageInterfaces()
                           : originalRequest;
  auto signatures =
      target ? std::vector<CompiledScalarSignature>{} : legacySignatures(keys);
  if (!target) {
    (void)interface(signatures);
    (void)libraryIdentity(signatures);
  }
  auto prepared = imports.empty()
                      ? CompiledLibraryInputs{loadCompilationInputs(request)}
                      : prepareScalarConsumer(request, imports, runtime);
  auto &inputs = prepared.compilation;
  const auto profile = producerProfile(inputs.sourceGraph, target);
  auto id = environment(request, runtime, profile);
  auto allowedImports = runtimeImports(runtime, request.target(), id.runtime);
  id.sources = producerSources(request, inputs, target);
  const auto producerRequest = request.withApplicationBodies();
  // A conventional single-module generic dependency used to stop after
  // producing its template recipe. Keep that distribution format for explicit
  // targets, but use the same verified object producer for automatic builds.
  std::optional<FrontendResult> analysed;
  std::optional<CompiledLibraryTarget> upgraded;
  const bool mayUpgrade = target && target->automatic && !target->packageCode &&
                          target->functions.empty() &&
                          profile == LibraryProfile::Project &&
                          inputs.succeeded() && imports.empty();
  // Only a package object may call into the toolchain's.
  const auto toolchain = target && profile == LibraryProfile::Project &&
                                 (target->packageCode || mayUpgrade)
                             ? toolchainPackage(request, runtime)
                             : nullptr;
  const bool bound =
      toolchain && attachToolchainPackage(request, *toolchain, inputs);
  if (bound)
    allowedImports.insert(allowedImports.end(),
                          toolchain->entries->symbols.begin(),
                          toolchain->entries->symbols.end());
  if (mayUpgrade) {
    analysed.emplace(
        detail::analyzeForArtifact(producerRequest, inputs, nullptr));
    if (projectModuleMetadata(*analysed, target, profile, false)) {
      upgraded = *target;
      upgraded->packageCode = true;
      target = &*upgraded;
      id.sources = producerSources(request, inputs, target);
    } else if (bound) {
      analysed.reset();
      inputs.sourceGraph.clearVerifiedPackageBodies();
    }
  }
  if (target && target->packageCode && inputs.succeeded()) {
    CompiledScalarLibraryResult result;
    id.library = templateLibraryIdentity(*target);
    LlvmPackageCode code{.producer = true};
    code.allowBindings = true;
    code.inlineInConsumer = request.optimization() != OptimizationLevel::O0;
    // Its consumers read no storage contract. One function that has one would
    // make them refuse the whole archive.
    code.omitStorageAccess = profile == LibraryProfile::ToolchainPackage;
    code.runtimeSymbols.insert(allowedImports.begin(), allowedImports.end());
    auto archive =
        snapshotPackage(inputs, *target, id.library, code, result.sourceFiles);
    auto options = libraryBackendOptions(request, profile);
    options.codegen = {};
    options.packageCode = &code;
    auto closure =
        packageBodyContext(request, inputs, {inputs.sourceGraph.entryUnit()});
    // The loader also checks registered public modules that are not
    // imported by the root. Keep its exact digest (and native identity)
    // separate from the per-unit evidence for these additional closures.
    if (!closure.digest.empty() && profile == LibraryProfile::Project) {
      std::vector<SourceUnitId> additional;
      for (const auto &path : result.sourceFiles)
        if (auto id = inputs.sourceGraph.sourceUnitForPath(path.string());
            id && !closure.closure.contains(id))
          additional.push_back(id);
      if (!additional.empty()) {
        auto extra = packageBodyContext(request, inputs, std::move(additional));
        closure.units.merge(extra.units);
        closure.closure.merge(extra.closure);
      }
    }
    auto nativeClosure = packageBodyContext(
        request, inputs, {inputs.sourceGraph.entryUnit()}, true);
    auto programs = std::make_shared<compiled_module::PackageStagedPrograms>();
    for (const auto &path : result.sourceFiles)
      programs->includeConstantSource(path.string());
    auto reuse = producerRequest.frontendReuse();
    reuse.hirExpressions = std::make_shared<HirExpressionCache>();
    reuse.mir = std::make_shared<MirVerificationCache>();
    reuse.mir->restoreVerifiedFunctionSnapshot({});
    reuse.mir->setStagedMacroStore(programs);
    if (profile == LibraryProfile::Project && !closure.digest.empty())
      compiled_module::PackageStagedPrograms::bindProducers(*reuse.mir, true);
    std::shared_ptr<StagedDependencyCache> expansions;
    if (!analysed && profile == LibraryProfile::Project &&
        !closure.digest.empty()) {
      expansions = std::make_shared<StagedDependencyCache>();
      expansions->prepare(closure.digest, {}, {});
      for (const auto &path : result.sourceFiles)
        if (auto unit = inputs.sourceGraph.sourceUnitForPath(path.string());
            unit && closure.closure.contains(unit))
          reuse.mir->packageExpansions.emplace(unit, expansions);
    }
    compiled_module::NativeEntryRows nativeRows;
    auto frontend = analysed ? std::move(*analysed)
                             : detail::analyzeForArtifact(
                                   producerRequest.withFrontendReuse(reuse),
                                   std::move(inputs), nullptr);
    if (request.rawPointerAudit() == RawPointerAuditMode::Off &&
        frontend.canGenerateCode() && !closure.digest.empty() &&
        // A warning about a global says nothing about the code that is reused.
        std::ranges::all_of(frontend.diagnostics,
                            [](const Diagnostic &diagnostic) {
                              return diagnostic.group == "global-destructor";
                            }) &&
        !frontend.hadSuppressedDiagnostics) {
      archive.checkedClosure = std::move(closure.digest);
      if (closure.units.size() <= compiled_module::maxCheckedUnits)
        archive.checkedUnits = std::move(closure.units);
      // The toolchain's package serves its native code alone.
      if (profile == LibraryProfile::Project) {
        archive.verifiedBodies = reuse.mir->verifiedFunctionSnapshot();
        archive.hirExpressions = reuse.hirExpressions->snapshot();
        if (expansions)
          programs->write(expansionRow(), expansions->snapshot());
        archive.stagedPrograms = programs->take();
      }
      compiled_module::collectCheckedFunctions(archive, frontend, *target,
                                               code);
      if (code.allowBindings && !nativeClosure.digest.empty()) {
        archive.nativeClosure = nativeClosure.digest;
        // Keep the complete verified source-unit contribution. The native
        // entry set below can be smaller (private helpers, inlining). It is
        // not an independent proof that every linked unit has been seen.
        std::tie(code.regionLinkInventory, code.regionLinkRows) =
            regionLinkRecordsForUnit(frontend,
                                     id.library + archive.nativeClosure);
        auto entries = projectPackageEntries(
            frontend.sourceGraph, frontend.semantics, frontend.hir,
            frontend.mir, id.library + nativeClosure.digest,
            code.storageEffects, code.retentions, code.relations,
            code.storageSymbols);
        std::erase_if(code.storageSymbols, [&](const auto &item) {
          const auto *s = frontend.semantics.database().findSymbol(item.first);
          return !s || !nativeClosure.closure.contains(s->sourceUnit);
        });
        const auto owned = [&](const auto &instances, auto rows) {
          std::erase_if(rows, [&](const auto &row) {
            const auto unit = instances.at(row.first - 1).sourceUnit;
            return !nativeClosure.closure.contains(unit) ||
                   (!code.sourceScopes.contains(unit) &&
                    !frontend.sourceGraph.isCompilerTrusted(unit));
          });
          return rows;
        };
        code.checkedEntries = owned(frontend.hir.functionInstances(),
                                    std::move(entries.functions));
        code.checkedConstructors = owned(frontend.hir.constructorInstances(),
                                         std::move(entries.constructors));
        code.checkedDestructors = owned(frontend.hir.destructorInstances(),
                                        std::move(entries.destructors));
        nativeRows = compiled_module::nativeEntryCandidates(archive, frontend,
                                                            *target, code);
      }
    }
    LlvmBackend native(options);
    result.compilation = detail::generateArtifact(
        producerRequest, std::move(frontend), native, nullptr);
    if (!result.compilation.succeeded())
      return result;
    archive.symbols = std::move(code.symbols);
    archive.storage = std::move(code.storageEffects);
    archive.retentions = std::move(code.retentions);
    archive.relations = std::move(code.relations);
    archive.regionLinkInventory = std::move(code.regionLinkInventory);
    archive.regionLinkRows = std::move(code.regionLinkRows);
    const auto unbound = [&](const auto &row) {
      return !archive.symbols.contains(row.first);
    };
    std::erase_if(archive.retentions, unbound);
    std::erase_if(archive.relations, unbound);
    archive.foreignImports = std::move(code.foreignImports);
    compiled_module::markNativeEntries(archive, nativeRows);
    const auto &object = result.compilation.artifact->singleObject();
    auto packageImports = allowedImports;
    packageImports.insert(packageImports.end(), archive.foreignImports.begin(),
                          archive.foreignImports.end());
    verifyCompiledScalarObject(object, request.target(),
                               {archive.symbols.begin(), archive.symbols.end()},
                               packageImports);
    auto current = imports.empty()
                       ? CompiledLibraryInputs{loadCompilationInputs(request)}
                       : prepareScalarConsumer(request, imports, runtime);
    if (!current.compilation.succeeded() ||
        producerSources(request, current.compilation, target) != id.sources ||
        current.dependencies != prepared.dependencies ||
        hashFile(runtime) != id.runtime)
      throw std::invalid_argument("package inputs changed during compilation");
    result.bundle =
        encodeLibraryBundle({.identity = id,
                             .dependencies = prepared.dependencies,
                             .objects = {{"package.o", object}},
                             .interfaceMetadata = encodePackage(archive),
                             .packageCode = true});
    result.packageProof = recordLocalCompiledPackage(hash(result.bundle));
    return result;
  }
  auto frontend = analysed ? std::move(*analysed)
                           : detail::analyzeForArtifact(
                                 producerRequest, std::move(inputs), nullptr);
  const bool nativeModule = requestsNativeModule(frontend, target);
  auto deps = nativeModule
                  ? moduleDependencies(frontend, request.standardLibrary().root)
                  : ModuleDependencies{};
  auto projected = projectModuleMetadata(
      frontend, target, profile, !prepared.dependencies.empty(), nativeModule);
  if (target && profile == LibraryProfile::InstalledStdlib &&
      frontend.canGenerateCode()) {
    const auto installed = std::ranges::find(installedModules, target->target,
                                             &InstalledModule::target);
    if (installed != std::end(installedModules) &&
        installed->facade.empty() != projected.has_value())
      throw std::invalid_argument(
          "compiled standard library does not match its catalog interface");
  }
  if (projected && !nativeModule) {
    const auto &graph = frontend.sourceGraph;
    auto metadata = std::move(*projected);
    id.library = templateLibraryIdentity(*target);
    auto current = loadCompilationInputs(request);
    if (!current.succeeded() ||
        producerSources(request, current, target) != id.sources ||
        hashFile(runtime) != id.runtime)
      throw std::invalid_argument(
          "generic library inputs changed during compilation");
    CompiledScalarLibraryResult result;
    result.sourceFiles = producerImplementations(graph);
    result.bundle = encodeLibraryBundle(
        {.identity = id, .interfaceMetadata = metadata, .templateOnly = true});
    result.compilation.status = CompilationStatus::Success;
    result.compilation.sources = std::move(frontend.sources);
    result.compilation.diagnostics = std::move(frontend.diagnostics);
    result.compilation.artifact =
        BackendArtifact{.kind = BackendArtifactKind::CompiledInterface,
                        .contents = std::move(metadata)};
    return result;
  }
  auto selection = producerSelection(frontend, target, profile);
  const auto options = libraryBackendOptions(request, profile);
  LlvmBackend native(options);
  CompiledMirBodies optimizationBodies;
  const bool optimizeImports =
      options.optimization != LlvmCodegenOptimization::None &&
      !options.debugInfo &&
      options.instrumentation == LlvmInstrumentationMode::None;
  ScalarBackend backend(std::move(signatures), frontend.sourceGraph.entryUnit(),
                        native, std::move(selection),
                        std::move(prepared.imports),
                        optimizeImports ? &optimizationBodies : nullptr);
  CompiledScalarLibraryResult result;
  result.sourceFiles = producerImplementations(frontend.sourceGraph);
  if (nativeModule) {
    id.library = templateLibraryIdentity(*target);
    backend.selectModule(nativeModuleIdentity(id, *projected, deps),
                         request.standardLibrary().root.string(), deps);
  }
  result.compilation = detail::generateArtifact(
      producerRequest, std::move(frontend), backend, nullptr);
  result.interfaceNeedsSource = backend.interfaceNeedsSource();
  if (result.compilation.succeeded()) {
    auto metadata =
        nativeModule
            ? nativeModuleInterface(*projected, backend.selectedModuleEntries(),
                                    backend.selectedModuleData(), deps)
            : interface(backend.selectedSignatures());
    if (!nativeModule)
      id.library = libraryIdentity(backend.selectedSignatures());
    std::vector<std::string> symbols = backend.selectedModuleData();
    for (const auto &entry : backend.selectedModuleEntries())
      symbols.push_back(entry.symbol);
    for (const auto &key : backend.selectedSignatures())
      symbols.push_back(compiledScalarSymbol(key));
    allowedImports.insert(allowedImports.end(), prepared.symbols.begin(),
                          prepared.symbols.end());
    verifyCompiledScalarObject(result.compilation.artifact->singleObject(),
                               request.target(), symbols, allowedImports);
    if (hashFile(runtime) != id.runtime)
      throw std::invalid_argument(
          "compiled library runtime changed during compilation");
    // Publication must still describe the input snapshot that produced code.
    auto current = imports.empty()
                       ? CompiledLibraryInputs{loadCompilationInputs(request)}
                       : prepareScalarConsumer(request, imports, runtime);
    auto sortedDependencies = [](auto dependencies) {
      std::sort(
          dependencies.begin(), dependencies.end(),
          [](const auto &a, const auto &b) { return a.library < b.library; });
      return dependencies;
    };
    if (!current.compilation.succeeded() ||
        producerSources(request, current.compilation, target) != id.sources ||
        sortedDependencies(current.dependencies) !=
            sortedDependencies(prepared.dependencies))
      throw std::invalid_argument(
          "compiled library inputs changed during compilation");
    result.bundle = encodeLibraryBundle(
        {id,
         std::move(prepared.dependencies),
         {{"unit.o", result.compilation.artifact->singleObject()}},
         metadata,
         nativeModule ? std::string{} : encodeCompiledMir(optimizationBodies)});
  }
  return result;
}
} // namespace

void detail::restoreInstalledDiagnosticSources(FrontendResult &result) {
  if (result.diagnostics.empty())
    return;
  std::set<std::string_view> reported;
  for (const auto &diagnostic : result.diagnostics) {
    reported.insert(diagnostic.primary.source);
    for (const auto &note : diagnostic.related)
      reported.insert(note.span.source);
  }
  for (const auto &unit : result.sourceGraph.sourceUnits()) {
    if (!unit.compiledTemplate ||
        unit.role != SourceUnitRole::StandardLibrary ||
        unit.compiledTemplate->installedSourceDigest.empty() ||
        !reported.contains(unit.path.string()))
      continue;
    // Recipe bodies are whitespace in the declaration facade. Consult only
    // this installed unit's matching source, after analysis has finished.
    std::error_code error;
    if (std::filesystem::canonical(unit.path, error) != unit.path || error)
      continue;
    try {
      auto text = readCompiledLibraryFileBounded(unit.path,
                                                 compiledTemplateSyntaxLimit);
      if (moduleSourceIdentity(text, unit) ==
          unit.compiledTemplate->installedSourceDigest)
        result.sources.set(unit.path.string(), std::move(text));
    } catch (const std::invalid_argument &) {
      // Source is optional for an installed artifact.
    }
  }
}

std::vector<CompiledScalarSignature>
decodeCompiledLibraryInterface(std::string_view bytes) {
  return readInterface(bytes);
}
std::string encodeCompiledLibraryInterface(
    const std::vector<CompiledScalarSignature> &signatures) {
  return interface(signatures);
}
CompiledScalarLibraryResult
buildCompiledScalarLibrary(const CompilationRequest &request,
                           const std::vector<std::string> &keys,
                           const std::filesystem::path &runtime) {
  return buildScalarLibrary(request, keys, runtime, nullptr);
}
CompiledScalarLibraryResult buildCompiledScalarLibraryTarget(
    const CompilationRequest &request, const CompiledLibraryTarget &target,
    const std::filesystem::path &runtime,
    std::span<const CompiledLibraryImport> imports) {
  return buildScalarLibrary(request, {}, runtime, &target, imports);
}
namespace {
struct ScalarBundleInput {
  LibraryBundle bundle;
  std::filesystem::path path;
  std::optional<CompiledLibraryImport> selected;
  std::string digest;
};
std::string quotedInterfacePath(const std::filesystem::path &path) {
  std::string result = "\"";
  for (unsigned char c : path.generic_string()) {
    switch (c) {
    case '\\':
      result += "\\\\";
      break;
    case '"':
      result += "\\\"";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (c < 32 || c == 127)
        throw std::invalid_argument("compiled interface path contains an "
                                    "unsupported control character");
      result += static_cast<char>(c);
    }
  }
  return result + "\"";
}
CompiledMirBodies checkedOptimizationBodies(
    const LibraryBundle &bundle,
    const std::vector<CompiledScalarSignature> &signatures) {
  auto bodies = decodeCompiledMir(bundle.optimizationBodies);
  if (bodies.empty())
    return bodies;
  std::size_t matched = 0;
  for (const auto &signature : signatures) {
    auto found = bodies.find(compiledScalarSymbol(signature));
    if (found == bodies.end())
      continue;
    const auto parameters = decodedKey(signature).parameters;
    if (signature.codegenAttributes.inlining == FunctionInlining::Never ||
        signature.codegenAttributes.cold ||
        !verifyCompiledMir(
            *found->second, parameters, signature.result,
            compiledMirInterfaceFields(signature.typeMetadata, parameters)))
      throw std::invalid_argument(
          "invalid compiled optimization MIR for exported signature");
    ++matched;
  }
  if (matched != bodies.size())
    throw std::invalid_argument(
        "compiled optimization MIR has an unknown callable");
  return bodies;
}
struct LibraryFacade {
  std::string path;
  std::string source;
  std::vector<CompiledScalarSignature> signatures;
  std::shared_ptr<const CompiledTemplateModule> recipe;
  CompiledDeclarationFacts declarations;
  std::vector<CompiledModuleEntry> moduleEntries;
  std::shared_ptr<const CompiledModuleScope> scope;
};
struct AdmittedLibraries {
  std::vector<PackageSourceRoot> packageSources;
  std::vector<LibraryFacade> facades;
  std::vector<LibraryBundleMember> objects;
  std::vector<LibraryBundleDependency> dependencies;
  std::vector<std::string> symbols;

  CompiledMirBodies optimizationBodies;

  void bind(CompiledLibraryInputs &inputs) && {
    auto &graph = inputs.compilation.sourceGraph;
    for (auto &facade : facades) {
      const auto unit = graph.sourceUnitForPath(facade.path);
      if (!unit)
        continue;
      if (facade.recipe) {
        for (auto &entry : facade.moduleEntries)
          inputs.moduleImports.push_back(
              {unit, std::move(entry), facade.scope});
        graph.attachCompiledTemplate(unit, std::move(facade.recipe));
        continue;
      }
      graph.markCompiledScalarInterface(unit, std::move(facade.declarations));
      for (auto &signature : facade.signatures) {
        auto found = optimizationBodies.find(compiledScalarSymbol(signature));
        inputs.imports.push_back(
            {std::move(signature), unit,
             found == optimizationBodies.end() ? nullptr : found->second});
      }
    }
    std::ranges::move(objects, std::back_inserter(inputs.objects));
    std::ranges::move(dependencies, std::back_inserter(inputs.dependencies));
    std::ranges::move(symbols, std::back_inserter(inputs.symbols));
  }
};

struct AdmissionEnvironment {
  LibraryBundleIdentity identity;
  // The configuration of the same library built with the other macro engine. A
  // build makes its own libraries with its own engine
  // (reusableCompiledScalarLibrarySnapshot). One it is given finished may come
  // from either: selecting an engine must not make it unusable.
  std::string otherEngine;
  bool admitOtherEngine(LibraryBundleIdentity &expected,
                        const LibraryBundle &bundle) const {
    if (otherEngine.empty() || bundle.identity.configuration != otherEngine)
      return false;
    expected.configuration = otherEngine;
    return true;
  }
  std::vector<std::string> runtimeSymbols;
};

AdmissionEnvironment admissionEnvironment(const CompilationRequest &request,
                                          const std::filesystem::path &runtime,
                                          LibraryProfile profile) {
  std::string otherEngine;
  auto identity = environment(request, runtime, profile, &otherEngine);
  auto symbols = runtimeImports(runtime, request.target(), identity.runtime);
  if (profile == LibraryProfile::Project)
    if (const auto package = toolchainPackage(request, runtime))
      symbols.insert(symbols.end(), package->entries->symbols.begin(),
                     package->entries->symbols.end());
  return {std::move(identity), std::move(otherEngine), std::move(symbols)};
}

AdmittedLibraries admitScalarLibraries(const CompilationRequest &request,
                                       std::vector<ScalarBundleInput> &bundles,
                                       const AdmissionEnvironment &system) {
  if (bundles.empty() || bundles.size() > 64)
    throw std::invalid_argument("compiled consumer requires 1 to 64 libraries");
  struct Admission {
    std::vector<CompiledScalarSignature> signatures;
    std::vector<std::string> symbols;
    std::string library;
    PersistentDeclarationOwner owner;
    std::shared_ptr<const CompiledTemplateModule> recipe;
    std::vector<CompiledModuleEntry> moduleEntries;
    std::shared_ptr<const CompiledModuleScope> scope;
  };
  std::vector<Admission> admitted;
  std::map<std::string, std::size_t> libraries;
  std::size_t declarationCount = 0;
  CompiledMirBodies optimizationBodies;
  for (auto &input : bundles) {
    const bool nativeModule =
        input.bundle.interfaceMetadata.starts_with(nativeModuleMagic);
    if (input.bundle.templateOnly || nativeModule) {
      if (!input.selected || !input.bundle.dependencies.empty())
        throw std::invalid_argument(
            "project template requires a selected package and target with a "
            "closed interface");
      const auto &selection = *input.selected;
      auto identity =
          templateLibraryIdentity({selection.package, selection.target, {}});
      auto expected = system.identity;
      expected.library = identity;
      expected.sources = input.bundle.identity.sources;
      system.admitOtherEngine(expected, input.bundle);
      requireLibraryBundleCompatibility(input.bundle, expected, {});
      NativeModule module{input.bundle.interfaceMetadata};
      if (nativeModule)
        module = readNativeModule(input.bundle);
      auto recipe = std::make_shared<CompiledTemplateModule>(
          decodeProjectTemplate(module.recipe));
      auto name = projectTemplateModuleName(recipe->declarations);
      if (!selection.moduleName.empty() && name != selection.moduleName)
        throw std::invalid_argument(
            "compiled project template module name does not match selection");
      if (!libraries.emplace(identity, admitted.size()).second)
        throw std::invalid_argument(
            "duplicate compiled library package/target");
      admitted.push_back(
          {{},
           {},
           std::move(identity),
           {selection.package, selection.target, std::move(name), ""},
           std::move(recipe),
           std::move(module.entries),
           module.scope});
      admitted.back().symbols = std::move(module.symbols);
      continue;
    }
    auto signatures = readInterface(input.bundle.interfaceMetadata);
    declarationCount += signatures.size();
    if (declarationCount > 256)
      throw std::invalid_argument(
          "combined compiled interface exceeds 256 declarations");
    auto bodies = checkedOptimizationBodies(input.bundle, signatures);
    optimizationBodies.merge(bodies);
    auto identity = libraryIdentity(signatures);
    if (!libraries.emplace(identity, admitted.size()).second)
      throw std::invalid_argument("duplicate compiled library package/target");
    if (input.selected) {
      const auto owner = decodedKey(signatures.front()).owner;
      if (owner.package != input.selected->package ||
          owner.target != input.selected->target)
        throw std::invalid_argument("compiled library package/target does not "
                                    "match the selected artifact");
    }
    std::vector<std::string> symbols;
    for (const auto &signature : signatures)
      symbols.push_back(compiledScalarSymbol(signature));
    const auto owner = decodedKey(signatures.front()).owner;
    admitted.push_back({std::move(signatures), std::move(symbols),
                        std::move(identity), owner});
  }
  std::vector<unsigned> state(bundles.size());
  std::vector<std::set<std::size_t>> dependencyClosure(bundles.size());
  std::function<void(std::size_t)> visit = [&](std::size_t index) {
    if (state[index] == 1)
      throw std::invalid_argument("compiled artifact dependency cycle");
    if (state[index] == 2)
      return;
    state[index] = 1;
    for (const auto &dependency : bundles[index].bundle.dependencies) {
      const auto found = libraries.find(dependency.library);
      if (found == libraries.end())
        throw std::invalid_argument("missing compiled dependency artifact");
      if (bundles[found->second].digest != dependency.bundle)
        throw std::invalid_argument(
            "conflicting compiled dependency artifact digest");
      visit(found->second);
      dependencyClosure[index].insert(found->second);
      dependencyClosure[index].insert(dependencyClosure[found->second].begin(),
                                      dependencyClosure[found->second].end());
    }
    state[index] = 2;
  };
  for (std::size_t i = 0; i < bundles.size(); ++i)
    visit(i);
  auto sources = request.packageSources();
  const SourceOwnerRegistry owners(sources);
  const auto registered = [&](const std::filesystem::path &path,
                              const std::string &name) {
    const auto *owner = owners.ownerForPath(path);
    return owner && std::any_of(owner->modules.begin(), owner->modules.end(),
                                [&](const auto &module) {
                                  return module.first == name &&
                                         module.second == path;
                                });
  };
  std::vector<std::filesystem::path> interfacePaths;
  std::set<std::string> distinctPaths;
  for (std::size_t i = 0; i < bundles.size(); ++i) {
    const auto &input = bundles[i];
    auto path = input.selected && !input.selected->interfaceRequired &&
                        input.selected->moduleName.empty()
                    ? std::filesystem::absolute(request.entry()).parent_path() /
                          (".gti-compiled-" + admitted[i].library + ".gti")
                    : input.path;
    if (!path.is_absolute() || path.extension() != ".gti" ||
        (std::filesystem::exists(path) &&
         !(input.selected && !input.selected->moduleName.empty() &&
           registered(path, input.selected->moduleName) &&
           owners.ownerForPath(path)->name == input.selected->package)) ||
        path.lexically_normal() != path)
      throw std::invalid_argument("compiled interface requires an absent "
                                  "normalized absolute .gti path");
    path = std::filesystem::weakly_canonical(path);
    if (!distinctPaths.insert(path.string()).second)
      throw std::invalid_argument("duplicate compiled library interface path");
    if (admitted[i].recipe) {
      auto relative = path.lexically_relative(
          std::filesystem::weakly_canonical(request.standardLibrary().root));
      if (!relative.empty() && *relative.begin() != "..")
        throw std::invalid_argument(
            "project template overlaps installed resources");
    }
    interfacePaths.push_back(std::move(path));
  }
  struct Facade {
    std::filesystem::path path;
    std::string name;
    std::vector<CompiledScalarSignature> signatures;
  };
  std::vector<std::map<std::string, Facade>> groups(bundles.size());
  std::vector<std::string> rootNames;
  for (std::size_t i = 0; i < bundles.size(); ++i) {
    const auto &selection = bundles[i].selected;
    const bool named = selection && !selection->moduleName.empty();
    const auto &path = interfacePaths[i];
    auto &modules = groups[i];
    for (auto &signature : admitted[i].signatures)
      modules[decodedKey(signature).owner.module].signatures.push_back(
          std::move(signature));
    const auto rootName = named ? selection->moduleName
                                : "compiled_scalar_" + admitted[i].library;
    rootNames.push_back(rootName);
    for (auto &[name, group] : modules) {
      if ((named && name == rootName) || (!named && modules.size() == 1)) {
        group.path = path;
        group.name = rootName;
      } else {
        const auto key = hash(admitted[i].library + "/" + name);
        group.path = path.parent_path() / (".gti-interface-" + key + ".gti");
        group.name = "compiled_scalar_" + key;
        bool sourceModule = false;
        if (named) {
          auto *owner = owners.ownerForPath(path);
          if (owner) {
            for (const auto &module : owner->modules)
              if (module.first == name) {
                group.path = module.second;
                group.name = name;
                sourceModule = true;
                break;
              }
          }
        }
        if ((!sourceModule && std::filesystem::exists(group.path)) ||
            !distinctPaths.insert(group.path.string()).second)
          throw std::invalid_argument(
              "conflicting compiled module interface path");
      }
    }
  }
  const auto importPath = [&](const std::filesystem::path &from,
                              const std::filesystem::path &to) {
    const auto *sourceOwner = owners.ownerForPath(from);
    const auto *targetOwner = owners.ownerForPath(to);
    if (sourceOwner == targetOwner)
      return quotedInterfacePath(to.lexically_relative(from.parent_path()));
    if (sourceOwner && targetOwner) {
      for (const auto &edge : sourceOwner->dependencies)
        if (edge.targetIdentity == targetOwner->identity)
          for (const auto &module : targetOwner->modules)
            if (module.second == to)
              return edge.alias + "." + module.first;
    }
    throw std::invalid_argument(
        "compiled type import has no declared package/module path");
  };
  std::vector<LibraryFacade> facades;
  std::vector<LibraryBundleMember> objects;
  std::vector<LibraryBundleDependency> direct;
  std::vector<std::string> directSymbols;
  for (std::size_t index = 0; index < bundles.size(); ++index) {
    auto &input = bundles[index];
    auto &bundle = input.bundle;
    auto &metadata = admitted[index];
    std::vector<LibraryBundleDependency> expectedDependencies;
    auto allowedSymbols = system.runtimeSymbols;
    for (const auto &dependency : bundle.dependencies) {
      const auto selected = libraries.at(dependency.library);
      expectedDependencies.push_back(
          {admitted[selected].library, bundles[selected].digest});
      allowedSymbols.insert(allowedSymbols.end(),
                            admitted[selected].symbols.begin(),
                            admitted[selected].symbols.end());
    }
    auto expected = system.identity;
    expected.library = metadata.library;
    expected.sources = bundle.identity.sources;
    system.admitOtherEngine(expected, bundle);
    requireLibraryBundleCompatibility(bundle, expected, expectedDependencies);
    if (metadata.recipe) {
      const auto &root = interfacePaths[index];
      facades.push_back({.path = root.string(),
                         .source = metadata.recipe->declarations +
                                   "\n// compiled project template " +
                                   input.digest + "\n",
                         .recipe = metadata.recipe,
                         .moduleEntries = metadata.moduleEntries,
                         .scope = metadata.scope});
      if (!metadata.moduleEntries.empty()) {
        verifyCompiledScalarObject(bundle.objects.front().bytes,
                                   request.target(), metadata.symbols,
                                   allowedSymbols);
        objects.push_back(std::move(bundle.objects.front()));
        if (input.selected->directDependency)
          directSymbols.insert(directSymbols.end(), metadata.symbols.begin(),
                               metadata.symbols.end());
      }
      if (input.selected->directDependency)
        direct.push_back({metadata.library, input.digest});
      for (auto &source : sources)
        if (registered(root, metadata.owner.module) &&
            owners.ownerForPath(root)->identity == source.identity)
          std::erase_if(source.moduleImplementations, [&](const auto &member) {
            return member.first == metadata.owner.module;
          });
      continue;
    }
    if (bundle.objects.size() != 1 || bundle.objects.front().name != "unit.o")
      throw std::invalid_argument(
          "unsupported compiled scalar object inventory");
    verifyCompiledScalarObject(bundle.objects.front().bytes, request.target(),
                               metadata.symbols, allowedSymbols);
    objects.push_back(std::move(bundle.objects.front()));
    if (!input.selected || input.selected->directDependency) {
      direct.push_back({metadata.library, input.digest});
      directSymbols.insert(directSymbols.end(), metadata.symbols.begin(),
                           metadata.symbols.end());
    }
    auto &modules = groups[index];
    const auto &root = interfacePaths[index];
    std::string forwards;
    for (const auto &[name, group] : modules)
      if (group.path != root)
        forwards += "export import " + importPath(root, group.path) + ";\n";
    bool hasRoot = false;
    for (auto &[name, group] : modules) {
      std::string source = "export module " + group.name + ";\n";
      if (group.path == root) {
        hasRoot = true;
        source += forwards;
      }
      std::set<std::filesystem::path> typePaths;
      for (const auto &signature : group.signatures)
        for (const auto &owner :
             compiledInterfaceDependencies(signature.typeMetadata)) {
          std::optional<std::filesystem::path> defining;
          const auto find = [&](std::size_t candidate) {
            if (admitted[candidate].owner.package != owner.package ||
                admitted[candidate].owner.target != owner.target)
              return;
            const auto found = groups[candidate].find(owner.module);
            if (found != groups[candidate].end())
              defining = found->second.path;
          };
          find(index);
          for (const auto candidate : dependencyClosure[index])
            find(candidate);
          if (!defining)
            throw std::invalid_argument("nominal interface owner is absent "
                                        "from the compiled dependency closure");
          typePaths.insert(*defining);
        }
      for (const auto &dependency : typePaths)
        source += "import " + importPath(group.path, dependency) + ";\n";
      CompiledDeclarationFacts declarations;
      appendCompiledInterfaceSource(source, group.signatures, declarations);
      facades.push_back({.path = group.path.string(),
                         .source = std::move(source),
                         .signatures = std::move(group.signatures),
                         .declarations = std::move(declarations)});
      for (auto &owner : sources)
        if (registered(group.path, name) &&
            owners.ownerForPath(group.path)->identity == owner.identity)
          std::erase_if(owner.moduleImplementations, [&](const auto &member) {
            return member.first == name;
          });
    }
    if (!hasRoot)
      facades.push_back({root.string(),
                         "export module " + rootNames[index] + ";\n" + forwards,
                         {}});
  }
  return {std::move(sources),       std::move(facades),
          std::move(objects),       std::move(direct),
          std::move(directSymbols), std::move(optimizationBodies)};
}
CompiledLibraryInputs prepareScalarConsumer(
    const CompilationRequest &request, std::vector<ScalarBundleInput> bundles,
    const std::filesystem::path &runtime, ProgressObserver *progress,
    StandardLibraryInput standardLibrary) {
  auto system = admissionEnvironment(request, runtime, LibraryProfile::Project);
  std::string receipt;
  std::map<std::string, std::string> selectedDigests;
  for (const auto &input : bundles) {
    field(receipt, input.path.generic_string());
    field(receipt, input.digest);
    if (!selectedDigests.emplace(input.bundle.identity.library, input.digest)
             .second)
      throw std::invalid_argument("duplicate selected library identity");
  }
  std::unordered_map<std::string, std::string> overlays;
  std::map<std::string, std::string> packageScopes;
  struct BodyCoverage {
    std::filesystem::path root;
    std::string digest;
    std::set<std::string> units;
    std::vector<std::filesystem::path> sources;
    std::filesystem::path packageRoot;
    std::map<std::string, CheckedPackageFunctions> functions;
    std::map<std::string, CheckedPackageTypes> types;
    std::string verifiedBodies;
    std::string hirExpressions;
    std::map<std::string, std::string> stagedPrograms;
    std::string library;
    std::shared_ptr<const CheckedPackageEntries> entries;
  };
  std::vector<BodyCoverage> coverage;
  struct LocalObject {
    std::filesystem::path root;
    std::string library;
    std::set<std::string> symbols;
    PackageStorageEffects storage;
    PackageRetentions retentions;
    PackageRelations relations;
    std::optional<RegionLinkInventory> regionLinkInventory;
    PackageRelations regionLinkRows;
    std::string recordedClosure;
    std::size_t selection;
  };
  std::vector<LocalObject> localObjects;
  std::vector<LibraryBundleMember> packageObjects;
  std::vector<RegionSelectedNativeUnit> packageRegionUnits;
  std::vector<LibraryBundleDependency> packageDependencies;
  auto code = std::make_shared<LlvmPackageCode>();
  auto packageOwners = request.packageSources();
  auto detachedInputs = std::make_shared<ArchivedPackageInputs>();
  compiled_module::DetachedPackageGraph detachedDependencies;
  std::erase_if(bundles, [&](auto &input) {
    auto &bundle = input.bundle;
    if (!bundle.packageCode)
      return false;
    if (!input.selected)
      throw std::invalid_argument(
          "compiled package requires a manifest selection");
    const auto &selected = *input.selected;
    const bool detached = !selected.packageCode && !selected.automatic &&
                          !selected.interfacePath.empty() &&
                          selected.moduleName.empty();
    auto expected = system.identity;
    // The other engine's package supplies its sources alone. This build expands
    // them itself, so that a macro its engine refuses is reported.
    const bool foreign = detached && system.admitOtherEngine(expected, bundle);
    const bool mayLink =
        !foreign &&
        (compiledPackageMatches(selected.packageProof, input.digest) ||
         findLocalCompiledPackage(input.digest));
    if (!detached && ((!selected.packageCode && !selected.automatic) ||
                      selected.sourceFiles.empty() || !mayLink))
      throw std::invalid_argument(
          "package code requires a locally verified package target");
    auto package = readPackage(bundle);
    // Capture before HIR coverage/local-object paths move the private rows.
    // This receipt follows actual code selection, even without a native
    // binding.
    RegionSelectedNativeUnit regionUnit;
    if (mayLink && request.borrowCheck().records() == RegionRecordMode::Store &&
        package.regionLinkInventory)
      regionUnit = {bundle.identity.library,
                    input.digest,
                    package.nativeClosure,
                    bundle.objects.front().name,
                    hash(bundle.objects.front().bytes),
                    input.path,
                    bundle.dependencies,
                    {package.regionLinkInventory, package.regionLinkRows}};
    std::filesystem::path root;
    if (detached) {
      root = registerDetachedPackage(package, selected, input.digest,
                                     packageOwners, overlays, *detachedInputs,
                                     detachedDependencies);
    } else {
      const SourceOwnerRegistry registry(packageOwners);
      const auto *owner = registry.ownerForPath(selected.interfacePath);
      if (!owner || owner->name != selected.package ||
          package.module != selected.moduleName)
        throw std::invalid_argument("compiled package module owner mismatch");
      root = owner->packageRoot;
    }
    const SourceOwnerRegistry registry(packageOwners);
    const auto *owner = registry.ownerForPath(root);
    expected.library =
        templateLibraryIdentity({selected.package, selected.target, {}});
    expected.sources = bundle.identity.sources;
    std::vector<LibraryBundleDependency> dependencies;
    for (const auto &dep : bundle.dependencies) {
      const auto found = selectedDigests.find(dep.library);
      if (found == selectedDigests.end())
        throw std::invalid_argument("compiled package dependency is absent");
      dependencies.push_back({dep.library, found->second});
    }
    requireLibraryBundleCompatibility(bundle, expected, dependencies);
    std::set<std::filesystem::path> files(selected.sourceFiles.begin(),
                                          selected.sourceFiles.end());
    if (!detached && !files.contains(selected.interfacePath))
      throw std::invalid_argument("compiled package omitted its module root");
    for (auto &[name, source] : package.sources) {
      auto path = root / name;
      if (!owner || registry.ownerForPath(path) != owner ||
          (!detached && !files.erase(path)) ||
          !overlays.emplace(path.string(), std::move(source)).second)
        throw std::invalid_argument(
            "compiled package contains an unregistered source");
      packageScopes.emplace(path.string(), expected.library);
    }
    if (!files.empty())
      throw std::invalid_argument("compiled package source inventory mismatch");
    if (!detached && !package.checkedClosure.empty())
      coverage.push_back(
          {selected.interfacePath, std::move(package.checkedClosure),
           std::move(package.checkedUnits), selected.sourceFiles, root,
           std::move(package.checkedFunctions), std::move(package.checkedTypes),
           std::move(package.verifiedBodies), std::move(package.hirExpressions),
           std::move(package.stagedPrograms), expected.library,
           !mayLink || package.nativeClosure.empty() || package.symbols.empty()
               ? nullptr
               : std::make_shared<CheckedPackageEntries>(CheckedPackageEntries{
                     expected.library + package.nativeClosure, package.symbols,
                     std::move(package.storage), package.retentions,
                     package.relations, std::move(package.regionLinkInventory),
                     std::move(package.regionLinkRows)})});
    auto packageImports = system.runtimeSymbols;
    packageImports.insert(packageImports.end(), package.foreignImports.begin(),
                          package.foreignImports.end());
    verifyCompiledScalarObject(bundle.objects.front().bytes, request.target(),
                               {package.symbols.begin(), package.symbols.end()},
                               packageImports);
    // A foreign archive supplies ordinary source. Only a native object with
    // an exact producer receipt is eligible to replace checked consumer code.
    if (mayLink) {
      code->symbols.insert(package.symbols.begin(), package.symbols.end());
      if (detached && !package.nativeClosure.empty() &&
          !package.symbols.empty() && package.modules.contains(package.module))
        localObjects.push_back(
            {root / package.modules.at(package.module), expected.library,
             std::move(package.symbols), std::move(package.storage),
             std::move(package.retentions), std::move(package.relations),
             std::move(package.regionLinkInventory),
             std::move(package.regionLinkRows), package.nativeClosure,
             packageRegionUnits.size()});
      packageObjects.push_back(std::move(bundle.objects.front()));
      // A detached owner is not bound until relocation resolves to the
      // original closure. Every early exit below leaves the receipt incomplete.
      if (!detached)
        regionUnit.bindClosure(package.nativeClosure);
      packageRegionUnits.push_back(std::move(regionUnit));
    }
    if (selected.directDependency)
      packageDependencies.push_back({expected.library, input.digest});
    return true;
  });
  compiled_module::resolveDetachedDependencies(packageOwners,
                                               detachedDependencies);
  const auto registeredRequest =
      request.withPackageSources(std::move(packageOwners));
  SourceOwnerRegistry owners(registeredRequest.packageSources());
  auto admitted =
      bundles.empty()
          ? AdmittedLibraries{registeredRequest.packageSources()}
          : admitScalarLibraries(registeredRequest, bundles, system);
  std::vector<std::string> archivedInputs;
  SourceLoader sourceLoader;
  sourceLoader.useArchivedPackageInputs(detachedInputs);
  for (auto &facade : admitted.facades) {
    if (facade.recipe) {
      archivedInputs.push_back(facade.path);
      sourceLoader.useArchivedEmbeddedInputs(facade.path);
    }
    if (!overlays.emplace(facade.path, std::move(facade.source)).second)
      throw std::invalid_argument("duplicate compiled module interface path");
  }
  auto effective =
      request.withPackageSources(std::move(admitted.packageSources));
  // A library producer owns its implementation dependencies. A final consumer
  // can link the installed standard library alongside its project libraries.
  auto loaded = standardLibrary == StandardLibraryInput::Installed
                    ? loadExecutableInputs(effective, runtime, progress,
                                           std::move(overlays),
                                           ToolchainPackageUse::Dependencies,
                                           archivedInputs, detachedInputs)
                    : CompiledLibraryInputs{loadCompilationInputs(
                          effective, sourceLoader, progress, overlays)};
  CompiledLibraryInputs inputs{std::move(loaded.compilation)};
  if (!packageScopes.empty()) {
    if (const auto &toolchain = inputs.compilation.packageCode) {
      code->symbols.insert(toolchain->symbols.begin(),
                           toolchain->symbols.end());
      code->toolchainSymbols = toolchain->toolchainSymbols;
    }
    code->allowBindings = true;
    code->runtimeSymbols.insert(system.runtimeSymbols.begin(),
                                system.runtimeSymbols.end());
    for (const auto &[path, scope] : packageScopes)
      if (auto unit = inputs.compilation.sourceGraph.sourceUnitForPath(path)) {
        code->sourceScopes.emplace(unit, scope);
        const auto *owner = owners.ownerForPath(path);
        if (owner)
          code->partitionSources.emplace(
              unit, scope + "/" +
                        std::filesystem::path(path)
                            .lexically_relative(owner->packageRoot)
                            .generic_string());
      }
    if (inputs.compilation.succeeded() && !request.applicationBodies() &&
        request.rawPointerAudit() == RawPointerAuditMode::Off &&
        !request.program().testSuite) {
      auto &graph = inputs.compilation.sourceGraph;
      auto attach = [&](const auto &closure, const auto &library,
                        const auto &entries) {
        for (auto id : closure) {
          auto owner = code->sourceScopes.find(id);
          if (graph.isCompilerTrusted(id) ||
              (owner != code->sourceScopes.end() && owner->second == library))
            graph.attachPackageEntries(id, entries);
        }
      };
      compiled_module::PackageBodyRows unitRows;
      for (auto &record : coverage) {
        const auto root = graph.sourceUnitForPath(record.root.string());
        std::vector<SourceUnitId> roots;
        if (root)
          roots.push_back(root);
        else if (!record.units.empty())
          for (const auto &path : record.sources)
            if (auto id = graph.sourceUnitForPath(path.string()))
              roots.push_back(id);
        auto current = packageBodyContext(request, inputs.compilation,
                                          std::move(roots), false, &unitRows);
        if (current.digest.empty() ||
            current.closure.contains(graph.entryUnit()))
          continue;
        if ((root && current.digest != record.digest) ||
            (!record.units.empty() &&
             !std::ranges::includes(record.units, current.units)))
          continue;
        // Importing the root does not imply it re-exports every sibling.
        // As for direct submodule imports, require a matching row for every
        // reachable unit and outgoing edge, including dependencies outside
        // the package. A mismatch leaves these siblings on the source path.
        if (root && !record.units.empty()) {
          std::vector<SourceUnitId> additional;
          for (const auto &path : record.sources)
            if (auto id = graph.sourceUnitForPath(path.string());
                id && !current.closure.contains(id))
              additional.push_back(id);
          if (!additional.empty()) {
            auto extra = packageBodyContext(request, inputs.compilation,
                                            std::move(additional));
            if (!extra.digest.empty() &&
                !extra.closure.contains(graph.entryUnit()) &&
                std::ranges::includes(record.units, extra.units))
              current.closure.merge(extra.closure);
          }
        }
        detail::IdentityBuilder records;
        records.add("closure", record.digest);
        records.add("receipts", record.verifiedBodies);
        records.add("hir", record.hirExpressions);
        for (const auto &[name, row] : record.stagedPrograms) {
          records.add("program", name);
          records.add("bytes", row);
        }
        // Keep the whole archive evidence, including the receipts, bound
        // to its own source units. A different package using the same
        // prelude cannot provide these units' checked declarations.
        const auto evidence = records.finish();
        bool scoped = false;
        if (!record.verifiedBodies.empty())
          inputs.compilation.packageFunctionReceipts.push_back(
              std::move(record.verifiedBodies));
        if (!record.hirExpressions.empty())
          inputs.compilation.packageHirExpressions.push_back(
              std::move(record.hirExpressions));
        // Keep each authenticated table scoped to its own proven sources.
        // Do not pool expansion rows across packages or with project MIR.
        if (auto row = record.stagedPrograms.extract(expansionRow());
            !row.empty()) {
          auto expansions = std::make_shared<StagedDependencyCache>();
          expansions->prepare(record.digest, {}, row.mapped());
          for (const auto &path : record.sources)
            if (auto unit = graph.sourceUnitForPath(path.string());
                unit && current.closure.contains(unit))
              inputs.compilation.packageExpansions.emplace(unit, expansions);
        }
        // Neither the other engine's nor an earlier format's is a program.
        std::erase_if(record.stagedPrograms, [](const auto &row) {
          return row.first.starts_with(expansionRows);
        });
        inputs.compilation.packageStagedPrograms.merge(record.stagedPrograms);
        for (const auto &path : record.sources)
          if (auto id = graph.sourceUnitForPath(path.string());
              id && current.closure.contains(id)) {
            const auto relative =
                path.lexically_relative(record.packageRoot).generic_string();
            auto rows = record.functions.find(relative);
            auto typeRows = record.types.find(relative);
            std::shared_ptr<const CheckedPackageTypes> types;
            if (typeRows != record.types.end())
              types = std::make_shared<CheckedPackageTypes>(
                  std::move(typeRows->second));
            std::shared_ptr<const CheckedPackageFunctions> checked;
            if (rows != record.functions.end()) {
              code->checkedFunctions += rows->second.size();
              checked = std::make_shared<CheckedPackageFunctions>(
                  std::move(rows->second));
            }
            if (!std::as_const(graph).findUnit(id)->verifiedPackageBodies)
              ++code->verifiedUnits;
            graph.markVerifiedPackageBodies(id, std::move(checked),
                                            std::move(types), evidence);
            scoped = true;
          }
        if (!scoped) {
          // Unknown ownership is not evidence of independence.
          detail::IdentityBuilder all;
          all.add("earlier", inputs.compilation.packageRecords);
          all.add("unscoped", evidence);
          inputs.compilation.packageRecords = all.finish();
        }
        // The producer retained and checked every application body in its
        // dependency closure, including ordinary source dependencies without
        // an archive of their own. Only their unreachable-body scheduling
        // transfers. Their contracts and symbols belong to their own owner.
        for (const auto id : current.closure) {
          const auto *unit = std::as_const(graph).findUnit(id);
          if (unit->role != SourceUnitRole::Application ||
              !unit->packageIdentity || unit->verifiedPackageBodies)
            continue;
          graph.markVerifiedPackageBodies(id, nullptr, nullptr);
          ++code->verifiedUnits;
        }
        // A direct submodule import need not include the umbrella root.
        // The inclusion test above covers every currently reachable unit
        // and every outgoing edge. Only offer entries in that exact subset.
        if (code->allowBindings && record.entries)
          attach(current.closure, record.library, record.entries);
      }
      // Native receipts are independent of the unreachable-body schedule.
      // Even a locally produced detached object must match the complete
      // active input graph under its relocated owner before a symbol can hit.
      if (code->allowBindings)
        for (auto &object : localObjects) {
          const auto root = graph.sourceUnitForPath(object.root.string());
          if (!root)
            continue;
          auto native =
              packageBodyContext(request, inputs.compilation, {root}, true);
          if (native.digest.empty() ||
              native.closure.contains(graph.entryUnit()))
            continue;
          // Relocation may change the source closure. Never rebind a
          // conversion site to a different unit by relabelling its key.
          packageRegionUnits.at(object.selection).bindClosure(native.digest);
          if (native.digest != object.recordedClosure) {
            object.regionLinkInventory.reset();
            object.regionLinkRows.clear();
          }
          auto entries =
              std::make_shared<CheckedPackageEntries>(CheckedPackageEntries{
                  object.library + native.digest, std::move(object.symbols),
                  std::move(object.storage), std::move(object.retentions),
                  std::move(object.relations),
                  std::move(object.regionLinkInventory),
                  std::move(object.regionLinkRows)});
          attach(native.closure, object.library, entries);
        }
    }
    if (!code->partitionSources.empty()) {
      const auto &graph = inputs.compilation.sourceGraph;
      for (const auto &unit : graph.sourceUnits())
        if (graph.isCompilerTrusted(unit.id) || unit.verifiedPackageBodies)
          code->dependencySources.insert(unit.id);
    }
    for (const auto &[id, scope] : code->sourceScopes)
      inputs.compilation.sourceGraph.markPrebuilt(id);
    inputs.compilation.packageCode = std::move(code);
    inputs.objects = std::move(packageObjects);
    inputs.nativeRegionUnits = std::move(packageRegionUnits);
    inputs.dependencies = std::move(packageDependencies);
  }
  inputs.compilation.projectLibraryBundleDigest = hash(receipt);
  inputs.packagesOnly = bundles.empty();
  std::move(admitted).bind(inputs);
  std::ranges::move(loaded.imports, std::back_inserter(inputs.imports));
  std::ranges::move(loaded.moduleImports,
                    std::back_inserter(inputs.moduleImports));
  validateModuleDependencies(inputs, request.standardLibrary().root);
  std::ranges::move(loaded.objects, std::back_inserter(inputs.objects));
  std::ranges::move(loaded.nativeRegionUnits,
                    std::back_inserter(inputs.nativeRegionUnits));
  inputs.unusedToolchainPackage = std::move(loaded.unusedToolchainPackage);
  // A private module may also be imported directly by the consumer. One
  // live definition must own its storage in both the cold and warm build.
  const auto &consumerGraph = inputs.compilation.sourceGraph;
  for (const auto &bundle : bundles) {
    if (!bundle.selected)
      continue;
    const auto &selection = *bundle.selected;
    for (const auto &source : selection.sourceFiles) {
      const auto *unit = consumerGraph.findUnit(
          consumerGraph.sourceUnitForPath(source.string()));
      if (unit && !unit->compiledScalarInterface && !unit->compiledTemplate) {
        const auto &owners = consumerGraph.sourceOwners();
        const auto *owner =
            owners ? owners->ownerForPath(selection.interfacePath) : nullptr;
        throw CompiledLibrarySourceConflict(
            source, owner && selection.automatic
                        ? owner->packageRoot / "gti.toml"
                        : std::filesystem::path{});
      }
    }
  }
  return inputs;
}
CompiledLibraryInputs
prepareScalarConsumer(const CompilationRequest &request,
                      std::span<const CompiledLibraryImport> imports,
                      const std::filesystem::path &runtime,
                      ProgressObserver *progress,
                      StandardLibraryInput standardLibrary) {
  if (imports.empty() || imports.size() > 64)
    throw std::invalid_argument("compiled consumer requires 1 to 64 libraries");
  std::size_t total = 0;
  std::vector<ScalarBundleInput> bundles;
  for (const auto &selected : imports) {
    auto snapshot = selected.snapshot;
    if (!snapshot) {
      std::error_code error;
      const auto size = std::filesystem::file_size(selected.artifact, error);
      if (error)
        throw std::invalid_argument("compiled dependency artifact is missing; "
                                    "build its library target first");
      if (size > libraryBundleByteLimit - total)
        throw std::invalid_argument(
            "combined compiled libraries exceed the bundle size limit");
      snapshot =
          std::make_shared<const std::string>(readCompiledLibraryFileBounded(
              selected.artifact, libraryBundleByteLimit - total));
    }
    const auto &bytes = *snapshot;
    // Recheck against the actual read: another process may replace the file
    // between the first stat and the bounded reader's own stat.
    if (bytes.size() > libraryBundleByteLimit - total)
      throw std::invalid_argument(
          "combined compiled libraries exceed the bundle size limit");
    total += bytes.size();
    bundles.push_back({decodeLibraryBundle(bytes), selected.interfacePath,
                       selected, hash(bytes)});
  }
  return prepareScalarConsumer(request, std::move(bundles), runtime, progress,
                               standardLibrary);
}

// This sink checks the same bound lowered contract as executable backends. Its
// empty handoff remains internal; the public query returns only CheckResult.
class ScalarCheckBackend final : public Backend {
public:
  std::string_view name() const override { return "compiled-scalar-check"; }
  BackendArtifact generate(LoweredProgram program) override {
    std::vector<LoweredProgramIssue> issues;
    if (!verifiedLoweredProgram(std::move(program), issues))
      throw std::logic_error(
          "compiled library check requires a verified lowered program");
    return {};
  }
};

CompiledLibraryInputs loadExecutableInputs(
    const CompilationRequest &request, const std::filesystem::path &runtime,
    ProgressObserver *progress,
    std::unordered_map<std::string, std::string> overlays,
    ToolchainPackageUse toolchain, std::span<const std::string> archivedInputs,
    std::shared_ptr<const ArchivedPackageInputs> detachedInputs) {
  const auto archives = [&](SourceLoader &loader) {
    loader.useArchivedPackageInputs(detachedInputs);
    for (const auto &path : archivedInputs)
      loader.useArchivedEmbeddedInputs(path);
  };
  std::string unused;
  std::optional<CompiledLibraryInputs> fromSource;
  const auto source = [&] {
    if (!fromSource) {
      SourceLoader loader;
      archives(loader);
      fromSource.emplace(
          loadCompilationInputs(request, loader, progress, overlays));
    }
    auto inputs = std::move(*fromSource);
    inputs.unusedToolchainPackage = unused;
    return inputs;
  };
  if (toolchain != ToolchainPackageUse::None)
    if (const auto package = toolchainPackage(request, runtime, &unused)) {
      auto inputs = source();
      const bool bound =
          attachToolchainPackage(request, *package, inputs.compilation);
      if (bound || toolchain == ToolchainPackageUse::Dependencies) {
        auto code = std::make_shared<LlvmPackageCode>();
        code->allowBindings = bound;
        code->symbols = package->entries->symbols;
        code->toolchainSymbols = package->entries->symbols;
        inputs.compilation.packageCode = std::move(code);
        inputs.compilation.standardLibraryBundleDigest = package->digest;
        inputs.objects.push_back(package->object);
        if (request.borrowCheck().records() == RegionRecordMode::Store &&
            package->entries->regionLinkInventory) {
          RegionSelectedNativeUnit unit{package->library,
                                        package->digest,
                                        package->nativeClosure,
                                        package->object.name,
                                        hash(package->object.bytes),
                                        {},
                                        package->dependencies,
                                        {package->entries->regionLinkInventory,
                                         package->entries->regionLinkRows}};
          unit.bindClosure(package->nativeClosure);
          inputs.nativeRegionUnits.push_back(std::move(unit));
        }
      }
      if (!bound && inputs.compilation.succeeded())
        inputs.unusedToolchainPackage = unused =
            "it was not built from this standard library";
      if (bound || (toolchain == ToolchainPackageUse::Dependencies &&
                    inputs.compilation.succeeded()))
        return inputs;
      // The installed bundles do not depend on the sources beside them.
      fromSource = std::move(inputs);
    }
  const auto &target = request.target();
  if (request.backend() != BackendKind::Llvm || request.debugInfo() ||
      request.llvmInstrumentation() != LlvmInstrumentationMode::None ||
      request.program().kind != ProgramKind::Executable ||
      request.program().testSuite ||
      !request.standardLibrary().useInstalledBundles ||
      request.rawPointerAudit() != RawPointerAuditMode::Off ||
      request.optimizationOutputs().requested() ||
      target.executionProfile != ExecutionProfile::SingleThreaded ||
      !target.runtimeCapabilities.threads)
    return source();
  const char *profile;
  if (request.optimization() == OptimizationLevel::O0)
    profile = "dev";
  else if (request.optimization() == OptimizationLevel::O3)
    profile = "release";
  else
    return source();

  const auto root =
      std::filesystem::weakly_canonical(request.standardLibrary().root);
  const auto directory = root.parent_path() / "precompiled-stdlib" /
                         targetTriple(target) / profile;
  if (!std::filesystem::is_directory(directory))
    return source();

  SourceLoader loader;
  archives(loader);
  std::optional<AdmissionEnvironment> system;
  struct LoadedModule {
    std::string digest;
    AdmittedLibraries admitted;
    std::filesystem::path entry;
    std::shared_ptr<const CompiledTemplateModule> templateModule;
    std::vector<CompiledModuleEntry> nativeEntries;
    std::shared_ptr<const CompiledModuleScope> scope;
  };
  std::map<std::string, LoadedModule> loaded;
  std::size_t totalBytes = 0;
  std::size_t declarations = 0;
  // Recipe modules expose their own declaration and import skeleton at their
  // public path. The ordinary source loader still resolves its dependencies.
  for (const auto &module : installedModules) {
    const std::string name(module.target);
    if (module.facade.empty()) {
      const auto entry = root / module.entry;
      if (overlays.contains(entry.string()))
        throw std::invalid_argument(
            "project interface overlaps the installed standard library");
      loader.useArchivedEmbeddedInputs(entry.string());
      loader.deferInstalledModule(entry.string(), [&, name, entry] {
        const auto artifact = directory / (name + ".gtilib");
        const auto bytes = readCompiledLibraryFileBounded(
            artifact, libraryBundleByteLimit - totalBytes);
        totalBytes += bytes.size();
        const auto templateDigest = hash(bytes);
        // This is executable compiler input belonging to the installed sysroot.
        // Require the installer's independent receipt before reading
        // declarations, including imports and trusted standard-library
        // operations.
        if (readCompiledLibraryFileBounded(artifact.string() + ".sha256", 65) !=
            templateDigest + "\n")
          throw std::invalid_argument(
              "installed generic library receipt mismatch");
        auto bundle = decodeLibraryBundle(bytes);
        const bool mixed =
            bundle.interfaceMetadata.starts_with(nativeModuleMagic);
        if (!bundle.templateOnly && !mixed)
          throw std::invalid_argument("expected generic library envelope");
        if (!system)
          system = admissionEnvironment(request, runtime,
                                        LibraryProfile::InstalledStdlib);
        auto expected = system->identity;
        expected.library = templateLibraryIdentity({"gti-std", name, {}});
        expected.sources = bundle.identity.sources;
        requireLibraryBundleCompatibility(bundle, expected, {});
        NativeModule module{bundle.interfaceMetadata};
        AdmittedLibraries admitted;
        if (mixed) {
          module = readNativeModule(bundle);
          verifyCompiledScalarObject(bundle.objects.front().bytes,
                                     request.target(), module.symbols,
                                     system->runtimeSymbols);
          admitted.objects = std::move(bundle.objects);
          admitted.symbols = std::move(module.symbols);
        }
        auto templateModule = std::make_shared<const CompiledTemplateModule>(
            decodeTemplateModule(module.recipe));
        loaded.emplace(name,
                       LoadedModule{templateDigest, std::move(admitted), entry,
                                    templateModule, std::move(module.entries),
                                    module.scope});
        return templateModule->declarations + "\n// compiled template " +
               templateDigest + "\n";
      });
      continue;
    }
    const auto path = root / (".gti-compiled-" + name + ".gti");
    if (overlays.contains(path.string()) ||
        !overlays.emplace((root / module.entry).string(), module.facade).second)
      throw std::invalid_argument(
          "project interface overlaps the installed standard library");
    // Only the actual import graph triggers artifact reads. Share one identity
    // and runtime symbol inventory across every module reached in this build.
    loader.deferSource(path.string(), [&, name, path] {
      if (!system)
        system = admissionEnvironment(request, runtime,
                                      LibraryProfile::InstalledStdlib);
      const CompiledLibraryImport selection{
          "gti-std", name, directory / (name + ".gtilib"), path};
      auto bytes = readCompiledLibraryFileBounded(
          selection.artifact, libraryBundleByteLimit - totalBytes);
      totalBytes += bytes.size();
      auto digest = hash(bytes);
      std::vector<ScalarBundleInput> bundles;
      bundles.push_back({decodeLibraryBundle(bytes), path, selection, digest});
      auto admitted = admitScalarLibraries(request, bundles, *system);
      if (admitted.facades.size() != 1 ||
          admitted.facades.front().path != path.string())
        throw std::invalid_argument("invalid installed " + name +
                                    " module interface");
      auto &facade = admitted.facades.front();
      declarations += facade.signatures.size();
      if (declarations > 256)
        throw std::invalid_argument(
            "combined compiled interface exceeds 256 declarations");
      auto interface = std::move(facade.source);
      loaded.emplace(name,
                     LoadedModule{std::move(digest), std::move(admitted)});
      return interface;
    });
  }
  CompiledLibraryInputs inputs{
      loadCompilationInputs(request, loader, progress, overlays)};
  if (!loaded.empty()) {
    std::string receipts;
    for (auto &[name, module] : loaded) {
      field(receipts, name);
      field(receipts, module.digest);
      if (module.templateModule) {
        auto &graph = inputs.compilation.sourceGraph;
        auto unit = graph.sourceUnitForPath(module.entry.string());
        graph.attachCompiledTemplate(unit, std::move(module.templateModule));
        for (auto &entry : module.nativeEntries)
          inputs.moduleImports.push_back(
              {unit, std::move(entry), module.scope});
      }
      std::move(module.admitted).bind(inputs);
    }
    inputs.compilation.standardLibraryBundleDigest = hash(receipts);
    validateModuleDependencies(inputs, root);
  }
  if (fromSource && fromSource->compilation.packageCode) {
    // Source loading failed, for example in an installation with only
    // module bundles. A project library can still call the toolchain's
    // native entries. Keep those link inputs without authorizing direct
    // bindings against a different declaration graph.
    inputs.compilation.packageCode =
        std::move(fromSource->compilation.packageCode);
    std::ranges::move(fromSource->objects, std::back_inserter(inputs.objects));
    std::ranges::move(fromSource->nativeRegionUnits,
                      std::back_inserter(inputs.nativeRegionUnits));
    inputs.compilation.standardLibraryBundleDigest =
        hash(fromSource->compilation.standardLibraryBundleDigest +
             inputs.compilation.standardLibraryBundleDigest);
  }
  inputs.unusedToolchainPackage = std::move(unused);
  return inputs;
}

} // namespace

CompiledLibraryInputs
loadProjectLibraryInputs(const CompilationRequest &request,
                         std::span<const CompiledLibraryImport> imports,
                         const std::filesystem::path &runtime,
                         ProgressObserver *progress) {
  return prepareScalarConsumer(request, imports, runtime, progress,
                               StandardLibraryInput::Installed);
}

CompiledLibraryInputs
loadStandardLibraryInputs(const CompilationRequest &request,
                          const std::filesystem::path &runtime,
                          ProgressObserver *progress, bool projectBuild) {
  return loadExecutableInputs(request, runtime, progress, {},
                              projectBuild ? ToolchainPackageUse::Binding
                                           : ToolchainPackageUse::None);
}

CompilationResult compileWithLibraryImports(
    const CompilationRequest &request, CompilationInputs inputs,
    std::vector<CompiledScalarImport> imports, ProgressObserver *progress,
    LlvmCodegenUnitCache *unitCache,
    std::vector<CompiledModuleImport> moduleImports) {
  auto options = llvmBackendOptions(request);
  options.unitCache = unitCache;
  auto packageCode = inputs.packageCode;
  options.packageCode = packageCode.get();
  LlvmBackend native(options);
  ScalarBackend backend(std::move(imports), native);
  backend.importModuleEntries(std::move(moduleImports),
                              request.standardLibrary().root.string());
  auto checkedRequest = inputs.projectLibraryBundleDigest.empty()
                            ? request.withDefinitionClosure()
                            : request.forExecutable();
  return compileWithBackend(checkedRequest, std::move(inputs), backend,
                            progress);
}

CheckResult compiledScalarCheckResult(CompilationResult result) {
  CheckResult check;
  check.status = result.succeeded() ? CheckStatus::Success
                 : result.status == CompilationStatus::FrontendFailure
                     ? CheckStatus::FrontendFailure
                     : CheckStatus::ValidationFailure;
  check.sources = std::move(result.sources);
  check.diagnostics = std::move(result.diagnostics);
  if (result.status == CompilationStatus::MirVerificationFailure) {
    check.driverDiagnostic =
        "gti: internal compiler error: MIR verification failed";
    if (!result.mirErrors.empty())
      *check.driverDiagnostic += ": " + result.mirErrors.front().message;
  }
  if (result.backendFailureDetails)
    check.driverDiagnostic =
        "gti: compiled library check: " + *result.backendFailureDetails;
  return check;
}

CheckResult checkWithStandardLibraries(const CompilationRequest &request,
                                       const std::filesystem::path &runtime,
                                       ProgressObserver *progress) {
  try {
    auto inputs = loadStandardLibraryInputs(request, runtime, progress);
    return checkCompilation(request, std::move(inputs.compilation), progress);
  } catch (const std::exception &error) {
    CheckResult result;
    result.status = CheckStatus::ArtifactFailure;
    result.driverDiagnostic =
        "gti: compiled standard library: " + std::string(error.what());
    return result;
  }
}

CompiledScalarConsumerResult compileCompiledScalarConsumer(
    const CompilationRequest &request, std::string_view bytes,
    const std::filesystem::path &path, const std::filesystem::path &runtime,
    const CompiledLibraryImport *selected) {
  std::vector<ScalarBundleInput> bundles;
  bundles.push_back({decodeLibraryBundle(bytes), path,
                     selected ? std::optional(*selected) : std::nullopt,
                     hash(bytes)});
  auto prepared =
      prepareScalarConsumer(request, std::move(bundles), runtime, nullptr,
                            StandardLibraryInput::Installed);
  LlvmBackend native(llvmBackendOptions(request));
  ScalarBackend backend(std::move(prepared.imports), native);
  backend.importModuleEntries(std::move(prepared.moduleImports),
                              request.standardLibrary().root.string());
  CompiledScalarConsumerResult result;
  result.compilation = compileWithBackend(
      request.forExecutable(), std::move(prepared.compilation), backend);
  if (result.compilation.succeeded()) {
    result.objects = std::move(prepared.objects);
    result.nativeRegionUnits = std::move(prepared.nativeRegionUnits);
  }
  return result;
}

CompiledScalarConsumerResult
compileCompiledScalarConsumer(const CompilationRequest &request,
                              std::span<const CompiledLibraryImport> imports,
                              const std::filesystem::path &runtime) {
  auto prepared = prepareScalarConsumer(request, imports, runtime, nullptr,
                                        StandardLibraryInput::Installed);
  LlvmBackend native(llvmBackendOptions(request));
  ScalarBackend backend(std::move(prepared.imports), native);
  backend.importModuleEntries(std::move(prepared.moduleImports),
                              request.standardLibrary().root.string());
  CompiledScalarConsumerResult result;
  result.compilation = compileWithBackend(
      request.forExecutable(), std::move(prepared.compilation), backend);
  if (result.compilation.succeeded()) {
    result.objects = std::move(prepared.objects);
    result.nativeRegionUnits = std::move(prepared.nativeRegionUnits);
  }
  return result;
}

CompiledLibrarySnapshot reusableCompiledScalarLibrarySnapshot(
    const CompilationRequest &request, const CompiledLibraryTarget &target,
    std::span<const CompiledLibraryImport> imports,
    const std::filesystem::path &runtime, const std::filesystem::path &artifact,
    std::vector<std::filesystem::path> *sourceFiles,
    LocalPackageProof *packageProof) {
  try {
    auto bytes =
        std::make_shared<const std::string>(readCompiledLibraryFile(artifact));
    auto bundle = decodeLibraryBundle(*bytes);
    const bool upgraded = target.automatic && !target.packageCode &&
                          target.functions.empty() && imports.empty() &&
                          bundle.packageCode;
    if (target.packageCode || upgraded) {
      if (!bundle.packageCode ||
          (!bundle.interfaceMetadata.starts_with(packageMagic) &&
           !bundle.interfaceMetadata.starts_with(
               compiled_module::completeStoresPackageMagic) &&
           !bundle.interfaceMetadata.starts_with(
               compiled_module::entryPackageMagic) &&
           !bundle.interfaceMetadata.starts_with(
               compiled_module::indexedPackageMagic) &&
           !bundle.interfaceMetadata.starts_with(
               compiled_module::typedPackageMagic) &&
           !bundle.interfaceMetadata.starts_with("gti.package-code.3\n")))
        return {};
      auto proof = findLocalCompiledPackage(hash(*bytes));
      if (!proof)
        return {};
      const auto packageRequest =
          upgraded ? request : request.withPackageInterfaces();
      auto prepared =
          imports.empty()
              ? CompiledLibraryInputs{loadCompilationInputs(packageRequest)}
              : prepareScalarConsumer(packageRequest, imports, runtime);
      if (!prepared.compilation.succeeded())
        return {};
      auto packageTarget = target;
      packageTarget.packageCode = true;
      const auto profile =
          producerProfile(prepared.compilation.sourceGraph, &packageTarget);
      auto expected = environment(request, runtime, profile);
      expected.library = templateLibraryIdentity(target);
      expected.sources =
          producerSources(request, prepared.compilation, &packageTarget);
      requireLibraryBundleCompatibility(bundle, expected,
                                        prepared.dependencies);
      auto archive = readPackage(bundle);
      LlvmPackageCode code;
      std::vector<std::filesystem::path> files;
      auto current = snapshotPackage(prepared.compilation, target,
                                     expected.library, code, files);
      if (archive.module != current.module ||
          archive.sources != current.sources)
        return {};
      auto packageImports =
          runtimeImports(runtime, request.target(), expected.runtime);
      if (profile == LibraryProfile::Project)
        if (const auto package = toolchainPackage(request, runtime))
          packageImports.insert(packageImports.end(),
                                package->entries->symbols.begin(),
                                package->entries->symbols.end());
      packageImports.insert(packageImports.end(),
                            archive.foreignImports.begin(),
                            archive.foreignImports.end());
      verifyCompiledScalarObject(
          bundle.objects.front().bytes, request.target(),
          {archive.symbols.begin(), archive.symbols.end()}, packageImports);
      if (archive.checkedClosure.empty())
        return {};
      if (sourceFiles)
        *sourceFiles = std::move(files);
      if (packageProof)
        *packageProof = std::move(proof);
      return bytes;
    }
    const bool mixed = bundle.interfaceMetadata.starts_with(nativeModuleMagic);
    if (bundle.templateOnly || mixed) {
      if (!imports.empty() ||
          (mixed ? target.functions.empty() : !target.functions.empty()))
        return {};
      auto inputs = loadCompilationInputs(request);
      if (!inputs.succeeded())
        return {};
      const auto profile = producerProfile(inputs.sourceGraph, &target);
      auto expected = environment(request, runtime, profile);
      expected.library = templateLibraryIdentity(target);
      expected.sources = producerSources(request, inputs, &target);
      requireLibraryBundleCompatibility(bundle, expected, {});
      NativeModule module{bundle.interfaceMetadata};
      if (mixed) {
        module = readNativeModule(bundle);
        verifyCompiledScalarObject(
            bundle.objects.front().bytes, request.target(), module.symbols,
            runtimeImports(runtime, request.target(), expected.runtime));
      }
      if (profile == LibraryProfile::Project)
        (void)decodeProjectTemplate(module.recipe);
      else
        (void)decodeTemplateModule(module.recipe);
      if (sourceFiles)
        *sourceFiles = producerImplementations(inputs.sourceGraph);
      return bytes;
    }
    auto signatures = readInterface(bundle.interfaceMetadata);
    (void)checkedOptimizationBodies(bundle, signatures);
    const auto owner = decodedKey(signatures.front()).owner;
    if (owner.package != target.package || owner.target != target.target)
      return {};
    auto prepared = imports.empty()
                        ? CompiledLibraryInputs{loadCompilationInputs(request)}
                        : prepareScalarConsumer(request, imports, runtime);
    if (!prepared.compilation.succeeded())
      return {};
    auto expected =
        environment(request, runtime,
                    producerProfile(prepared.compilation.sourceGraph, &target));
    auto allowedImports =
        runtimeImports(runtime, request.target(), expected.runtime);
    allowedImports.insert(allowedImports.end(), prepared.symbols.begin(),
                          prepared.symbols.end());
    expected.library = libraryIdentity(signatures);
    expected.sources = producerSources(request, prepared.compilation, &target);
    requireLibraryBundleCompatibility(bundle, expected, prepared.dependencies);
    if (bundle.objects.size() != 1 || bundle.objects.front().name != "unit.o")
      return {};
    std::vector<std::string> symbols;
    for (const auto &signature : signatures)
      symbols.push_back(compiledScalarSymbol(signature));
    verifyCompiledScalarObject(bundle.objects.front().bytes, request.target(),
                               symbols, allowedImports);
    if (sourceFiles)
      *sourceFiles = producerImplementations(prepared.compilation.sourceGraph);
    return bytes;
  } catch (const std::exception &) {
    return {};
  }
}

bool reusableCompiledScalarLibraryTarget(
    const CompilationRequest &request, const CompiledLibraryTarget &target,
    std::span<const CompiledLibraryImport> imports,
    const std::filesystem::path &runtime,
    const std::filesystem::path &artifact) {
  return bool(reusableCompiledScalarLibrarySnapshot(request, target, imports,
                                                    runtime, artifact));
}

CheckResult checkCompiledScalarProject(const ProjectBuildPlan &plan,
                                       const ToolchainLayout &toolchain,
                                       ProgressObserver *progress) {
  try {
    const auto producer = plan.compiledLibrary();
    const auto &consumers = plan.compiledImports();
    if (!producer && consumers.empty())
      throw std::invalid_argument(
          "checking requires exactly one compiled library producer or import");
    if (!plan.bindgenImports().empty())
      throw std::invalid_argument("compiled-library checking does not run "
                                  "bindgen imports in this profile");
    if (plan.keepCpp())
      throw std::invalid_argument(
          "compiled-library checking does not support retained C++");
    if (producer && !producer->packageCode) {
      if (!plan.buildScripts().empty())
        throw std::invalid_argument("compiled library producers do not support "
                                    "native build scripts in this profile");
      if (const auto diagnostic =
              compiledScalarProducerInputDiagnostic(plan.nativeInputs()))
        throw std::invalid_argument(*diagnostic);
    }
    const auto request =
        CompilationRequest(
            plan.entry(), toolchain.standardLibrary, plan.target(),
            plan.optimization(), plan.cppStandard(), plan.packageSources(),
            plan.configurationFlags(), {}, plan.warnings(), plan.debugInfo(),
            plan.packageWarnings(), plan.rawPointerAudit(),
            plan.programRequest(), plan.declaredConfigurationFlags(),
            plan.rawPointerAuditLibraryFindings())
            .withBackend(plan.backend())
            .withCompileLimits(plan.compileLimits());
    ScalarCheckBackend sink;
    if (producer) {
      auto prepared =
          consumers.empty()
              ? CompiledLibraryInputs{loadCompilationInputs(request, progress)}
              : prepareScalarConsumer(request, consumers,
                                      toolchain.runtimeLibrary, progress);
      auto &inputs = prepared.compilation;
      const auto profile = producerProfile(inputs.sourceGraph, &*producer);
      auto id = environment(request, toolchain.runtimeLibrary, profile);
      id.sources = producerSources(request, inputs, &*producer);
      const auto producerRequest = request.withApplicationBodies();
      auto frontend = detail::analyzeForArtifact(producerRequest,
                                                 std::move(inputs), progress);
      if (producer->packageCode) {
        return compiledScalarCheckResult(detail::generateArtifact(
            producerRequest, std::move(frontend), sink, progress));
      }
      const bool nativeModule = requestsNativeModule(frontend, &*producer);
      auto projected =
          projectModuleMetadata(frontend, &*producer, profile,
                                !prepared.dependencies.empty(), nativeModule);
      if (projected && !nativeModule) {
        CheckResult checked;
        checked.status = CheckStatus::Success;
        checked.sources = std::move(frontend.sources);
        checked.diagnostics = std::move(frontend.diagnostics);
        return checked;
      }
      auto selection = producerSelection(frontend, &*producer, profile);
      ScalarBackend backend({}, frontend.sourceGraph.entryUnit(), sink,
                            std::move(selection), std::move(prepared.imports));
      if (nativeModule) {
        id.library = templateLibraryIdentity(*producer);
        auto deps =
            moduleDependencies(frontend, request.standardLibrary().root);
        backend.selectModule(nativeModuleIdentity(id, *projected, deps),
                             request.standardLibrary().root.string(), deps);
      }
      return compiledScalarCheckResult(detail::generateArtifact(
          producerRequest, std::move(frontend), backend, progress));
    }
    auto prepared =
        prepareScalarConsumer(request, consumers, toolchain.runtimeLibrary,
                              progress, StandardLibraryInput::Installed);
    // Object admission is complete. Checking never links these bytes, so do
    // not keep them alive while analyzing the consumer.
    prepared.objects.clear();
    ScalarBackend backend(std::move(prepared.imports), sink);
    backend.importModuleEntries(std::move(prepared.moduleImports),
                                request.standardLibrary().root.string());
    return compiledScalarCheckResult(
        compileWithBackend(request.forExecutable(),
                           std::move(prepared.compilation), backend, progress));
  } catch (const std::exception &error) {
    CheckResult result;
    result.status = CheckStatus::ArtifactFailure;
    result.driverDiagnostic =
        "gti: compiled library: " + std::string(error.what());
    return result;
  }
}

} // namespace lang::driver
