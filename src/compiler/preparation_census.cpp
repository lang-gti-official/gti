#include "gti/preparation_census.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cxxabi.h>
#include <execinfo.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/resource.h>
#endif

namespace lang::prep {
namespace {

const char *directory() {
  static const char *value = [] {
    const char *configured = std::getenv("GTI_PREPARATION_TRACE");
    return configured && *configured ? configured : nullptr;
  }();
  return value;
}

std::uint64_t threadCpu() {
  timespec now{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
  return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(now.tv_nsec);
}

struct Totals {
  std::size_t units = 0;
  std::uint64_t inclusive = 0;
  std::uint64_t exclusive = 0;
};
using Key = std::tuple<std::size_t, std::string, std::string, std::string,
                       std::uint8_t>;

struct Census {
  std::mutex mutex;
  std::map<Key, Totals> rows;
  std::set<std::pair<std::string, std::string>> seen;
  std::map<std::size_t, std::string> analyses;
  std::size_t flushedAnalyses = 0;
  ~Census() { write(); }
  void write() {
    const char *root = directory();
    if (!root)
      return;
    std::lock_guard lock(mutex);
    if (rows.empty() && analyses.empty())
      return;
    const std::string path = std::string(root) + "/prep-" +
                             std::to_string(static_cast<long>(getpid())) +
                             ".jsonl";
    FILE *file = std::fopen(path.c_str(), "a");
    if (!file)
      return;
    const auto quote = [](const std::string &text) {
      std::string out = "\"";
      for (const char c : text) {
        if (c == '"' || c == '\\') {
          out += '\\';
          out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
          out += buffer;
        } else {
          out += c;
        }
      }
      return out + "\"";
    };
    for (const auto &[id, label] : analyses)
      std::fprintf(file, "{\"analysis\":%zu,\"label\":%s}\n", id,
                   quote(label).c_str());
    analyses.clear();
    static constexpr const char *names[] = {
        "auto",           "first",      "repeat", "key-changed", "eviction",
        "other-analysis", "ineligible", "retry",  "fallback"};
    for (const auto &[key, totals] : rows) {
      const auto &[analysis, domain, stage, identity, reason] = key;
      std::fprintf(file,
                   "{\"a\":%zu,\"d\":%s,\"s\":%s,\"i\":%s,\"r\":\"%s\","
                   "\"n\":%zu,\"incl\":%llu,\"excl\":%llu}\n",
                   analysis, quote(domain).c_str(), quote(stage).c_str(),
                   quote(identity).c_str(), names[reason], totals.units,
                   static_cast<unsigned long long>(totals.inclusive),
                   static_cast<unsigned long long>(totals.exclusive));
    }
    rows.clear();
    std::fclose(file);
  }
};

Census &census() {
  static Census instance;
  return instance;
}

std::atomic<std::size_t> nextAnalysis{0};
thread_local ThreadState thread;
thread_local std::size_t analysisDepth = 0;
thread_local Scope *innermost = nullptr;

Reason resolve(Census &c, std::string_view stage, const std::string &identity,
               Reason reason) {
  const bool fresh = c.seen.emplace(std::string(stage), identity).second;
  if (reason != Reason::Auto)
    return reason;
  return fresh ? Reason::First : Reason::Repeat;
}

void record(std::string_view stage, const std::string &identity, Reason reason,
            std::uint64_t inclusive, std::uint64_t exclusive,
            std::uint64_t units = 1) {
  auto &c = census();
  std::lock_guard lock(c.mutex);
  const auto resolved = resolve(c, stage, identity, reason);
  auto &row = c.rows[{thread.analysis, thread.domain, std::string(stage),
                      identity, static_cast<std::uint8_t>(resolved)}];
  row.units += units;
  row.inclusive += inclusive;
  row.exclusive += exclusive;
}

} // namespace

struct ScopeAccess {};

bool enabled() noexcept { return directory() != nullptr; }

bool compareIncremental() noexcept {
  static const bool on = [] {
    const char *value = std::getenv("GTI_PREPARATION_COMPARE");
    return value != nullptr && *value != '\0' && *value != '0';
  }();
  return on;
}

namespace {
std::uint64_t processInstructions() {
#if defined(__APPLE__)
  rusage_info_v4 info{};
  if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4,
                      reinterpret_cast<rusage_info_t *>(&info)) == 0)
    return info.ri_instructions;
#endif
  return 0;
}
} // namespace

