#pragma once

#include <llvm/ADT/STLFunctionalExtras.h>

#include "abi.h"

#include <llvm/IR/IRBuilder.h>

#include <functional>
#include <optional>
#include <set>
#include <tuple>

namespace lang::native_llvm {

// Guarded representation refinement over already-emitted table entries.
// Candidate metadata is advisory, never an exhaustive-target assertion.
// Returns the number of indirect sites promoted; the fallback is retained.
// There is a limit on the sites in functions with the same `budget`.
std::size_t promoteGuardedDispatchCalls(
    llvm::Module &module,
    llvm::function_ref<unsigned(const llvm::Function &)> budget = {});
void discardDispatchCandidateInventory(llvm::Module &module);

struct DispatchSlotPlan {
  HirFunctionInstanceId root = 0;
  HirFunctionInstanceId target = 0;
  HirClassInstanceId targetOwner = 0;
  std::int64_t receiverAdjustment = 0;
  bool pure = false;
  friend bool operator==(const DispatchSlotPlan &,
                         const DispatchSlotPlan &) = default;
};

struct DispatchViewPlan {
  HirClassInstanceId activeClass = 0;
  HirClassInstanceId viewClass = 0;
  std::vector<HirClassInstanceId> path;
  std::uint64_t offset = 0;
  DispatchLocation location;
  HirClassInstanceId profileOwner = 0;
  std::vector<DispatchSlotPlan> slots;
};

struct VirtualCallPlan {
  HirFunctionInstanceId root = 0;
  HirClassInstanceId sourceClass = 0;
  HirClassInstanceId rootOwner = 0;
  DispatchLocation location;
  std::size_t slot = 0;
  VirtualRootAbi abi;
  friend bool operator==(const VirtualCallPlan &,
                         const VirtualCallPlan &) = default;
};

struct LoadedVirtualCall {
  llvm::Value *callee = nullptr;
  llvm::Value *receiver = nullptr;
};

// The installed active class's complete-object address and the cleanup it
// selected when it was allocated as a unique-owner pointee. Both come from one
// descriptor load, before any lifecycle transition can replace that state.
struct LoadedCompleteCleanup {
  llvm::Value *complete = nullptr;
  llvm::Value *cleanup = nullptr;
};

// Native representation of already-selected virtual targets. This planner
// never resolves names, signatures or final overrides. All state is scoped
// to the immutable input and LLVM context of one emission session.
class Dispatch final {
public:
  Dispatch(Session &session, const LlvmAdmissionPlan &admission);
  Dispatch(Session &, const LlvmAdmissionPlan &&) = delete;
  Dispatch(Session &session, const ProceduralLowering &plan);
  [[nodiscard]] bool boundTo(const Session &selected) const {
    return &session == &selected;
  }
  [[nodiscard]] const std::vector<DispatchViewPlan> &
  views(HirClassInstanceId activeClass);
  [[nodiscard]] VirtualRootAbi rootAbi(HirFunctionInstanceId root);
  [[nodiscard]] const std::vector<HirFunctionInstanceId> &
  slotProfile(HirClassInstanceId view);
  // Validate the entire active state without declaring functions, demanding
  // source definitions, or publishing adapters/tables into the module.
  void preflightState(HirClassInstanceId activeClass);
  // Whether an active state selects a pure member. Such a state has no
  // executable table and is never installed.
  [[nodiscard]] bool pureState(HirClassInstanceId activeClass);
  // The state of a construction or cleanup phase. Only an abstract class's
  // phase can select pure members, and admission proves that nothing running
  // in such a phase observes it; that phase validates and installs nothing.
  // Every other state is validated and installed exactly.
  void preflightPhase(HirClassInstanceId activeClass);
  void installPhase(llvm::IRBuilder<> &ir, llvm::Value *completeObject,
                    HirClassInstanceId activeClass);
  // Entry receivers are the physical dispatch-pointer owner, not the logical
  // source view. Public native polymorphism remains independently gated.
  [[nodiscard]] llvm::Function *adjustment(HirClassInstanceId activeClass,
                                           HirClassInstanceId sourceView,
                                           HirFunctionInstanceId root,
                                           std::size_t physicalSlot);
  [[nodiscard]] llvm::GlobalVariable *table(HirClassInstanceId activeClass,
                                            HirClassInstanceId sourceView);
  void install(llvm::IRBuilder<> &ir, llvm::Value *completeObject,
               HirClassInstanceId activeClass);
  // Recover the installed active state, which is not necessarily the complete
  // allocation during construction or destruction. Requires a live view.
  [[nodiscard]] llvm::Value *activeObject(llvm::IRBuilder<> &ir,
                                          llvm::Value *view,
                                          const SemanticType &viewType);
  [[nodiscard]] VirtualCallPlan planCall(const MirInstruction &instruction);
  [[nodiscard]] LoadedVirtualCall loadCall(llvm::IRBuilder<> &ir,
                                           const MirInstruction &instruction,
                                           const VirtualCallPlan &plan,
                                           llvm::Value *evaluatedReceiver);
  [[nodiscard]] llvm::Value *directReceiver(llvm::IRBuilder<> &ir,
                                            const MirInstruction &instruction,
                                            llvm::Value *evaluatedReceiver);
  // A concrete polymorphic class whose complete object a required body
  // allocates as a unique-owner pointee. Its descriptors carry that complete
  // cleanup; every other descriptor's cleanup entry is null.
  [[nodiscard]] bool dynamicallyOwned(HirClassInstanceId activeClass);
  // Supplies the exact complete-object cleanup published in a dynamically
  // owned class's descriptors. The cleanup owner binds it once per session.
  using CompleteCleanup = std::function<llvm::Function *(HirClassInstanceId)>;
  void bindCompleteCleanup(CompleteCleanup provider);
  // Recover the complete object and its selected cleanup through a live,
  // fully constructed view. Callers own the allocation identity afterwards.
  [[nodiscard]] LoadedCompleteCleanup
  loadCompleteCleanup(llvm::IRBuilder<> &ir, llvm::Value *view,
                      const SemanticType &viewType);

private:
  // Only the owning structural test defines this access shim. Production
  // cannot construct an unbound publisher or substitute a caller-made set.
  friend struct DispatchStructuralTestAccess;
  explicit Dispatch(Session &session);
  void preflightSourceBodies(HirClassInstanceId activeClass) const;
  [[nodiscard]] bool abstractPhase(HirClassInstanceId activeClass);
  [[nodiscard]] llvm::StructType *tableType(std::size_t slots) const;
  struct AdjustmentPlan {
    DispatchSlotPlan selected;
    HirClassInstanceId physicalOwner = 0;
    VirtualAdjustmentAbi abi;
    TypeLayout result;
    std::vector<unsigned> channels;
    bool directResult = false;
  };
  [[nodiscard]] AdjustmentPlan planAdjustment(HirClassInstanceId activeClass,
                                              HirClassInstanceId sourceView,
                                              HirFunctionInstanceId root);
  Session &session;
  const LlvmAdmissionPlan *admission = nullptr;
  std::map<HirClassInstanceId, std::vector<DispatchViewPlan>> views_;
  std::map<HirFunctionInstanceId, std::vector<HirFunctionInstanceId>> targets_;
  std::map<HirClassInstanceId, std::vector<HirFunctionInstanceId>> profiles_;
  using AdjustmentKey = std::tuple<HirClassInstanceId, HirFunctionInstanceId,
                                   HirFunctionInstanceId, std::int64_t>;
  using TableKey =
      std::tuple<HirClassInstanceId, std::vector<unsigned>, unsigned>;
  std::map<AdjustmentKey, llvm::Function *> adjustments_;
  std::map<TableKey, llvm::GlobalVariable *> tables_;
  std::optional<std::set<HirClassInstanceId>> dynamicOwners_;
  CompleteCleanup completeCleanup_;
};

} // namespace lang::native_llvm
