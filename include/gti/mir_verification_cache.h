#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace lang {
namespace mir_detail {
class VerificationSession;
}

// Bounded verification facts shared by editor snapshots or project builds.
// Whole-program and interprocedural verification remain separate.
class MirVerificationCache final {
public:
  MirVerificationCache();
  ~MirVerificationCache();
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
  [[nodiscard]] std::string verifiedFunctionSnapshot() const;
  [[nodiscard]] std::size_t restoredFunctionHits() const;
  [[nodiscard]] std::size_t restoredProceduralBodyHits() const;
  [[nodiscard]] std::size_t restoredFunctionLoanHits() const;

private:
  friend class mir_detail::VerificationSession;
  struct Storage;
  std::unique_ptr<Storage> storage;
};
} // namespace lang
