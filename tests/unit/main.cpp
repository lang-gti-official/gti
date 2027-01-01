// gti_unit_tests: runs the GTI_UNIT_TEST cases linked from tests/unit, each
// in its own child process so that exits, aborts, crashes, signal handlers
// and environment changes stay inside one case. See unit_test.h.

#include "../../src/driver/procedural_worker.h"
#include "../macro_store_namespace.h"
#include "../stable_hash.h"
#include "unit_test.h"

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char *caseEnvironment = "GTI_UNIT_TEST_CASE";
constexpr int skipStatus = 77;

struct Case {
  std::string name;
  std::string file;
  gti_unit::CaseFunction function;
  bool ownEngine;
};

std::vector<Case> &registry() {
  static std::vector<Case> cases;
  return cases;
}

const Case *findCase(std::string_view name) {
  for (const Case &entry : registry())
    if (entry.name == name)
      return &entry;
  return nullptr;
}

// The engine a case runs macros on: gti's own choice, made as gti makes it.
int run(const Case &entry, int argc, char **argv) {
  if (!entry.ownEngine)
    if (auto status = lang::driver::worker::configure(1, argv))
      return *status;
  return entry.function(argc, argv);
}

std::string displayFile(const std::string &file) {
  const std::string_view marker = "tests/unit/";
  const std::size_t at = file.rfind(marker);
  return at == std::string::npos ? file : file.substr(at);
}

void usage(std::ostream &out) {
  out << "usage: gti_unit_tests [--list] [--test NAME]... [--timeout SECONDS]\n"
         "                      [--shard I/N] [--jobs N | --no-fork]\n"
         "                      [--test NAME -- ARGS...]\n"
         "Runs every unit case, or the named ones, each in a child process.\n"
         "A case returns 0 to pass and 77 to skip.\n"
         "--shard takes part I of N, by a stable hash of the name. --list "
         "shows it.\n";
}

// Part `index` of `count`, as gti-test counts them: from 1.
struct Shard {
  std::size_t index = 1, count = 1;
};

std::optional<Shard> parseShard(std::string_view text) {
  Shard shard;
  const char *const end = text.data() + text.size();
  const auto index = std::from_chars(text.data(), end, shard.index);
  if (index.ec != std::errc{} || index.ptr == end || *index.ptr != '/')
    return std::nullopt;
  const auto count = std::from_chars(index.ptr + 1, end, shard.count);
  if (count.ec != std::errc{} || count.ptr != end || shard.index == 0 ||
      shard.index > shard.count)
    return std::nullopt;
  return shard;
}

double timeScale() {
  const char *value = std::getenv("GTI_TEST_TIME_SCALE");
  if (value == nullptr || *value == '\0')
    return 1.0;
  const double scale = std::strtod(value, nullptr);
  return scale > 0 ? scale : 1.0;
}

struct Outcome {
  enum class Kind { Pass, Skip, Fail } kind = Kind::Fail;
  std::string reason;
  std::string output;
  double seconds = 0;
};

[[noreturn]] void runChild(const Case &entry, std::vector<char *> &arguments,
                           int output) {
  setpgid(0, 0);
  dup2(output, STDOUT_FILENO);
  dup2(output, STDERR_FILENO);
  close(output);
  setenv(caseEnvironment, entry.name.c_str(), 1);
  const int status =
      run(entry, static_cast<int>(arguments.size()) - 1, arguments.data());
  std::fflush(nullptr);
  std::cout.flush();
  std::cerr.flush();
  std::exit(status);
}

using Clock = std::chrono::steady_clock;

struct Running {
  const Case *entry;
  Clock::time_point start;
  pid_t child;
  int channel;
  Outcome outcome;
};

