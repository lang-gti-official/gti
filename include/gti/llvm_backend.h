#pragma once

#include "gti/backend.h"
#include "gti/compiled_interface_names.h"
#include "gti/mir.h"
#include "gti/region_relations.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

struct TargetInfo;

inline constexpr unsigned maxLlvmCodegenUnits = 256;

enum class LlvmCodegenOptimization {
  None,
  Less,
  Default,
  Aggressive,
};

// UndefinedMemory checks original generated load/store null/alignment only;
// it does not claim complete undefined-behavior instrumentation.
enum class LlvmInstrumentationMode {
  None,
  Address,
  UndefinedMemory,
  AddressAndUndefinedMemory,
  Thread,
};

// Stable policy spelling for cache/provenance records. Invalid values reject.
[[nodiscard]] std::string_view
llvmInstrumentationModeName(LlvmInstrumentationMode mode);

// Policy for the native LLVM backend. LLVM implementation types stay private
// to the backend translation unit so installed GTI headers remain LLVM-free.
struct LlvmCodegenUnits {
  unsigned units = 1;
  unsigned threads = 0; // Resolve from hardware concurrency when unspecified.
  bool incremental = false;
  // Use fewer units to optimize a small program.
  bool atMost = false;
};

// A managed project may cache independent machine-code inputs. Calls can
// run on different worker threads. Keys describe the unit input and pipeline,
// including resolved linkage and the definitions/declarations it consumes.
class LlvmCodegenUnitCache {
public:
  virtual ~LlvmCodegenUnitCache() = default;
  virtual std::optional<std::string> lookup(std::string_view bitcode,
                                            std::string &key) = 0;
  virtual void store(const std::string &key, const std::string &object) = 0;
};

// A package may precompile source functions independently of an application.
// Only locally verified closed definitions have native entry records.
inline constexpr std::size_t packageSymbolLimit = 16384;
enum class LlvmPackageRoots { Concrete, StaticCalls, None };
struct LlvmPackageCode {
  LlvmPackageRoots roots = LlvmPackageRoots::Concrete;
  bool producer = false;
  bool allowBindings = false;
  // Leaves generic instances and small functions for each consumer to compile,
  // so that they can be inlined there.
  bool inlineInConsumer = false;
  // Leaves a function that may access program storage for each consumer to
  // compile, together with everything that calls it.
  bool omitStorageAccess = false;
  std::set<std::string> runtimeSymbols;
  std::map<unsigned, std::string> sourceScopes;
  std::set<std::string> symbols;
  // Foreign C functions the package object calls. Each is an extern
  // declaration in the package's source closure; the application's native
  // link supplies it exactly as it does for the same calls compiled from
  // source.
  std::set<std::string> foreignImports;
  // Producer candidates before native closure checking, or the concrete
  // entries actually imported by a consumer.
  std::map<std::size_t, std::string> checkedEntries;
  std::map<std::size_t, std::string> checkedConstructors;
  std::map<std::size_t, std::string> checkedDestructors;
  PackageStorageEffects storageEffects;
  PackageRetentions retentions;
  PackageRelations relations;
  // Authenticated producer inventory, not a final-link verdict. Absence is
  // unknown, distinct from a present inventory with no bodies or conversions.
  std::optional<RegionLinkInventory> regionLinkInventory;
  // Exact rows for all inventory bodies, including private/structural bodies.
  // Separate from the exported-symbol relations used by ordinary native calls.
  PackageRelations regionLinkRows;
  std::map<std::size_t, std::string> storageSymbols;
  // Stable source paths let a consumer isolate its concrete instantiations of
  // library code from app code in the incremental LLVM object cache.
  std::map<unsigned, std::string> partitionSources;
  // Only a placement hint. These definitions have no native package binding.
  std::set<unsigned> dependencySources;
  unsigned objectUnits = 0;
  unsigned reusedObjectUnits = 0;
  std::size_t reusedCalls = 0;
  // Symbols the toolchain's own package defines, and the functions this
  // program binds to one.
  std::set<std::string> toolchainSymbols;
  std::size_t toolchainFunctions = 0;
  std::size_t verifiedUnits = 0;
  std::size_t checkedFunctions = 0;
  // A consumer: the non-generic functions, constructors and destructors of
  // its dependency packages that it compiled from source, as `file:line`.
  // Each is one that its package did not precompile.
  std::vector<std::string> sourceCompiled;
};

