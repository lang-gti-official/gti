#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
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
  // One staged program and the facts its preparation checked. How much of that
  // a build adds depends on what the build already holds, so keep apart what
  // a build that restores the stored program would check.
  struct Program {
    std::string key, bytes; // Both empty when the build keeps no programs.
    // How often it was prepared, not counting a resident closure's use.
    std::size_t prepared = 0;
    // A closure prepared at a shallower nesting depth has not established
    // that this use fits the remaining call stack.
    std::size_t depth = 0;
    // The macro's own program, whose reused bodies a build reports.
    bool macro = false;
    // Whether restoring the stored program verifies it.
    bool verified = true;
    // Each with whether the check of the finished program used it.
    std::map<std::string, bool, std::less<>> receipts;
    // A boundary check of a body, named by the body's receipt if it has one.
    // A build that holds the receipt does not make the check. The table of
    // checks is bounded, so a later one can take the place of an earlier one.
    struct Check {
      std::size_t order = 0;
      bool finished = false;
    };
    using Boundary = std::pair<std::string, std::vector<std::size_t>>;
    std::map<Boundary, Check> boundaries;
    std::size_t checks = 0;

    void check(std::string body, std::vector<std::size_t> boundary,
               bool finished);
    std::vector<std::pair<Boundary, bool>> ordered() const;
    void merge(const Program &other);
  };
  // The key of the closure's own program. Empty when the build keeps none.
  std::string program;
  // In the order they were prepared: a bounded store admits the first ones.
  std::vector<Program> programs;
  // The nested results and closures it left resident in the request, by a
  // process-independent identity. Where a build that staged the producer
  // reuses one of them, it publishes nothing for the evaluation.
  struct Resident {
    std::size_t depth = 0;
    // As for a closure: stale once one of them is complete.
    std::vector<std::size_t> pendingCallees;
    // Whether a closure requires the native object layout. A later lowering
    // of it also inherits the requirement of the caller at that point.
    bool native = false;
  };
  std::map<std::string, Resident, std::less<>> residents;
  // False when it uses a closure whose own effects are unknown, because the
  // closure stood in for one a restored producer left. No proof is saved.
  bool complete = true;

  void keep(Program program);
  // A closure that uses another one adds the other's effects to its own, also
  // when the other one is already resident and prepares nothing now.
  void merge(const StagedEffects &nested, bool resident);
  void reside(const std::string &identity, Resident resident);
  std::size_t retainedBytes() const;
};

} // namespace lang
