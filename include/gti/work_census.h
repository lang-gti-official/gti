#pragma once

#include <array>
#include <atomic>
#include <cstddef>

namespace lang {

// Counts of per-body compiler work done by this process, in every frontend
// it ran: the requested program, staged constant and macro programs, and
// isolated body checks. A rebuild after an edit should do work in proportion
// to what the edit can affect, so these counts are the measure a reuse
// mechanism is judged by. A count rises when the work runs, whether or not a
// later step reuses its result.
enum class WorkKind : std::size_t {
  // Function bodies analysed by semantics, including instance bodies.
  SemanticFunctionBody,
  // Concrete analyses of a generic function or a member of a generic class.
  SemanticFunctionInstance,
  // Function instances HIR lowering processed.
  HirFunction,
  // Whole-program MIR lowering passes, staged programs included.
  MirProgramRound,
  // Function, constructor, destructor, lambda and initializer bodies lowered
  // to MIR. A body lowered in three rounds counts three times.
  MirBody,
  // MIR bodies given to the body verifier, including those it answered from
  // a stored receipt: the body was still built to ask.
  MirBodyVerification,
  // MIR bodies emitted as LLVM functions.
  LlvmBody,
  InstanceEffectRequests,
  InstanceProviderRequests,
  InstanceUniqueRequests,
  InstanceRepeatedRequests,
  InstanceUntrackedRequests,
  InstanceUnavailable,
  InstanceIneligible,
  InstanceCold,
  InstanceRejected,
  InstanceLocalHits,
  InstanceSessionHits,
  InstanceDemandFallbacks,
  Count
};

// Key tracking costs memory. Only verbose commands and trace clients opt in.
inline std::atomic<bool> traceInstanceWork{false};

struct WorkCensus {
  std::array<std::size_t, static_cast<std::size_t>(WorkKind::Count)> counts{};

  [[nodiscard]] std::size_t operator[](WorkKind kind) const {
    return counts[static_cast<std::size_t>(kind)];
  }
};

namespace work_census_detail {
inline std::array<std::atomic<std::size_t>,
                  static_cast<std::size_t>(WorkKind::Count)>
    counters{};
inline thread_local bool uncounted = false;
} // namespace work_census_detail

// While alive, nothing that this thread does is counted: work for a check that
// must leave the statistics of a build as they are. Workers take it over.
class UncountedWork {
public:
  explicit UncountedWork(bool uncounted = true)
      : before(work_census_detail::uncounted) {
    work_census_detail::uncounted = uncounted;
  }
  ~UncountedWork() { work_census_detail::uncounted = before; }
  UncountedWork(const UncountedWork &) = delete;
  UncountedWork &operator=(const UncountedWork &) = delete;
  [[nodiscard]] static bool active() { return work_census_detail::uncounted; }

private:
  bool before;
};

// Safe from any worker thread. Readers take their snapshot after the work
// they report has joined.
inline void countWork(WorkKind kind) noexcept {
  if (work_census_detail::uncounted)
    return;
  work_census_detail::counters[static_cast<std::size_t>(kind)].fetch_add(
      1, std::memory_order_relaxed);
}

[[nodiscard]] inline WorkCensus workCensus() noexcept {
  WorkCensus result;
  for (std::size_t i = 0; i < result.counts.size(); ++i)
    result.counts[i] =
        work_census_detail::counters[i].load(std::memory_order_relaxed);
  return result;
}

} // namespace lang