// The native definitions of a finished build, which a later edit of a few
// bodies links against and overrides.
// One datum of program storage: its type, size, alignment, mutability, initial
// contents and how it is initialized and cleaned up. An edit links to the
// recorded datum by name, so its own must have the same facts.
struct LlvmStorage {
  SymbolId symbol = 0;
  // A digest. Empty if something in the datum cannot be compared.
  std::string facts;
  // What the addresses in the datum lead to, in the order it holds them.
  struct Reference {
    // Zero for a body.
    SymbolId storage = 0;
    MirBodyAddress body{};
  };
  std::vector<Reference> references = {};
};

struct LlvmBaseDefinitions {
  std::map<std::pair<MirBodyKind, std::size_t>, std::string> bodies;
  // Mutable storage. Everything else in a module may be duplicated.
  std::set<std::string> state;
  // The symbols of static storage that a package's object defines too.
  std::map<SymbolId, std::string> shared;
  std::vector<LlvmStorage> storage;
  // The polymorphic classes whose objects the program allocates. Only their
  // dispatch tables have a cleanup.
  std::set<HirClassInstanceId> owned;
  // Whether the program runs tasks on threads of its own.
  bool runsTasks = false;
};

// Emit only the replaced bodies, and the bodies `base` does not define. The
// first object has failure tables, and each other one a single body: a later
// edit can replace that and keep the rest.
struct LlvmReplacement {
  const LlvmBaseDefinitions *base = nullptr;
  std::set<std::pair<MirBodyKind, std::size_t>> bodies;
  // `base`'s failure locations, whether its own table is out of date, and where
  // source lines have moved since.
  const FailureTable *failures = nullptr;
  bool movedBefore = false;
  std::vector<MovedSource> moved;
  // The failures of earlier edits, by symbol, and the symbol for these.
  std::vector<std::pair<std::string, const FailureTable *>> layers;
  std::string layer;
  // The symbols for bodies that `base` does not define.
  std::map<std::pair<MirBodyKind, std::size_t>, std::string> names;
  // Filled with the body that each object after the first defines.
  std::vector<std::string> *symbols = nullptr;
  // The symbols of program storage, and those that `base` has for it.
  std::map<SymbolId, SymbolId> storage;
  // Of those, what this defines: storage that `base` does not have, or has with
  // other contents. The second overrides it. `data` is filled with the names.
  std::set<SymbolId> defined;
  std::set<std::string> *data = nullptr;
  // The polymorphic classes in `base` whose tables have a cleanup, or do not.
  std::set<HirClassInstanceId> owned;
  std::set<HirClassInstanceId> unowned;
  // Filled with those that the replaced bodies allocate.
  std::set<HirClassInstanceId> *allocated = nullptr;
  bool baseRunsTasks = false;
  // The names of bodies that `base` checked but did not compile start with
  // this. If the replaced bodies need any, compilation fails and lists them.
  static constexpr std::string_view uncompiled = "gti.uncompiled.";
  std::vector<std::string> *missing = nullptr;

  [[nodiscard]] bool emits(MirBodyAddress address) const {
    const std::pair key(address.kind, address.owner);
    return bodies.contains(key) || !base->bodies.contains(key);
  }
};

