#pragma once

#include "gti/llvm_backend.h"
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/ValueHandle.h>
#include <optional>
#include <utility>
#include <vector>

namespace lang::native_llvm {
class Session;

// Invocation-local ownership of audited generated lowering, not an LLVM
// effect inference pass. Only Session's actual ABI/storage factories can mint
// the distinct channel/artifact references. No LLVM name or pointer type does.
class GeneratedAbiTracker {
  friend class Session;
  struct FailureChannelRef {
    llvm::WeakVH value;
    llvm::WeakVH owner;
  };
  struct FailureArtifactRef {
    llvm::WeakVH value;
    llvm::WeakVH owner;
  };
  struct Invocation {
    llvm::WeakVH call;
    FailureChannelRef channel;
    FailureArtifactRef artifact;
  };
  struct Operation {
    llvm::WeakVH function;
    bool valid = true;
    bool sealed = false;
    llvm::DenseMap<const llvm::Value *, Invocation> invocations;
  };
  llvm::DenseMap<const llvm::Value *, FailureChannelRef> channels_;
  llvm::DenseMap<const llvm::Value *, FailureArtifactRef> artifacts_;
  llvm::DenseMap<const llvm::Value *, Operation> operations_;
  bool needsMemoryServices_ = false;

  void channel(llvm::Value &value, llvm::Function &owner) {
    channels_.try_emplace(&value, FailureChannelRef{&value, &owner});
  }
  void artifact(llvm::Value &value, llvm::Function *owner = nullptr) {
    artifacts_.try_emplace(&value, FailureArtifactRef{&value, owner});
  }
  // Called only at the end of Failures::originator's audited real emitter.
  // Both aggregate and inline-memory representations implement this operation.
  void originator(llvm::Function &function) {
    needsMemoryServices_ = true;
    const auto [at, inserted] = operations_.try_emplace(&function);
    if (!inserted) {
      at->second.valid = false;
      return;
    }
    at->second.function = &function;
  }
  void invocation(llvm::CallInst &call) {
    auto *callee = call.getCalledFunction();
    const auto found = operations_.find(callee);
    if (found == operations_.end() || found->second.function != callee)
      return;
    auto &operation = found->second;
    if (call.arg_size() != 5 || operation.sealed) {
      operation.valid = false;
      return;
    }
    const auto channel = channels_.find(call.getArgOperand(0));
    const auto artifact = artifacts_.find(call.getArgOperand(4));
    if (channel == channels_.end() || artifact == artifacts_.end() ||
        channel->second.value != call.getArgOperand(0) ||
        channel->second.owner != call.getFunction() ||
        artifact->second.value != call.getArgOperand(4) ||
        (artifact->second.owner &&
         artifact->second.owner != call.getFunction()) ||
        artifacts_.contains(call.getArgOperand(0)) ||
        channels_.contains(call.getArgOperand(4))) {
      operation.valid = false;
      return;
    }
    operation.invocations.try_emplace(
        &call, Invocation{&call, channel->second, artifact->second});
  }

public:
  // Seal before the trusted LLVM transforms. Every actual generated call must
  // come from the real emitter with the correct typed channel/artifact and an
  // independently recorded source/entry owner. Unexpected users stay unknown.
  void seal(llvm::function_ref<bool(const llvm::Function &)> knownOwner) {
    for (auto &[key, operation] : operations_) {
      const auto *function = llvm::dyn_cast_or_null<llvm::Function>(
          static_cast<llvm::Value *>(operation.function));
      if (!function || !operation.valid || operation.sealed)
        continue;
      // Before trusted partitioning can externalize a private definition, its
      // complete caller set must be confined to this generated module.
      if (!function->hasLocalLinkage()) {
        operation.valid = false;
        continue;
      }
      for (const auto &use : function->uses()) {
        const auto *call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
        if (!call || call->getCalledFunction() != function ||
            &use != &call->getCalledOperandUse() || call->hasOperandBundles() ||
            call->getCallingConv() != function->getCallingConv() ||
            call->arg_size() != 5 || !knownOwner(*call->getFunction())) {
          operation.valid = false;
          break;
        }
        const auto at = operation.invocations.find(call);
        if (at == operation.invocations.end() || at->second.call != call ||
            at->second.channel.value != call->getArgOperand(0) ||
            at->second.channel.owner != call->getFunction() ||
            at->second.artifact.value != call->getArgOperand(4) ||
            (at->second.artifact.owner &&
             at->second.artifact.owner != call->getFunction())) {
          operation.valid = false;
          break;
        }
      }
      operation.sealed = operation.valid;
    }
  }
  std::optional<LlvmGeneratedAbiOperation>
  owner(const llvm::Function &function) const {
    const auto found = operations_.find(&function);
    if (found == operations_.end() || found->second.function != &function ||
        !found->second.valid || !found->second.sealed)
      return std::nullopt;
    return LlvmGeneratedAbiOperation::FailureOriginatorV1;
  }
  using Handles =
      std::vector<std::pair<LlvmGeneratedAbiOperation, llvm::WeakVH>>;
  Handles handles() const {
    Handles result;
    for (const auto &[key, operation] : operations_)
      if (operation.function && operation.valid && operation.sealed)
        result.emplace_back(LlvmGeneratedAbiOperation::FailureOriginatorV1,
                            operation.function);
    return result;
  }
  std::vector<LlvmNativeRequirementKind> requirements() const {
    if (!needsMemoryServices_)
      return {};
    return {LlvmNativeRequirementKind::GeneratedAbiMemoryServices};
  }
};
} // namespace lang::native_llvm