InstructionScope::InstructionScope(std::string label)
    : label(std::move(label)), start(enabled() ? processInstructions() : 0) {}

InstructionScope::~InstructionScope() {
  if (enabled())
    count("process-instructions", label, Reason::Auto,
          processInstructions() - start);
}

void noteIncrementalComparison(std::string_view what) {
  static std::atomic<std::uint64_t> compared{0};
  // With the census on, its record carries the count; stderr stays clean.
  if (compared.fetch_add(1, std::memory_order_relaxed) == 0 && !enabled())
    std::atexit([] {
      std::fprintf(stderr,
                   "gti preparation compare: %llu incremental solves equal "
                   "their whole solves\n",
                   static_cast<unsigned long long>(compared.load()));
    });
  count("incremental-compare", std::string(what));
}

AnalysisScope::AnalysisScope(std::string_view label) {
  if (!enabled() || analysisDepth++ != 0)
    return;
  active = true;
  previousAnalysis = thread.analysis;
  thread.analysis = ++nextAnalysis;
  // Name the driver steps that started this analysis.
  std::string callers;
  void *frames[24];
  const int depth = backtrace(frames, 24);
  if (char **symbols = backtrace_symbols(frames, depth)) {
    for (int i = 2; i < depth; ++i) {
      std::string line = symbols[i];
      const auto start = line.find(" _Z");
      if (start == std::string::npos)
        continue;
      auto name = line.substr(start + 1, line.find(' ', start + 1) - start - 1);
      int status = 0;
      if (char *demangled =
              abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status)) {
        name = demangled;
        std::free(demangled);
      }
      name = name.substr(0, name.find('('));
      if (name.find("lang::") != std::string::npos ||
          name.find("main") != std::string::npos)
        callers += " < " + name;
    }
    std::free(symbols);
  }
  auto &c = census();
  std::lock_guard lock(c.mutex);
  c.analyses[thread.analysis] = std::string(label) + callers;
}

AnalysisScope::~AnalysisScope() {
  if (!enabled())
    return;
  --analysisDepth;
  if (!active)
    return;
  thread.analysis = previousAnalysis;
  flush();
}

std::size_t currentAnalysis() noexcept { return thread.analysis; }

DomainScope::DomainScope(std::string label) {
  if (!enabled())
    return;
  active = true;
  previous = std::move(thread.domain);
  thread.domain = std::move(label);
}

DomainScope::~DomainScope() {
  if (active)
    thread.domain = std::move(previous);
}

ThreadState captureThread() { return thread; }

AdoptThread::AdoptThread(const ThreadState &state) {
  if (!enabled())
    return;
  active = true;
  previous = thread;
  thread = state;
}

AdoptThread::~AdoptThread() {
  if (active)
    thread = std::move(previous);
}

Scope::Scope(std::string_view name, std::string id, Reason why) {
  if (!enabled())
    return;
  active = true;
  stage = std::string(name);
  identity = std::move(id);
  reason = why;
  parent = innermost;
  innermost = this;
  start = threadCpu();
}

Scope::~Scope() {
  if (!active)
    return;
  const auto inclusive = threadCpu() - start;
  innermost = parent;
  if (parent)
    parent->children += inclusive;
  record(stage, identity, reason, inclusive,
         inclusive > children ? inclusive - children : 0);
}

void Scope::identify(std::string id) {
  if (active)
    identity = std::move(id);
}

void Scope::because(Reason why) {
  if (active)
    reason = why;
}

void count(std::string_view stage, std::string identity, Reason reason,
           std::uint64_t units) {
  if (!enabled() || units == 0)
    return;
  record(stage, identity, reason, 0, 0, units);
}

std::string innermostIdentity() {
  return innermost ? innermost->identity : std::string();
}

void flush() {
  if (enabled())
    census().write();
}

std::string hex(std::uint64_t value) {
  char buffer[24];
  std::snprintf(buffer, sizeof buffer, "%016llx",
                static_cast<unsigned long long>(value));
  return buffer;
}

} // namespace lang::prep
