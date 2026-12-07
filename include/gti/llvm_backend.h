#pragma once

#include "gti/backend.h"
#include "gti/compiled_interface_names.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

struct TargetInfo;
struct LlvmRuntimeTextPlan;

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
  // For an isolated checked body, return its unoptimized module as bitcode
  // with the requested source definition identified for unit replacement.
  unsigned captureBody = 0;
  LlvmCodegenUnits codegen;
  LlvmCodegenUnitCache *unitCache = nullptr;
  // Emit distributed library objects for the platform baseline. Ordinary
  // native compilations retain their host's deployment target.
  bool distributedLibrary = false;
  // Optional separately linked runtime text for checked managed O0 builds.
  LlvmRuntimeTextPlan *runtimeText = nullptr;
  LlvmPackageCode *packageCode = nullptr;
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
  [[nodiscard]] BackendArtifact generate(LoweredProgram program) override;

private:
  LlvmBackendOptions options;
};

} // namespace lang
