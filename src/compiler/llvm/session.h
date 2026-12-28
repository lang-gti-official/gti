#pragma once

#include "../procedural_lowering.h"
#include "gti/llvm_admission.h"
#include "optimized_units.h"
#include "generated_abi.h"
#include <variant>

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ValueHandle.h>
#include <llvm/Target/TargetMachine.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <span>
#include <tuple>
#include <vector>

namespace lang::native_llvm {

class Layouts;
class Abi;
class DebugInfo;
struct FunctionAbi;

// Private, invalidatable whole-program ABI, not an external GTI ABI promise.
inline constexpr unsigned executionAbiVersion = 2;

[[nodiscard]] std::unique_ptr<llvm::TargetMachine>
makeMachine(const TargetInfo &target, LlvmBackendOptions options);

// Units consume verified LLVM IR. A source partition callback selects the
// incremental O0 pipeline, which optimizes an uncached unit before emission.
// The optional test probe injects diagnostics in the worker's own context.
[[nodiscard]] BackendArtifact emitObjectUnits(
    llvm::Module &module, const TargetInfo &target, LlvmBackendOptions options,
    llvm::function_ref<void(unsigned, llvm::LLVMContext &)> testProbe = {},
    llvm::function_ref<unsigned(const llvm::Function &)> sourcePartition = {},
    llvm::function_ref<std::optional<MirBodyAddress>(const llvm::Function &)>
        materializedOwner = {},
    llvm::function_ref<std::optional<LlvmGeneratedAbiOperation>(const llvm::Function &)>
        generatedOwner = {},
    std::span<const LlvmNativeRequirementKind> nativeRequirements = {});

[[nodiscard]] BackendArtifact
emitOptimizedUnits(llvm::Module &module, const TargetInfo &target,
                   const LlvmBackendOptions &options, UnitHomes home,
                   llvm::function_ref<std::optional<MirBodyAddress>(
                       const llvm::Function &)> materializedOwner = {},
                   llvm::function_ref<std::optional<LlvmGeneratedAbiOperation>(
                       const llvm::Function &)> generatedOwner = {},
                   std::span<const LlvmNativeRequirementKind> nativeRequirements = {});

// Drop unused declarations from a source-partition clone before writing it.
// Keep definitions and references from either IR or metadata.
void prunePartitionDeclarations(llvm::Module &unit);

// Partition validation consumes each expected definition once. The final
// empty inventory proves that the units contain every expected symbol.
using CodegenDefinitionInventory =
    llvm::StringMap<llvm::GlobalValue::LinkageTypes>;
void consumeCodegenUnitDefinitions(const llvm::Module &unit,
                                   CodegenDefinitionInventory &remaining);
void requireCompleteCodegenDefinitions(
    const CodegenDefinitionInventory &remaining);

// The processor whose costs guide optimization and scheduling, without
// enabling any instruction beyond the machine's generic feature baseline.
// Empty means the machine's own CPU. macOS arm64 tunes for Apple M1, the
// platform C++ compiler's default and the oldest Apple silicon macOS runs on.
[[nodiscard]] std::string_view tuneCpu(const TargetInfo &target);

// After LLVM has consumed no-wrap facts, share live checked arithmetic with
// dominating overflow intrinsics, complete edge-wise PHI matches, or exactly
// equivalent constant-range detectors. Never drops a failure or changes CFG.
// Kept testable for operand, range-equivalence and dominance negatives.
void reuseCheckedArithmeticResults(llvm::Module &module);

// Promote only private, direct-call scalar result slots whose publication is
// immediately followed by a successful return. Open/address-taken signatures
// and failure publication retain the ordinary private ABI.
// `replaced` is told of each function that another one takes the place of.
void promotePrivateScalarResults(
    llvm::Module &module,
    llvm::function_ref<void(llvm::Function &, llvm::Function &)> replaced = {});

// A private recursive body may have broader entry inputs than its recursive
// edges. Clone only when every self edge proves the same bounded scalar domain.
// Unrestricted entries keep the original body and its checked failures.
bool specializeBoundedRecursion(llvm::Module &module);

class Session final {
public:
  explicit Session(VerifiedLoweredProgram program, LlvmBackendOptions options);
  explicit Session(const ProceduralLowering &plan);
  const ProceduralLowering *procedural() const {
    return std::get_if<ProceduralLowering>(&input_);
  }
  const MirProgram &mir() const { return *mir_; }
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  ~Session();

