#pragma once

#include "gti/mir_verifier.h"

#include <functional>
#include <optional>
#include <set>
#include <span>
#include <unordered_set>
#include <vector>

namespace lang {
namespace mir_detail {
class NativeBorrowVerification;
}

// Private verifier input, independently derived from executable MIR. These are
// same-thread ambient accesses, not accesses through a caller's staged
// reference operands, and not a raw-pointer validity or native retention
// contract.
struct MirPersistentStorageAccess {
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  SymbolId symbol = 0;
  std::vector<MirPlaceProjection> projections;
  AccessMode access = AccessMode::ReadOnly;
  bool destructiveTransfer = false;

  friend bool operator==(const MirPersistentStorageAccess &,
                         const MirPersistentStorageAccess &) = default;
};

// Summary rows have no body-local sites or dynamic index identities.
struct MirStorageSummary {
  std::vector<MirPersistentStorageAccess> accesses;
  bool unknown = true;
  bool requiresClassInventory = false;
  // An effectful invocation can be skipped when a thread-local slot is
  // already initialized. The flat access list does not describe that guard.
  bool conditionalEffects = false;
  // Of the storage that a call through a pointer can access, the accesses of an
  // application's record say only this. The next build can have other targets.
  bool callsThroughPointer = false;
  // Likewise the thread-local storage that it may be the first to use.
  std::set<SymbolId> initializes;
  // Consumer callback targets must be known to verify an internal loan.
  bool requiresSourceForCallbackStorage = false;
};

// Summaries by instance position within each kind of body. With `wanted`,
// requiresClassInventory is decided only for those bodies and what they reach;
// every other row says it requires the inventory.
struct MirStorageSummaries {
  std::vector<MirStorageSummary> functions, constructors, destructors, lambdas;
  // Of what initializes thread-local storage.
  std::map<SymbolId, MirStorageSummary> threadLocals;
};
[[nodiscard]] MirStorageSummaries
packageStorageSummaries(const MirProgram &program,
                        const std::vector<MirBodyAddress> *wanted = nullptr);
// Native entries survive into programs with a different callback inventory.
[[nodiscard]] MirStorageSummaries
nativePackageStorageSummaries(const MirProgram &program);
[[nodiscard]] std::vector<MirStorageSummary> functionStorageSummaries(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native = nullptr);

using MirPersistentStorageEffectQuery =
    std::function<std::vector<MirPersistentStorageAccess>(
        MirBlockId, MirInstructionId, std::span<const SymbolId> ready)>;

// Reuses the body verifier's canonical-place and exact CFG loan-flow engine.
// A collector observes checked direct accesses; hidden accesses are checked at
// their invocation's existing loan state. Neither argument grants authority.
[[nodiscard]] MirVerificationResult verifyMirPersistentStorageLoanFlow(
    const MirBody &body, std::size_t owner,
    std::span<const MirPersistentStorageAccess> hidden,
    std::vector<MirPersistentStorageAccess> *direct = nullptr,
    const MirPersistentStorageEffectQuery *query = nullptr,
    std::span<const SymbolId> persistent = {},
    const MirProgram *program = nullptr, MirCarrierAnalysis *analysis = nullptr,
    const mir_detail::NativeBorrowVerification *native = nullptr);

[[nodiscard]] MirVerificationResult verifyMirPersistentStorageEffects(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native = nullptr);

// Project only closed source-call graphs which cannot access ambient storage.
[[nodiscard]] std::unordered_set<HirFunctionInstanceId>
functionsWithoutAmbientStorage(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native = nullptr);

} // namespace lang
