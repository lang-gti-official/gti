#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
struct SemanticType;

// Trace-only census of preparation work: each unit of work records its
// stage, the identity of its inputs and why it ran, with the thread CPU time
// it took. Off unless GTI_PREPARATION_TRACE names a directory; then every
// process appends its records to <dir>/prep-<pid>.jsonl when an analysis
// finishes and at exit. Nothing here changes what the compiler does.
namespace prep {

enum class Reason : std::uint8_t {
  // Decided by the census: the first unit with this stage and identity in
  // this process is First, every later one Repeat.
  Auto,
  First,
  Repeat,
  // A closure lookup missed although the same root was prepared earlier in
  // this analysis with an equal reached closure but another key.
  KeyChanged,
  // The key was recorded earlier in this analysis and evicted since.
  Eviction,
  // An earlier analysis in this process prepared the same root.
  OtherAnalysis,
  // The request had no reusable key at all.
  Ineligible,
  // A known incomplete closure waits for its body needs and is lowered again.
  Retry,
  // A lowering failed and lowers again in another form.
  Fallback,
  Count
};

[[nodiscard]] bool enabled() noexcept;

// GTI_PREPARATION_COMPARE=1 (trace only): each incrementally solved result
// is also solved whole and compared, aborting on a difference. Unlike
// GTI_COMPILER_VALIDATION it runs no other self-check. Comparisons are
// counted in the census when it is enabled, and their total is printed at
// exit.
[[nodiscard]] bool compareIncremental() noexcept;

// Trace-only: records the instructions the whole process retired while it
// was open (all threads; macOS only, zero elsewhere) as the units of stage
// "process-instructions" with this label.
class InstructionScope {
public:
  explicit InstructionScope(std::string label);
  ~InstructionScope();
  InstructionScope(const InstructionScope &) = delete;
  InstructionScope &operator=(const InstructionScope &) = delete;

private:
  std::string label;
  std::uint64_t start = 0;
};
void noteIncrementalComparison(std::string_view what);

// The current analysis, set by the frontend for its outermost invocation.
class AnalysisScope {
public:
  explicit AnalysisScope(std::string_view label);
  ~AnalysisScope();
  AnalysisScope(const AnalysisScope &) = delete;
  AnalysisScope &operator=(const AnalysisScope &) = delete;

private:
  bool active = false;
  std::size_t previousAnalysis = 0;
};
// Process-unique number of the current analysis (0 outside one).
[[nodiscard]] std::size_t currentAnalysis() noexcept;

// What the work on this thread is for: empty for the requested program,
// otherwise "macro:<name>" or "constexpr:<name>". Workers inherit it.
class DomainScope {
public:
  explicit DomainScope(std::string label);
  ~DomainScope();
  DomainScope(const DomainScope &) = delete;
  DomainScope &operator=(const DomainScope &) = delete;

private:
  bool active = false;
  std::string previous;
};
struct ThreadState {
  std::string domain;
  std::size_t analysis = 0;
};
[[nodiscard]] ThreadState captureThread();
// Adopted by a worker for the duration of its task.
class AdoptThread {
public:
  explicit AdoptThread(const ThreadState &state);
  ~AdoptThread();
  AdoptThread(const AdoptThread &) = delete;
  AdoptThread &operator=(const AdoptThread &) = delete;

private:
  bool active = false;
  ThreadState previous;
};

std::string innermostIdentity();

// One timed unit. Time spent in nested scopes on the same thread is
// excluded from this unit's exclusive time.
class Scope {
public:
  Scope(std::string_view stage, std::string identity,
        Reason reason = Reason::Auto);
  ~Scope();
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;
  void identify(std::string identity);
  void because(Reason reason);

private:
  friend struct ScopeAccess;
  friend std::string innermostIdentity();
  bool active = false;
  std::string stage;
  std::string identity;
  Reason reason = Reason::Auto;
  std::uint64_t start = 0;
  std::uint64_t children = 0;
  Scope *parent = nullptr;
};

// Untimed units (their time belongs to the enclosing scope).
void count(std::string_view stage, std::string identity,
           Reason reason = Reason::Auto, std::uint64_t units = 1);

// Append and clear this process's records now.
void flush();

// Stable within one analysis: a type list's structural hash, for identities.
[[nodiscard]] std::uint64_t typesHash(const std::vector<SemanticType> &types);
[[nodiscard]] std::string hex(std::uint64_t value);
[[nodiscard]] inline std::string at(std::string_view path,
                                    std::size_t position) {
  return std::string(path) + ":" + std::to_string(position);
}
// The identity of the innermost timed unit on this thread, or empty.
[[nodiscard]] std::string innermostIdentity();

} // namespace prep
} // namespace lang
