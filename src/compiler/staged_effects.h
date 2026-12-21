#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

// What preparing a staged closure adds to the caches this build may publish,
// nested closures included. A package library, for one, carries the staged
// programs and the verification receipts. A saved macro proof keeps these
// effects, so a build that restores the proof publishes what a build that
// stages the producer publishes (MirVerificationCache::republish). Recorded
// whether the preparation added the fact or found it already present: which
// of the two happened depends on what the build did before.
struct StagedEffects {
  struct Program {
    std::string key, bytes;
    // How often it was prepared, not counting a resident closure's use.
    std::size_t prepared = 0;
  };
  // The key of the closure's own program. Empty when the build keeps none.
  std::string program;
  // In the order they were stored: a bounded store admits the first ones.
  std::vector<Program> programs;
  // Each with whether the macro's own program used it first, which a build
  // reports, or a constant evaluated for it.
  std::map<std::string, bool, std::less<>> receipts;
  // Boundary checks by when they were last made: the table is bounded, and a
  // later row takes the place of an earlier one.
  std::map<std::vector<std::size_t>, std::size_t> boundaries;
  std::size_t checks = 0;
  // The nested results and closures it left resident in the request, by a
  // process-independent identity. Where a build that staged the producer
  // reuses one of them, it publishes nothing for the evaluation.
  struct Resident {
    std::size_t depth = 0;
    // As for a closure: stale once one of them is complete.
    std::vector<std::size_t> pendingCallees;
  };
  std::map<std::string, Resident, std::less<>> residents;
  // False when it uses a closure whose own effects are unknown, because the
  // closure stood in for one a restored producer left. No proof is saved.
  bool complete = true;

  void check(const std::vector<std::size_t> &boundary) {
    boundaries[boundary] = ++checks;
  }
  std::vector<std::vector<std::size_t>> orderedBoundaries() const;
  void keep(std::string_view key, std::string_view bytes);
  // A closure that uses another one adds the other's effects to its own, also
  // when the other one is already resident and prepares nothing now.
  void merge(const StagedEffects &nested, bool resident);
  void reside(const std::string &identity, Resident resident);
  std::size_t retainedBytes() const;
};

} // namespace lang
