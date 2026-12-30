#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace lang {
namespace driver::compiled_module {
class PackageStagedPrograms;
}
namespace lsp {
class FrontendSnapshotState;
}
class StagedDependencyCache;
struct StagedEffects;
namespace mir_detail {
class VerificationSession;
}

// Disk-backed project storage for authenticated interpreter programs. No
// ordinary cache file is authority for executable staged code.
class StagedMacroStore {
public:
  // Separate ordinary constexpr programs from procedural programs and their
  // retry hints in bounded project stores.
  static constexpr std::string_view constantKeyPrefix = "constexpr:";
  virtual ~StagedMacroStore() = default;
  virtual bool cachesPackageConstants() const { return false; }
  virtual bool containsPackageSource(std::string_view) const { return false; }
  virtual bool containsPackageProgram(std::string_view) const { return false; }
  virtual std::optional<std::string> read(std::string_view key) const = 0;
  virtual void write(std::string_view key, std::string_view program) const = 0;
  virtual void writeRetryHint(std::string_view key,
                              std::string_view hint) const {
    write(key, hint);
  }
};

// Bounded verification facts shared by editor snapshots or project builds.
// Whole-program and interprocedural verification remain separate.
class MirVerificationCache final {
public:
  MirVerificationCache();
  ~MirVerificationCache();
  void setStagedMacroStore(std::shared_ptr<StagedMacroStore> store);
  const StagedMacroStore *stagedMacroStore() const;
  std::shared_ptr<StagedMacroStore> sharedStagedMacroStore() const;
  // Optional, isolated per project build. Editor snapshots and standalone
  // compilations have no authority to reuse a dependency evaluation.
  std::shared_ptr<StagedDependencyCache> stagedDependencies;
  // Each table belongs to one verified package closure, indexed by this
  // invocation's source units. These results cannot answer application calls.
  std::map<std::size_t, std::shared_ptr<StagedDependencyCache>>
      packageExpansions;
  std::size_t packageExpansionHits = 0;
  // Unscoped package records apply to every producer. Source-owned package
  // evidence stays on the supplying units in the source graph.
  std::string packageRecords;
  // A speculative editor query may only consume producer records.
  bool speculative = false;
  // Repeats what preparing a macro producer added here, for a build that
  // restores its saved proof instead. Returns whether the store already held
  // the producer's program, as preparing it would have.
  bool republish(const StagedEffects &effects);
  // The storage kept by this build that StagedEffects depends on. A proof
  // saved by a build that kept less cannot answer for one that keeps more.
  [[nodiscard]] std::string
  effectsProfile(std::string_view entry,
                 bool sourcePackageProfile = false) const;
  void recordStagedMacroReplay();
  void recordStagedConstantReplay();
  std::size_t restoredStagedConstantPrograms() const;
  std::size_t restoredStagedMacroPrograms() const;
  // Exact, bounded input keys of completed expression-boundary checks. A
  // restored row answers this one structural query only.
  std::string boundarySnapshot() const;
  void restoreBoundarySnapshot(std::string_view);
  std::size_t restoredBoundaryHits() const;
  std::size_t reusedLowerings() const;
  // Opts this invocation into cross-build structural verification receipts.
  // The caller authenticates the producing compiler, configuration and bytes
  // before restoring them. Empty input starts a fresh set. Pass
  // authenticatedBoundaries only for boundary rows covered by the same
  // authenticated producer. Restore snapshots before starting verification.
  void restoreVerifiedFunctionSnapshot(std::string_view authenticated,
                                       bool authenticatedBoundaries = false);
  // Add authenticated dependency results without replacing the application's
  // receipts or changing the trust of its expression-boundary cache.
  void importVerifiedFunctionSnapshot(std::string_view authenticated);
  [[nodiscard]] std::string verifiedFunctionSnapshot() const;
  [[nodiscard]] std::size_t restoredFunctionHits() const;
  [[nodiscard]] std::size_t restoredProceduralBodyHits() const;
  [[nodiscard]] std::size_t restoredFunctionLoanHits() const;
  // Bodies whose structure was verified in full, not answered by a receipt.
  [[nodiscard]] std::size_t bodyStructureChecks() const;

private:
  friend class mir_detail::VerificationSession;
  friend class LoweringReuse;
  friend class lsp::FrontendSnapshotState;
  friend class SemanticVisitor;
  friend class driver::compiled_module::PackageStagedPrograms;
  // Command-local output of source compilation. Only the private driver
  // can attach it. Never populated from a package or staged-MIR store.
  std::shared_ptr<StagedMacroStore> commandProducers;
  bool sourcePackage = false;
  // Process-private verified records only. This is never the public staged
  // MIR store, whose contents are inputs to verification, not its authority.
  std::shared_ptr<StagedMacroStore> editorProducers;
  std::unique_ptr<class LoweringStore> lowerings;
  struct Storage;
  std::unique_ptr<Storage> storage;
};
} // namespace lang
