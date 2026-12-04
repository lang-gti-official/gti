#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace lang {
namespace mir_detail {
class VerificationSession;
}

// Bounded storage for structural queries shared by editor snapshots. Entries
// own only integer graph identities and facts. They cannot certify a program.
class MirVerificationCache final {
public:
  MirVerificationCache();
  ~MirVerificationCache();
  // Exact, bounded input keys of completed expression-boundary checks. A
  // restored row answers this one structural query only.
  std::string boundarySnapshot() const;
  void restoreBoundarySnapshot(std::string_view);
  std::size_t restoredBoundaryHits() const;
  std::string livenessSnapshot() const;
  void restoreLivenessSnapshot(std::string_view);
  std::size_t restoredLivenessHits() const;
  std::size_t reusedLowerings() const;

private:
  friend class mir_detail::VerificationSession;
  struct Storage;
  std::unique_ptr<Storage> storage;
};
} // namespace lang
