#pragma once

#include <array>
#include <atomic>
#include <chrono>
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
  // Fresh staging attempts include failures and retries. Count only an
  // admitted program as prepared. A replay skips the evaluator.
  PreparationAttempt,
  Prepared,
  MemoryHits,
  ProofHits,
  ProofNanoseconds,
  NativePlans,
  NativeImages,
  PlanNanoseconds,
  ImageNanoseconds,
  Execution,
  Replay,
  PrepareNanoseconds,
  ExecuteNanoseconds,
  ReplayNanoseconds,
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

enum class WorkCategory : std::size_t { Application, Macro, Constant, Count };

struct WorkBreakdown {
  std::array<WorkCensus, static_cast<std::size_t>(WorkCategory::Count)>
      byCategory;

  [[nodiscard]] const WorkCensus &operator[](WorkCategory category) const {
    return byCategory[static_cast<std::size_t>(category)];
  }
};

namespace work_census_detail {
inline WorkBreakdown counters;
inline thread_local bool uncounted = false;
} // namespace work_census_detail

// A request sees only its own work, even with concurrent LSP snapshots.
// Independent MIR workers borrow the same destination until their join.
struct WorkContext {
  WorkBreakdown *request = nullptr;
  WorkCategory category = WorkCategory::Application;
};

class WorkContextScope {
public:
  explicit WorkContextScope(WorkContext context) : before(current) {
    current = context;
  }
  ~WorkContextScope() { current = before; }
  WorkContextScope(const WorkContextScope &) = delete;
  WorkContextScope &operator=(const WorkContextScope &) = delete;
  [[nodiscard]] static WorkContext capture() noexcept { return current; }

private:
  static inline thread_local WorkContext current;
  WorkContext before;
};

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
inline void countWork(WorkKind kind, std::size_t amount = 1) noexcept {
  if (work_census_detail::uncounted)
    return;
  const auto context = WorkContextScope::capture();
  const auto add = [=](WorkBreakdown &counters) {
    auto &work =
        counters.byCategory[static_cast<std::size_t>(context.category)];
    std::atomic_ref(work.counts[static_cast<std::size_t>(kind)])
        .fetch_add(amount, std::memory_order_relaxed);
  };
  add(work_census_detail::counters);
  if (context.request)
    add(*context.request);
}

[[nodiscard]] inline WorkBreakdown workBreakdown() noexcept {
  WorkBreakdown result;
  for (std::size_t i = 0; i < result.byCategory.size(); ++i) {
    auto &out = result.byCategory[i].counts;
    auto &in = work_census_detail::counters.byCategory[i].counts;
    for (std::size_t j = 0; j < out.size(); ++j)
      out[j] = std::atomic_ref(in[j]).load(std::memory_order_relaxed);
  }
  return result;
}

[[nodiscard]] inline WorkCensus workCensus() noexcept {
  WorkCensus result;
  for (const auto &work : workBreakdown().byCategory)
    for (std::size_t i = 0; i < result.counts.size(); ++i)
      result.counts[i] += work.counts[i];
  return result;
}

enum class StagedWorkPhase { Prepare, Probe, Plan, Image, Execute, Replay };

// A macro can stage a constant or another macro while preparing. Attribute
// counts to the innermost program and exclude child intervals from its
// parent's elapsed time. The scope stays on the requesting thread; its
// workers inherit attribution, never a pointer to the timer. Keep elapsed
// intervals rather than pointers to parent frames, since a recovered
// frontend crash can abandon the entire stack.
class StagedWorkScope {
  using Clock = std::chrono::steady_clock;

public:
  explicit StagedWorkScope(bool macro,
                           StagedWorkPhase phase = StagedWorkPhase::Prepare)
      : context({WorkContextScope::capture().request,
                 macro ? WorkCategory::Macro : WorkCategory::Constant}),
        phase(phase) {}
  StagedWorkScope(const StagedWorkScope &) = delete;
  StagedWorkScope &operator=(const StagedWorkScope &) = delete;

  void prepared() const { countWork(WorkKind::Prepared); }
  void replayed() { phase = StagedWorkPhase::Replay; }

  ~StagedWorkScope() {
    const auto elapsed = Clock::now() - start;
    const auto nested = completed - before;
    completed = before + elapsed;
    const auto ns = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed - nested)
            .count());
    switch (phase) {
    case StagedWorkPhase::Prepare:
      countWork(WorkKind::PreparationAttempt);
      countWork(WorkKind::PrepareNanoseconds, ns);
      break;
    case StagedWorkPhase::Probe:
      countWork(WorkKind::ProofNanoseconds, ns);
      break;
    case StagedWorkPhase::Plan:
      countWork(WorkKind::NativePlans);
      countWork(WorkKind::PlanNanoseconds, ns);
      break;
    case StagedWorkPhase::Image:
      countWork(WorkKind::NativeImages);
      countWork(WorkKind::ImageNanoseconds, ns);
      break;
    case StagedWorkPhase::Execute:
      countWork(WorkKind::Execution);
      countWork(WorkKind::ExecuteNanoseconds, ns);
      break;
    case StagedWorkPhase::Replay:
      countWork(WorkKind::Replay);
      countWork(WorkKind::ReplayNanoseconds, ns);
      break;
    }
  }

private:
  // On exit, replace the sum of child intervals with this entire interval
  // so a grandchild is subtracted exactly once.
  static inline thread_local Clock::duration completed{};
  WorkContextScope context;
  StagedWorkPhase phase;
  Clock::duration before = completed;
  Clock::time_point start = Clock::now();
};

} // namespace lang