// Keep the parent single threaded. Children still fork from a clean registry,
// before any case has installed a macro engine or changed process state.
void startCase(std::vector<Running> &active, const Case &entry,
               std::vector<char *> &arguments) {
  int channel[2];
  if (pipe(channel) != 0) {
    active.push_back(
        {&entry,
         Clock::now(),
         -1,
         -1,
         {.reason = std::string("pipe failed: ") + std::strerror(errno)}});
    return;
  }
  std::fflush(nullptr);
  const pid_t child = fork();
  if (child == 0) {
    for (const auto &other : active)
      if (other.channel >= 0)
        close(other.channel);
    close(channel[0]);
    runChild(entry, arguments, channel[1]);
  }
  if (child < 0) {
    active.push_back(
        {&entry,
         Clock::now(),
         -1,
         -1,
         {.reason = std::string("fork failed: ") + std::strerror(errno)}});
    close(channel[0]);
  } else {
    active.push_back({&entry, Clock::now(), child, channel[0], {}});
  }
  close(channel[1]);
}

bool finishCase(Running &slot, bool timedOut, double timeoutSeconds) {
  auto &outcome = slot.outcome;
  if (slot.child < 0)
    return true;
  const auto child = slot.child;
  if (timedOut) {
    kill(-child, SIGKILL);
    kill(child, SIGKILL);
  }
  if (slot.channel >= 0) {
    close(slot.channel);
    slot.channel = -1;
  }
  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(child, &status, timedOut ? 0 : WNOHANG);
  } while (waited < 0 && errno == EINTR);
  // Closing stdout and stderr does not imply exit. Never block the
  // other cases or lose this child's timeout while waiting for it.
  if (waited == 0)
    return false;
  if (waited < 0) {
    outcome.reason = std::string("waitpid failed: ") + std::strerror(errno);
    return true;
  }
  kill(-child, SIGKILL);
  outcome.seconds =
      std::chrono::duration<double>(Clock::now() - slot.start).count();
  if (!outcome.reason.empty())
    return true;
  if (timedOut) {
    outcome.reason = "timed out after " + std::to_string(timeoutSeconds) + " s";
  } else if (WIFSIGNALED(status)) {
    outcome.reason = std::string("killed by signal ") +
                     std::to_string(WTERMSIG(status)) + " (" +
                     strsignal(WTERMSIG(status)) + ")";
  } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    outcome.kind = Outcome::Kind::Pass;
  } else if (WIFEXITED(status) && WEXITSTATUS(status) == skipStatus) {
    outcome.kind = Outcome::Kind::Skip;
  } else {
    outcome.reason = "exit status " + std::to_string(WEXITSTATUS(status));
  }
  return true;
}

void printIndented(const std::string &text) {
  std::size_t begin = 0;
  while (begin < text.size()) {
    std::size_t end = text.find('\n', begin);
    if (end == std::string::npos)
      end = text.size();
    std::cout << "  | " << std::string_view(text).substr(begin, end - begin)
              << '\n';
    begin = end + 1;
  }
}

} // namespace

gti_unit::Registration::Registration(const char *name, const char *file,
                                     CaseFunction function, bool ownEngine) {
  registry().push_back({name, file, function, ownEngine});
}