  [[nodiscard]] const LoweredProgram &program() const;
  [[nodiscard]] std::string privateSymbol(MirBodyAddress) const;
  [[nodiscard]] std::string instanceSuffix(MirBodyAddress) const;
  [[nodiscard]] llvm::LLVMContext &context() { return context_; }
  [[nodiscard]] llvm::Module &module() { return module_; }
  [[nodiscard]] Layouts &layouts() { return *layouts_; }
  [[nodiscard]] Abi &abi() { return *abi_; }
  [[nodiscard]] DebugInfo *debugInfo() { return debugInfo_.get(); }
  [[nodiscard]] const llvm::DataLayout &dataLayout() const;
  // Initial native atomic profile: no widening and no libatomic dependency.
  // This is target legalization policy, not a public lock-free guarantee.
  [[nodiscard]] bool supportsNativeAtomic(const llvm::Function &function,
                                          unsigned bits,
                                          std::uint64_t alignment) const;
  [[nodiscard]] LlvmBackendOptions options() const { return options_; }
  [[nodiscard]] const std::vector<std::string> &diagnostics() const {
    return diagnostics_;
  }

  void verify() const;
  // Comparison-only receipts from the real storage/ABI lowering factories.
  void observeFailureChannelAllocation(llvm::AllocaInst &, llvm::Function &);
  void observeFailureAbiArgument(llvm::Function &, const FunctionAbi &, std::size_t);

  void requireDefinition(llvm::Function &function);
  // Only the ABI declaration factory supplies this exact source identity.
  // Unregistered/generated functions retain their existing linkage.
  void requireSourceDefinition(HirFunctionInstanceId id,
                               llvm::Function &function);
  // Every body a build declares, by its exact identity.
  void recordBody(MirBodyAddress address, llvm::Function &function) {
    bodies_.emplace_back(address, &function);
    if (options_.materialization)
      // Preserve this exact definition identity, never follow RAUW to another
      // function. Deletion nulls the handle; a reused name/address proves nothing.
      materializationOwners_.emplace_back(address, &function);
  }
  [[nodiscard]] std::optional<MirBodyAddress>
  bodyOf(const llvm::Function &function) const {
    const auto found =
        std::ranges::find(bodies_, &function,
                          &std::pair<MirBodyAddress, llvm::Function *>::second);
    return found == bodies_.end() ? std::nullopt : std::optional(found->first);
  }
  [[nodiscard]] bool hasSourceDefinition(HirFunctionInstanceId id,
                                         const llvm::Function &function) const;
  // One shared private constant per distinct text literal in this module.
  // Identical source literals must observe one address, as the retained C++
  // representation does, and no optimization level may change that: constant
  // merging does not run at O0 and only applies to address-insignificant
  // globals. The storage is always NUL terminated so a counted view and a C
  // string share it.
  [[nodiscard]] llvm::GlobalVariable *textLiteral(std::string_view text);
  // Rejects unresolved GTI definitions, then verifies before and after the
  // selected LLVM pipeline. Never returns partial object bytes on failure.
  [[nodiscard]] BackendArtifact emitObject(std::string *inspection = nullptr);

private:
  friend class Failures;
  void observeFailureArtifact(llvm::GlobalVariable &);
  void observeFailureOriginator(llvm::Function &);
  void observeFailureOriginatorCall(llvm::CallInst &);
  std::optional<GeneratedAbiTracker> generatedAbi_;
  void initialize(const TargetInfo &target);
  BackendArtifact emitModule(std::string *inspection);
  std::variant<VerifiedLoweredProgram, ProceduralLowering> input_;
  const MirProgram *mir_;
  LlvmBackendOptions options_;
  std::vector<std::string> diagnostics_;
  std::vector<llvm::Function *> requiredDefinitions_;
  bool diagnosticError_ = false;
  bool emissionStarted_ = false;
  llvm::LLVMContext context_;
  std::unique_ptr<llvm::TargetMachine> machine_;
  llvm::Module module_;
  std::unique_ptr<Layouts> layouts_;
  std::unique_ptr<Abi> abi_;
  std::unique_ptr<DebugInfo> debugInfo_;
  std::vector<std::pair<HirFunctionInstanceId, llvm::Function *>>
      sourceDefinitions_;
  std::vector<std::pair<MirBodyAddress, llvm::Function *>> bodies_;
  std::vector<std::pair<MirBodyAddress, llvm::WeakVH>>
      materializationOwners_;
  void reportSourceCompiledPackageBodies();
  std::map<std::string, llvm::GlobalVariable *> textLiterals_;
  void publishBaseDefinitions();
  void linkReplacement();
  BackendArtifact emitOptimizedProgram();
};

[[nodiscard]] std::string emitMachineObject(llvm::Module &module,
                                            llvm::TargetMachine &machine);

// Kept separate so target-contract mutations can be tested before any body
// lowering. All public GTI scalar facts must agree, not just pointer width.
void verifyTargetLayout(const TargetInfo &target,
                        const llvm::DataLayout &layout,
                        llvm::LLVMContext &context);

} // namespace lang::native_llvm