// Passive observations from the final module handed to machine emission.
// A missing body identity includes generated definitions, aliases and assembly.
// Audited generated lowering operation, not an unconditional region-effect row.
enum class LlvmGeneratedAbiOperation { FailureOriginatorV1 };
enum class LlvmNativeRequirementKind { GeneratedAbiMemoryServices };
struct LlvmNativeRequirement {
  LlvmNativeRequirementKind kind =
      LlvmNativeRequirementKind::GeneratedAbiMemoryServices;
  std::size_t objectIndex = 0;
  bool operator==(const LlvmNativeRequirement &) const = default;
};
struct LlvmMaterializedDefinition {
  std::string symbol;
  std::optional<MirBodyAddress> body;
  // Ordered object index; local native names may repeat in another object.
  std::size_t objectIndex = 0;
  std::optional<LlvmGeneratedAbiOperation> generatedAbi;
  bool operator==(const LlvmMaterializedDefinition &) const = default;
};
struct LlvmMaterialization {
  bool complete = false;
  std::vector<LlvmMaterializedDefinition> definitions;
  // In artifact order, including units with no definitions. A cached object
  // has bytes but no owner receipt, so complete must still be false.
  std::vector<std::string> objectDigests;
  // Unconditional per selected unit, even after helper deletion and cache hits.
  // This producer cannot discharge them or authorize an empty effect row.
  std::vector<LlvmNativeRequirement> pendingNativeRequirements;
  bool operator==(const LlvmMaterialization &) const = default;
};

struct LlvmBackendOptions {
  LlvmCodegenOptimization optimization = LlvmCodegenOptimization::None;
  bool debugInfo = false;
  LlvmInstrumentationMode instrumentation = LlvmInstrumentationMode::None;
  // Return the module as textual LLVM IR (`.ll`) instead of object bytes: the
  // exact module object emission would hand to target code generation, after
  // GTI's own MIR optimization and the selected LLVM pipeline. Inspection only;
  // never part of object-cache identity.
  bool textualIr = false;
  LlvmCodegenUnits codegen;
  LlvmCodegenUnitCache *unitCache = nullptr;
  // Comparison-only, invocation-local observation; never changes code,
  // linkage or admission. Do not share a sink between concurrent invocations.
  // Partition emitters strip this pointer before creating worker options.
  LlvmMaterialization *materialization = nullptr;
  // Emit distributed library objects for the platform baseline. Ordinary
  // native compilations retain their host's deployment target.
  bool distributedLibrary = false;
  LlvmPackageCode *packageCode = nullptr;
  // Filled by an incremental build whose definitions can be overridden.
  LlvmBaseDefinitions *baseDefinitions = nullptr;
  const LlvmReplacement *replacement = nullptr;
  // Filled with every datum the program has, in the order of their symbols.
  std::vector<LlvmStorage> *storage = nullptr;
  // Describe the storage and generate nothing.
  bool storageOnly = false;
};

// Resolved producer facts for whole-program object caches. LLVM types remain
// private; an unavailable fact disables reuse, not executable generation.
struct LlvmBackendIdentity {
  std::string schema;
  std::string llvmVersion;
  std::string compilerExecutable;
  std::string triple;
  std::string dataLayout;
  std::string cpu;
  std::string tuneCpu;
  std::string features;
  std::uint64_t privateAbi = 0;
  std::uint64_t relocation = 0;
  std::uint64_t codeModel = 0;
  std::uint64_t codegenOptimization = 0;
  unsigned codegenUnits = 1;
  std::string partitioner;
  bool debugInfo = false;
  std::string instrumentation;
};

[[nodiscard]] std::optional<LlvmBackendIdentity>
queryLlvmBackendIdentity(const TargetInfo &target, LlvmBackendOptions options,
                         std::string &error);

// Runtime C exports and LLVM's bounded target memory-helper family. The archive
// must be independently selected and compatibility-pinned, not bundle supplied.
[[nodiscard]] std::vector<std::string>
compiledLibrarySupportSymbols(std::string_view archive,
                              const TargetInfo &target);

// A host relocatable object with exactly the declared external definitions and
// explicitly selected GTI imports plus compiledLibrarySupportSymbols.
void verifyCompiledScalarObject(std::string_view bytes,
                                const TargetInfo &target,
                                const std::vector<std::string> &symbols,
                                const std::vector<std::string> &imports = {});

class LlvmBackend final : public Backend {
public:
  explicit LlvmBackend(LlvmBackendOptions options = {});

  [[nodiscard]] std::string_view name() const override;
  [[nodiscard]] bool reachedCodeOnly() const override { return true; }
  [[nodiscard]] BackendArtifact generate(LoweredProgram program) override;

private:
  LlvmBackendOptions options;
};

} // namespace lang