int main(int argc, char **argv) {
  // The compiler-owned worker, in either of its modes, through the
  // compiler's own dispatch: configure answers a worker invocation before it
  // reads anything else.
  if (argc == 2 &&
      std::string_view(argv[1]).starts_with("--internal-procedural-worker"))
    if (auto status = lang::driver::worker::configure(argc, argv))
      return *status;
  const gti_test::MacroStoreNamespace macroStores;
  // A case that re-executes argv[0] reaches its own code again.
  if (const char *name = std::getenv(caseEnvironment)) {
    const Case *entry = findCase(name);
    if (entry == nullptr) {
      std::cerr << "gti_unit_tests: unknown case " << name << '\n';
      return 2;
    }
    return run(*entry, argc, argv);
  }

  std::sort(registry().begin(), registry().end(),
            [](const Case &left, const Case &right) {
              return left.name < right.name;
            });
  for (std::size_t index = 1; index < registry().size(); ++index)
    if (registry()[index].name == registry()[index - 1].name) {
      std::cerr << "gti_unit_tests: duplicate case " << registry()[index].name
                << '\n';
      return 2;
    }

  bool list = false;
  bool fork = true;
  std::size_t jobs = 1;
  Shard shard;
  double timeoutSeconds = 60;
  std::vector<std::string> selected;
  std::vector<std::string> caseArguments;
  bool argumentsGiven = false;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--list") {
      list = true;
    } else if (argument == "--no-fork") {
      fork = false;
    } else if (argument == "--jobs" && index + 1 < argc) {
      const std::string_view value = argv[++index];
      const auto end = value.data() + value.size();
      const auto parsed = std::from_chars(value.data(), end, jobs);
      if (parsed.ec != std::errc{} || parsed.ptr != end || jobs == 0) {
        usage(std::cerr);
        return 2;
      }
    } else if (argument == "--shard" && index + 1 < argc) {
      const auto parsed = parseShard(argv[++index]);
      if (!parsed) {
        std::cerr << "gti_unit_tests: --shard I/N needs 1 <= I <= N\n";
        return 2;
      }
      shard = *parsed;
    } else if (argument == "--test" && index + 1 < argc) {
      selected.emplace_back(argv[++index]);
    } else if (argument == "--timeout" && index + 1 < argc) {
      timeoutSeconds = std::strtod(argv[++index], nullptr);
    } else if (argument == "--") {
      argumentsGiven = true;
      for (++index; index < argc; ++index)
        caseArguments.emplace_back(argv[index]);
    } else if (argument == "--help" || argument == "-h") {
      usage(std::cout);
      return 0;
    } else {
      usage(std::cerr);
      return 2;
    }
  }
  if (argumentsGiven && selected.size() != 1) {
    std::cerr << "gti_unit_tests: arguments after -- need exactly one --test\n";
    return 2;
  }

  std::vector<const Case *> cases;
  if (selected.empty()) {
    for (const Case &entry : registry())
      cases.push_back(&entry);
  } else {
    for (const std::string &name : selected) {
      const Case *entry = findCase(name);
      if (entry == nullptr) {
        std::cerr << "gti_unit_tests: no case named " << name
                  << " (see --list)\n";
        return 2;
      }
      cases.push_back(entry);
    }
  }
  std::erase_if(cases, [&](const Case *entry) {
    return gti_test::stableHash(entry->name) % shard.count != shard.index - 1;
  });
  if (list) {
    for (const Case *entry : cases)
      std::cout << entry->name << ' ' << displayFile(entry->file) << '\n';
    return 0;
  }

  // Nothing to run is no pass.
  if (cases.empty()) {
    std::cerr << "gti_unit_tests: no case in shard " << shard.index << '/'
              << shard.count << '\n';
    return 2;
  }

  // argv[0] stays the executable so that cases can re-execute it.
  std::string self = argv[0];
  std::error_code error;
  const auto absolute = std::filesystem::absolute(self, error);
  if (!error)
    self = absolute.string();
  std::vector<char *> arguments{self.data()};
  for (std::string &argument : caseArguments)
    arguments.push_back(argument.data());
  arguments.push_back(nullptr);

  if (!fork && jobs != 1) {
    std::cerr << "gti_unit_tests: --no-fork requires one worker\n";
    return 2;
  }
  if (!fork) {
    // One process has one engine, so cases that take the default do not run
    // beside one that brings its own.
    const auto own = std::ranges::count_if(cases, &Case::ownEngine);
    if (own && own != static_cast<std::ptrdiff_t>(cases.size())) {
      std::cerr << "gti_unit_tests: --no-fork cannot mix cases that install "
                   "their own macro engine with others\n";
      return 2;
    }
    if (!own)
      if (auto status = lang::driver::worker::configure(1, argv))
        return *status;
    int worst = 0;
    for (const Case *entry : cases) {
      setenv(caseEnvironment, entry->name.c_str(), 1);
      const int status = entry->function(static_cast<int>(arguments.size()) - 1,
                                         arguments.data());
      // A later case may fork this process: leave it nothing to print again.
      std::cout << (status == 0 ? "PASS " : "FAIL ") << entry->name
                << std::endl;
      if (status != 0)
        worst = status;
    }
    return worst;
  }

  timeoutSeconds *= timeScale();
  if (!std::isfinite(timeoutSeconds) || timeoutSeconds <= 0) {
    usage(std::cerr);
    return 2;
  }
  std::size_t passed = 0, failed = 0, skipped = 0;
  const auto start = Clock::now();
  const auto report = [&](const Case *entry, const Outcome &outcome) {
    char seconds[32];
    std::snprintf(seconds, sizeof seconds, "%.2fs", outcome.seconds);
    switch (outcome.kind) {
    case Outcome::Kind::Pass:
      ++passed;
      std::cout << "PASS " << entry->name << ' ' << seconds << '\n';
      break;
    case Outcome::Kind::Skip:
      ++skipped;
      std::cout << "SKIP " << entry->name << ' ' << seconds << '\n';
      printIndented(outcome.output);
      break;
    case Outcome::Kind::Fail:
      ++failed;
      std::cout << "FAIL " << entry->name << " (" << displayFile(entry->file)
                << "): " << outcome.reason << ' ' << seconds << '\n';
      printIndented(outcome.output);
      std::cout << "  rerun: gti_unit_tests --test " << entry->name << '\n';
      break;
    }
    std::cout.flush();
  };

  std::vector<Running> active;
  std::vector<pollfd> channels;
  auto next = cases.begin();
  while (next != cases.end() || !active.empty()) {
    while (active.size() < jobs && next != cases.end())
      startCase(active, **next++, arguments);

    // Poll all outputs until the first deadline. A noisy case must neither
    // starve another pipe nor restart another case's clock.
    channels.clear();
    const auto now = Clock::now();
    double wait = timeoutSeconds;
    for (const auto &slot : active) {
      channels.push_back({slot.channel, POLLIN, 0});
      if (slot.channel < 0)
        wait = std::min(wait, 0.001);
      const double age =
          std::chrono::duration<double>(now - slot.start).count();
      wait = std::min(wait, slot.child < 0 ? 0.0 : timeoutSeconds - age);
    }
    const int ready = poll(
        channels.data(), channels.size(),
        static_cast<int>(std::clamp(std::ceil(wait * 1000), 0.0, 60000.0)));
    if (ready < 0 && errno == EINTR)
      continue;
    const int pollError = errno;
    for (std::size_t i = active.size(); i-- > 0;) {
      auto &slot = active[i];
      const bool expired =
          std::chrono::duration<double>(Clock::now() - slot.start).count() >=
          timeoutSeconds;
      if (slot.channel >= 0 && !expired) {
        if (ready < 0) {
          slot.outcome.reason =
              std::string("poll failed: ") + std::strerror(pollError);
        } else {
          if (!channels[i].revents)
            continue;
          char buffer[4096];
          const ssize_t count = read(slot.channel, buffer, sizeof buffer);
          if (count < 0 && errno == EINTR)
            continue;
          if (count > 0) {
            slot.outcome.output.append(buffer, static_cast<std::size_t>(count));
            continue;
          }
          if (count < 0)
            slot.outcome.reason =
                std::string("read failed: ") + std::strerror(errno);
        }
      }
      if (!finishCase(slot, expired || !slot.outcome.reason.empty(),
                      timeoutSeconds))
        continue;
      report(slot.entry, slot.outcome);
      active.erase(active.begin() + i);
    }
  }
  const auto total =
      std::chrono::duration<double>(Clock::now() - start).count();
  char seconds[32];
  std::snprintf(seconds, sizeof seconds, "%.1f", total);
  std::cout << "RESULT " << (failed == 0 ? "ok" : "fail") << ": " << passed
            << " passed, " << failed << " failed, " << skipped << " skipped; "
            << seconds << " wall-s\n";
  return failed == 0 ? 0 : 1;
}
