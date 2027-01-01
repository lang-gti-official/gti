// Resident native macro libraries (RFC 0020 Phase 5): one compilation per
// producer in a process, every request equal to a fresh worker's, under
// concurrent callers, eviction and compare mode.
#include "../../src/driver/procedural_protocol.h"
#include "../../src/driver/procedural_worker.h"
#include "gti/backend.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "gti/support.h"
#include "unit_test.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <pwd.h>
#include <random>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace lang;
using namespace lang::driver::worker;

// Names the counter in the failure, which `require` cannot.
void requireCount(const char *name, std::uint64_t got, std::uint64_t wanted) {
  if (got != wanted)
    std::cerr << name << " changed by " << got << ", not " << wanted
              << std::endl;
  require(got == wanted);
}

struct Caller {
  std::shared_ptr<SyntaxBudget> budget = std::make_shared<SyntaxBudget>();
  SyntaxArena arena{1, 2, []() { return 3; }, {}, {}, {}, budget};
  MirProceduralRequest request{.arena = arena};
  explicit Caller(const std::string &text) {
    Lexer lexer;
    auto tokens = lexer.scan(text, "app.gti");
    require(!lexer.hadError());
    tokens.pop_back();
    request.input = arena.capture(captureSyntax(tokens, text));
  }
};

// What a request's outcome is: expansion text, steps and failure.
struct Outcome {
  std::string text, detail;
  size_t steps = 0;
  ConstantEvaluationFailure failure = ConstantEvaluationFailure::None;
  bool operator==(const Outcome &) const = default;
};
Outcome run(const std::shared_ptr<const VerifiedMacroUnit> &unit,
            const std::string &input, size_t steps = 1000) {
  Caller caller(input);
  auto r = runProcedural(unit, caller.request, steps, 2);
  Outcome o;
  if (r.expression && r.expression->syntax)
    o.text = r.expression->syntax->text;
  o.steps = r.execution.steps;
  o.failure = r.execution.failure;
  o.detail = r.execution.detail;
  return o;
}

std::shared_ptr<const VerifiedMacroUnit>
macroOf(const std::filesystem::path &root, const char *file) {
  auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  auto target = parseTargetTriple(TargetInfo::host().os == "macos"
                                      ? "x86_64-unknown-linux-gnu"
                                      : "arm64-apple-macos");
  require(target.has_value());
  options.target = *target;
  options.onMacroUnit = [&](auto verified) {
    if (!unit)
      unit = std::move(verified);
  };
  auto result = Frontend(options).analyze(
      root / "tests/project/verified_macro_unit" / file, std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(result.semanticValid && unit);
  return unit;
}

GTI_UNIT_TEST(procedural_resident) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto inspectMacro = macroOf(root, "main.gti");
  const auto probeMacro = macroOf(root, "use.gti");
  const std::vector<std::string> inputs = {"{a}", "{b}", "{c d}", "{e f g}",
                                           "{h}"};
  // The reference: a fresh worker and a compilation for every request, as on
  // the Phase 6 baseline.
  configureResidentForTest(0, 1, 64);
  std::vector<Outcome> expected, probed;
  for (const auto &input : inputs) {
    expected.push_back(run(inspectMacro, input));
    probed.push_back(run(probeMacro, input));
  }
  require(expected[0].text == "a" && expected[0].steps > 0 &&
          expected[0].failure == ConstantEvaluationFailure::None);
  const auto limited = run(inspectMacro, "{a}", expected[0].steps - 1);
  require(limited.failure != ConstantEvaluationFailure::None);

  // One worker: one image for the producer, loaded once; every request
  // equals the fresh worker's, in any order and repeated.
  configureResidentForTest(1, 1, 64);
  auto before = residentCounters();
  for (unsigned round = 0; round < 3; ++round)
    for (size_t i = inputs.size(); i-- > 0;)
      require(run(inspectMacro, inputs[i]) == expected[i]);
  auto after = residentCounters();
  require(after.produced - before.produced == 1 &&
          after.starts - before.starts == 1 &&
          after.loads - before.loads == 1 &&
          after.hits - before.hits == 3 * inputs.size() - 1 &&
          after.retries == before.retries);
  // Failed requests leave nothing behind for the next request, and the
  // worker's memory stays flat across them.
  const auto resident = [] {
    const auto sizes = residentWorkerMemory();
    require(sizes.size() == 1);
    return sizes[0];
  };
  for (unsigned i = 0; i < 20; ++i)
    require(run(inspectMacro, "{a}", expected[0].steps - 1) == limited);
  // The system may give the worker memory at once that it then keeps. A leak
  // grows in every round.
  const auto steady = [&](std::uint64_t bound, const auto &work) {
    for (unsigned round = 0; round < 4; ++round) {
      const auto settled = resident();
      work();
      if (resident() <= settled + bound)
        return true;
    }
    return false;
  };
  require(steady(std::uint64_t(4) << 20, [&] {
    for (unsigned i = 0; i < 200; ++i)
      require(run(inspectMacro, "{a}", expected[0].steps - 1) == limited);
  }));
  require(run(inspectMacro, "{a}") == expected[0]);

  // Concurrent callers on two workers: still one compilation, and every
  // value and step count equal to the serial reference.
  configureResidentForTest(1, 2, 64);
  before = residentCounters();
  {
    std::vector<std::thread> threads;
    std::atomic<unsigned> wrong{0};
    for (unsigned t = 0; t < 8; ++t)
      threads.emplace_back([&, t] {
        std::mt19937 order(t);
        std::vector<size_t> at(inputs.size());
        for (size_t i = 0; i < at.size(); ++i)
          at[i] = i;
        for (unsigned round = 0; round < 3; ++round) {
          std::ranges::shuffle(at, order);
          for (auto i : at)
            if (run(inspectMacro, inputs[i]) != expected[i])
              ++wrong;
        }
      });
    for (auto &thread : threads)
      thread.join();
    require(wrong == 0);
  }
  after = residentCounters();
  require(after.produced - before.produced == 1 &&
          after.executions - before.executions == 8 * 3 * inputs.size() &&
          after.starts - before.starts <= 2 &&
          after.loads - before.loads <= 2 && after.retries == before.retries);

  // A bound of one library: two producers alternating evict each other,
  // and an image another request holds is never evicted.
  configureResidentForTest(1, 2, 1);
  before = residentCounters();
  for (unsigned round = 0; round < 3; ++round)
    for (size_t i = 0; i < inputs.size(); ++i) {
      require(run(inspectMacro, inputs[i]) == expected[i]);
      require(run(probeMacro, inputs[i]) == probed[i]);
    }
  // Evicted images leave the worker: its memory stays flat over many more
  // load and unload cycles.
  require(steady(std::uint64_t(8) << 20, [&] {
    for (unsigned round = 0; round < 6; ++round)
      for (size_t i = 0; i < inputs.size(); ++i) {
        require(run(inspectMacro, inputs[i]) == expected[i]);
        require(run(probeMacro, inputs[i]) == probed[i]);
      }
  }));
  after = residentCounters();
  require(after.evictions - before.evictions >= 2 * 9 * inputs.size() - 1 &&
          after.unloads > before.unloads &&
          after.retirements == before.retirements);
  {
    std::vector<std::thread> threads;
    std::atomic<unsigned> wrong{0};
    for (unsigned t = 0; t < 4; ++t)
      threads.emplace_back([&, t] {
        for (unsigned round = 0; round < 3; ++round)
          for (size_t i = 0; i < inputs.size(); ++i) {
            const bool probe = (i + t) % 2;
            if (run(probe ? probeMacro : inspectMacro, inputs[i]) !=
                (probe ? probed[i] : expected[i]))
              ++wrong;
          }
      });
    for (auto &thread : threads)
      thread.join();
    require(wrong == 0);
  }

  // Compare mode: every request also emitted, linked and run on a fresh
  // worker, which must give the same image and reply.
  configureResidentForTest(2, 1, 64);
  for (size_t i = 0; i < inputs.size(); ++i)
    require(run(inspectMacro, inputs[i]) == expected[i]);
  require(run(inspectMacro, "{a}", expected[0].steps - 1) == limited);
  configureResidentForTest(0, 1, 64);

  // Code or constants in a segment a request could write are refused before
  // any load (verifyMapped compares only what is not writable).
  {
    Caller caller("{a}");
    Inspection inspection;
    (void)inspect(inspectMacro, caller.request, 1000, 2, inspection);
    const auto &image = inspection.library;
    const auto symbol = ProceduralLowering::macro(inspectMacro).symbol();
    verifyImage(image, symbol);
    const auto refusedWith = [&](auto change) {
      std::string bytes = image;
      change(bytes);
      try {
        verifyImage(bytes, symbol);
      } catch (const std::runtime_error &) {
        return true;
      }
      return false;
    };
    unsigned changed = 0;
#ifdef __APPLE__
    // Each segment made writable without SG_READ_ONLY, one at a time.
    for (unsigned which = 0;; ++which) {
      bool found = false;
      const bool refused = refusedWith([&](std::string &bytes) {
        std::uint32_t count;
        std::memcpy(&count, bytes.data() + 16, 4);
        std::size_t at = 32;
        unsigned seen = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
          std::uint32_t command, size;
          std::memcpy(&command, bytes.data() + at, 4);
          std::memcpy(&size, bytes.data() + at + 4, 4);
          std::int32_t protection = 0;
          if (command == 0x19)
            std::memcpy(&protection, bytes.data() + at + 60, 4);
          if (command == 0x19 && !(protection & 2) && seen++ == which) {
            protection |= 2;
            std::memcpy(bytes.data() + at + 60, &protection, 4);
            found = true;
          }
          at += size;
        }
      });
      if (!found)
        break;
      require(refused);
      ++changed;
    }
#else
    // Each loaded segment made writable, one at a time.
    for (unsigned which = 0;; ++which) {
      bool found = false;
      const bool refused = refusedWith([&](std::string &bytes) {
        std::uint64_t table;
        std::uint16_t size, count;
        std::memcpy(&table, bytes.data() + 32, 8);
        std::memcpy(&size, bytes.data() + 54, 2);
        std::memcpy(&count, bytes.data() + 56, 2);
        unsigned seen = 0;
        for (unsigned i = 0; i < count; ++i) {
          const auto at = table + i * size;
          std::uint32_t type, flags;
          std::memcpy(&type, bytes.data() + at, 4);
          std::memcpy(&flags, bytes.data() + at + 4, 4);
          if (type == 1 && !(flags & 2) && seen++ == which) {
            flags |= 2;
            std::memcpy(bytes.data() + at + 4, &flags, 4);
            found = true;
          }
        }
      });
      if (!found)
        break;
      require(refused);
      ++changed;
    }
#endif
    require(changed >= 2);

    // Two images with the same entry symbol and different code, the second
    // loaded while the first stays loaded, then after it was unloaded: each
    // runs its own code. B is the probe macro's object with its entry
    // renamed to A's.
    const auto other = ProceduralLowering::macro(probeMacro);
    auto object = ProceduralObject::emit(other).bytes();
    require(other.symbol().size() == symbol.size());
    for (auto at = object.find(other.symbol()); at != std::string::npos;
         at = object.find(other.symbol(), at))
      object.replace(at, symbol.size(), symbol);
    char made[] = "/tmp/gti-resident-test-XXXXXX";
    require(mkdtemp(made) != nullptr);
    const std::filesystem::path directory(made);
    {
      std::ofstream(directory / "b.o", std::ios::binary) << object;
    }
    const auto &linker = lang::driver::proceduralLinker();
    require(linker.has_value());
    std::string command;
    auto arguments = linker->command;
#ifdef __APPLE__
    const auto library = directory / "b.dylib";
    arguments.insert(arguments.end(),
                     {"-install_name", "@rpath/" + symbol + ".dylib",
                      "-exported_symbol", "_" + symbol});
#else
    const auto library = directory / "b.so";
#endif
    arguments.insert(arguments.end(),
                     {(directory / "b.o").string(), "-o", library.string()});
    for (const auto &argument : arguments)
      command += "'" + argument + "' ";
    require(std::system(command.c_str()) == 0);
    std::string other_image;
    {
      std::ifstream in(library, std::ios::binary);
      other_image.assign(std::istreambuf_iterator<char>(in), {});
    }
    std::filesystem::remove_all(directory);
    verifyImage(other_image, symbol);
    require(other_image != image);
    // What crosses the wire: logical words only, no worker addresses.
    const auto same = [](const Response &a, const Response &b) {
      return a.encode("probe") == b.encode("probe");
    };
    const auto first =
        residentProbe({{image, symbol}}, inspection.request, false);
    const auto alone =
        residentProbe({{other_image, symbol}}, inspection.request, false);
    require(first.size() == 1 && alone.size() == 1 &&
            !same(first[0], alone[0]));
    // B loaded while A stays loaded, then (unloading each first) A, B, A.
    auto kept = residentProbe({{image, symbol}, {other_image, symbol}},
                              inspection.request, false);
    require(kept.size() == 2 && same(kept[0], first[0]) &&
            same(kept[1], alone[0]));
    auto swapped =
        residentProbe({{image, symbol}, {other_image, symbol}, {image, symbol}},
                      inspection.request, true);
    require(swapped.size() == 3 && same(swapped[0], first[0]) &&
            same(swapped[1], alone[0]) && same(swapped[2], first[0]));
  }
  return 0;
}

// The pid of the resident worker that serves this request; the request runs
// to its reply and the worker is kept.
int residentWorkerPid(const std::shared_ptr<const VerifiedMacroUnit> &unit,
                      const Outcome &expected) {
  int served = 0;
  holdResidentForTest([&](int pid) {
    served = pid;
    return false;
  });
  require(run(unit, "{a}") == expected && served > 0);
  return served;
}

// Until the child has ended, without reaping it: the resident host's own
// waitpid still finds it.
void awaitEnded(int pid) {
  siginfo_t info{};
  while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT))
    require(errno == EINTR);
  require(info.si_pid == pid);
}

// R5-3: an image evicted while another request executes on a worker that
// holds it is unloaded only after that request's reply; a worker killed
// during a request is replaced, and the request reruns once from its start.
GTI_UNIT_TEST(procedural_resident_in_flight) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto inspectMacro = macroOf(root, "main.gti");
  const auto probeMacro = macroOf(root, "use.gti");
  configureResidentForTest(0, 1, 64);
  const auto inspected = run(inspectMacro, "{a}");
  const auto first = run(probeMacro, "{a}"), second = run(probeMacro, "{b}");

  // Two workers, a table of one library. The first worker loads the probe.
  configureResidentForTest(1, 2, 1);
  require(run(probeMacro, "{a}") == first);
  auto base = residentCounters();
  std::promise<void> entered, released;
  auto resume = released.get_future().share();
  holdResidentForTest([&](int) {
    entered.set_value();
    resume.wait();
    return false;
  });
  // B: the inspection macro, on the first worker (which still holds the
  // probe), held after its request is sent.
  Outcome held;
  std::thread b([&] { held = run(inspectMacro, "{a}"); });
  entered.get_future().wait();
  // A: the probe on a second worker. After it the table evicts the probe;
  // only the idle second worker unloads it.
  require(run(probeMacro, "{b}") == second);
  auto during = residentCounters();
  require(during.evictions - base.evictions == 1 &&
          during.unloads - base.unloads == 1 &&
          during.starts - base.starts == 1 &&
          during.retirements == base.retirements);
  released.set_value();
  b.join();
  require(held == inspected);
  // B's worker unloads the evicted probe after B's reply, and is kept.
  auto after = residentCounters();
  require(after.unloads - base.unloads == 2 &&
          after.retirements == base.retirements &&
          after.retries == base.retries);
  require(run(inspectMacro, "{a}") == inspected);

  // A worker killed while it holds a request: the request reruns on a fresh
  // one-shot worker with the same outcome; the image stays in the table. The
  // worker is stopped while idle, so once the request is sent it cannot
  // answer before the kill lands (a running worker can, and then its reply is
  // used and nothing is retried: procedural_resident_died_after_reply).
  configureResidentForTest(1, 1, 64);
  const int idle = residentWorkerPid(inspectMacro, inspected);
  require(!::kill(idle, SIGSTOP));
  base = residentCounters();
  holdResidentForTest([idle](int pid) {
    require(pid == idle && !::kill(pid, SIGKILL));
    return true;
  });
  require(run(inspectMacro, "{a}") == inspected);
  after = residentCounters();
  requireCount("retries", after.retries - base.retries, 1);
  requireCount("retirements", after.retirements - base.retirements, 1);
  requireCount("produced", after.produced - base.produced, 0);
  require(run(inspectMacro, "{a}") == inspected);
  const auto last = residentCounters();
  require(last.starts - after.starts == 1 && last.loads - after.loads == 1 &&
          last.produced == base.produced && last.retries == after.retries);
  configureResidentForTest(1, 1, 64);
  return 0;
}

// A worker that dies after its reply was read (killed from outside between
// requests): that request's result stands, nothing is retried or reported,
// and the next request finds the worker ended, retires it and runs on a fresh
// worker with the same outcome.
GTI_UNIT_TEST(procedural_resident_died_after_reply) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto inspectMacro = macroOf(root, "main.gti");
  configureResidentForTest(0, 1, 64);
  const auto inspected = run(inspectMacro, "{a}");
  configureResidentForTest(1, 1, 64);
  require(run(inspectMacro, "{a}") == inspected);
  const auto base = residentCounters();
  const int served = residentWorkerPid(inspectMacro, inspected);
  auto after = residentCounters();
  requireCount("retries", after.retries - base.retries, 0);
  requireCount("retirements", after.retirements - base.retirements, 0);
  require(!::kill(served, SIGKILL));
  awaitEnded(served);
  require(run(inspectMacro, "{a}") == inspected);
  const auto next = residentCounters();
  requireCount("retries", next.retries - after.retries, 0);
  requireCount("retirements", next.retirements - after.retirements, 1);
  requireCount("starts", next.starts - after.starts, 1);
  requireCount("loads", next.loads - after.loads, 1);
  requireCount("produced", next.produced - base.produced, 0);
  configureResidentForTest(1, 1, 64);
  return 0;
}
} // namespace

namespace {
// F-2: a request that has looked up a ready image holds it from the lookup
// on, so a concurrent trim never evicts it; concurrent first requests for a
// key wait for one compilation (the compile-delay hook widens the window).
GTI_UNIT_TEST(procedural_resident_holders) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto inspectMacro = macroOf(root, "main.gti");
  const auto probeMacro = macroOf(root, "use.gti");
  configureResidentForTest(0, 1, 64);
  const auto inspected = run(inspectMacro, "{a}");
  const auto probed = run(probeMacro, "{a}");

  configureResidentForTest(1, 2, 1);
  require(run(inspectMacro, "{a}") == inspected);
  const auto base = residentCounters();
  std::promise<void> entered, released;
  auto resume = released.get_future().share();
  holdResidentLookupForTest([&] {
    entered.set_value();
    resume.wait();
  });
  // B has found the inspection image and not yet taken it.
  Outcome held;
  std::thread b([&] { held = run(inspectMacro, "{a}"); });
  entered.get_future().wait();
  // A new probe image goes over the bound of one: the trim after it must
  // evict the probe, the one image nobody holds, not B's (the older one).
  require(run(probeMacro, "{a}") == probed);
  const auto during = residentCounters();
  require(during.produced - base.produced == 1 &&
          during.evictions - base.evictions == 1);
  released.set_value();
  b.join();
  require(held == inspected);
  // The inspection image was never evicted: no compilation for it; the
  // probe was, and is compiled again.
  require(run(inspectMacro, "{a}") == inspected);
  require(residentCounters().produced - base.produced == 1);
  require(run(probeMacro, "{a}") == probed);
  require(residentCounters().produced - base.produced == 2);

  // Four first requests for one key while its compilation is held: one
  // compilation, every outcome the reference.
  configureResidentForTest(1, 2, 64);
  delayResidentCompilationForTest(300);
  const auto start = residentCounters();
  {
    std::vector<std::thread> threads;
    std::atomic<unsigned> wrong{0};
    for (unsigned t = 0; t < 4; ++t)
      threads.emplace_back([&] {
        if (run(inspectMacro, "{a}") != inspected)
          ++wrong;
      });
    for (auto &t : threads)
      t.join();
    require(!wrong);
  }
  require(residentCounters().produced - start.produced == 1);
  configureResidentForTest(1, 1, 64);
  return 0;
}
} // namespace

namespace {
using namespace std::chrono_literals;
// A request waits for another's compilation for as long as that one lives,
// and is released however it ends: with an image, a cancellation, an
// exception of any type, or a crash the thread recovers from.
GTI_UNIT_TEST(procedural_resident_waiters) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto macro = macroOf(root, "main.gti");
  configureResidentForTest(0, 1, 64);
  const auto expected = run(macro, "{a}");
  installCrashHandlers("gti_unit_tests");

  enum class End { Image, Cancelled, Foreign, Crash };
  for (const auto end :
       {End::Image, End::Cancelled, End::Foreign, End::Crash}) {
    configureResidentForTest(1, 1, 64);
    delayResidentCompilationForTest(1500);
    const auto base = residentCounters();
    std::atomic<bool> stop{false}, foreign{false}, recovered{true};
    Outcome first;
    std::thread producer([&] {
      Caller caller("{a}");
      caller.request.cancelled = [&] {
        if (stop && end == End::Foreign)
          throw 7;
        if (stop && end == End::Crash)
          ::raise(SIGSEGV);
        return stop && end == End::Cancelled;
      };
      recovered = runGuarded([&] {
        try {
          first.steps =
              runProcedural(macro, caller.request, 1000, 2).execution.steps;
        } catch (const SyntaxError &) {
        } catch (int) {
          foreign = true;
        }
      });
    });
    // The producer is in its compilation when the waiter arrives.
    std::this_thread::sleep_for(500ms);
    auto waiter = std::async(std::launch::async, [&] {
      const auto start = std::chrono::steady_clock::now();
      const auto outcome = run(macro, "{a}");
      return std::pair(outcome, std::chrono::steady_clock::now() - start);
    });
    std::this_thread::sleep_for(500ms);
    stop = end != End::Image;
    producer.join();
    require(recovered == (end != End::Crash) &&
            foreign == (end == End::Foreign));
    require(waiter.wait_for(60s) == std::future_status::ready);
    const auto [outcome, waited] = waiter.get();
    require(outcome == expected && waited >= 400ms);
    require((first.steps == expected.steps) == (end == End::Image));
    // One image was made: by the producer, or by the waiter after it.
    require(residentCounters().produced - base.produced == 1);
    require(run(macro, "{a}") == expected &&
            residentCounters().produced - base.produced == 1);
  }

  // A request that ends the same ways while it has the only worker.
  for (const bool crash : {false, true}) {
    configureResidentForTest(1, 1, 64);
    require(run(macro, "{a}") == expected);
    holdResidentForTest([&](int) -> bool {
      if (crash)
        ::raise(SIGSEGV);
      throw 7;
    });
    bool foreign = false;
    std::thread([&] {
      require(runGuarded([&] {
                try {
                  run(macro, "{b}");
                } catch (int) {
                  foreign = true;
                }
              }) != crash);
    }).join();
    require(foreign != crash);
    auto next =
        std::async(std::launch::async, [&] { return run(macro, "{a}"); });
    require(next.wait_for(60s) == std::future_status::ready &&
            next.get() == expected);
  }
  configureResidentForTest(1, 1, 64);
  return 0;
}

// One program with this many macros, each a unit of its own that nothing has
// prepared, as the analysis runs them in the interpreter. Native code has no
// form for the comma in a refused macro's helper and refuses the macro while
// its plan is made.
std::vector<std::shared_ptr<const VerifiedMacroUnit>>
newMacros(const std::filesystem::path &root, unsigned count, bool refused,
          bool otherFirst = false) {
  const auto directory = std::filesystem::temp_directory_path() /
                         ("gti-new-macros-" + std::to_string(::getpid()));
  std::filesystem::create_directories(directory);
  {
    std::ofstream library(directory / "library.gti");
    library << "export module library;\nimport std.string_view;\n"
               "import std.syntax;\nconstexpr int helper() { "
            << (refused ? "mut int k = 0; if (k == 5) { std::string_view b = "
                          "(k = 1, \"abc\"); return int(b.size()); } "
                        : "")
            << "return 3; }\n";
    std::ofstream main(directory / "main.gti");
    if (otherFirst) {
      std::ofstream(directory / "other.gti")
          << "export module other;\nexport int earlier() { return 1; }\n";
      main << "import \"other.gti\";\n";
    }
    main << "import \"library.gti\";\nint main() {\n  mut int n = 0;\n";
    for (unsigned i = 0; i < count; ++i) {
      library << "export #macro(proc) std::syntax::expr m" << i
              << "(std::syntax::tokens input) { if (helper() == 3) return "
                 "std::syntax::parse(std::syntax::slice(input, 1u64, 2u64)); "
                 "return std::syntax::fail(std::syntax::location(input, 0u64, "
                 "1u64), \"wrong\"); }\n";
      main << "  n = n + m" << i << "!({1});\n";
    }
    main << "  return n;\n}\n";
  }
  const auto stdlib = root / "stdlib";
  std::vector<std::shared_ptr<const VerifiedMacroUnit>> units;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto verified) {
    if (std::ranges::find(units, verified) == units.end())
      units.push_back(std::move(verified));
  };
  const auto result =
      Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                {stdlib / "prelude.gti"}, {}, {stdlib});
  std::error_code none;
  std::filesystem::remove_all(directory, none);
  require(result.semanticValid && units.size() == count);
  return units;
}

// A unit is prepared once, by its first request. Others wait for that one as
// long as it lives, and are released however it ends; a cancelled one leaves.
GTI_UNIT_TEST_OWN_ENGINE(procedural_prepared_waiters) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  installCrashHandlers("gti_unit_tests");
  configureResidentForTest(1, 1, 64);
  auto units = newMacros(root, 5, false);
  // A second analysis provides independent verified graphs with the same
  // bindings, as a restore does. The plan must not pin the original MIR.
  const auto copies = newMacros(root, 5, false);
  for (size_t i = 0; i < copies.size(); ++i)
    require(copies[i] != units[i] && copies[i]->planIdentity().size() == 64 &&
            copies[i]->planIdentity() == units[i]->planIdentity());
  const auto expected = run(units.back(), "{a}");
  require(expected.text == "a");
  const auto madeBeforeReload = preparationCounters().made;
  const std::weak_ptr<const VerifiedMacroUnit> old = units.back();
  units.back().reset();
  require(old.expired());
  require(run(copies.back(), "{fresh}").text == "fresh" &&
          preparationCounters().made == madeBeforeReload);
  // Renumbering declarations is harmless for a library, but the detached
  // plan contains the old graph's symbol numbers. Never attach it by the
  // portable producer digest alone.
  const auto shifted = newMacros(root, 5, false, true).back();
  require(shifted->producerIdentity() == copies.back()->producerIdentity() &&
          shifted->planIdentity() != copies.back()->planIdentity());
  require(run(shifted, "{a}") == expected &&
          preparationCounters().made == madeBeforeReload + 1);

  enum class End { Made, Cancelled, Foreign, Crash };
  for (const auto end : {End::Made, End::Cancelled, End::Foreign, End::Crash}) {
    units.pop_back();
    const auto macro = units.back();
    const auto base = preparationCounters().made;
    std::promise<void> entered, released;
    auto resume = released.get_future();
    holdPreparationForTest([&] {
      entered.set_value();
      resume.wait();
      if (end == End::Cancelled)
        throw SyntaxError("Syntax request cancelled.");
      if (end == End::Foreign)
        throw 7;
      if (end == End::Crash)
        ::raise(SIGSEGV);
    });
    std::atomic<bool> foreign{false}, recovered{true};
    Outcome first;
    std::thread maker([&] {
      recovered = runGuarded([&] {
        try {
          first = run(macro, "{a}");
        } catch (const SyntaxError &) {
        } catch (int) {
          foreign = true;
        }
      });
    });
    entered.get_future().wait();
    std::atomic<bool> done{false};
    auto waiter = std::async(std::launch::async, [&] {
      const auto outcome = run(copies[units.size() - 1], "{a}");
      done = true;
      return outcome;
    });
    // A request that is cancelled while it waits leaves at once.
    auto leaver = std::async(std::launch::async, [&] {
      Caller caller("{a}");
      unsigned checks = 0;
      caller.request.cancelled = [&] { return ++checks > 3; };
      try {
        runProcedural(macro, caller.request, 1000, 2);
      } catch (const SyntaxError &) {
        return true;
      }
      return false;
    });
    require(leaver.wait_for(60s) == std::future_status::ready && leaver.get());
    std::this_thread::sleep_for(200ms);
    require(!done && preparationCounters().made - base == 1);
    released.set_value();
    maker.join();
    require(recovered == (end != End::Crash) &&
            foreign == (end == End::Foreign));
    require(waiter.wait_for(60s) == std::future_status::ready &&
            waiter.get() == expected);
    require((first == expected) == (end == End::Made));
    // The waiter prepared the unit itself if the maker left nothing.
    const auto made = end == End::Made ? 1u : 2u;
    require(preparationCounters().made - base == made);
    require(run(macro, "{a}") == expected &&
            preparationCounters().made - base == made);
  }
  configureResidentForTest(1, 1, 64);
  return 0;
}

// Preparations of units that are gone go once there are many; those of live
// units stay. A refusal is kept and is the same each time.
GTI_UNIT_TEST_OWN_ENGINE(procedural_prepared_units) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  configureResidentForTest(1, 1, 64);
  const auto refused = [](const auto &unit) {
    Caller caller("{a}");
    try {
      runProcedural(unit, caller.request, 1000, 2);
    } catch (const BackendUnsupportedError &e) {
      return std::string(e.what());
    }
    return std::string();
  };
  const auto base = preparationCounters();
  const auto made = [&] { return preparationCounters().made - base.made; };
  auto units = newMacros(root, 200, true);
  const auto detail = refused(units.front());
  require(detail == "procedural host: unsupported text producer");
  for (const auto &unit : units)
    require(refused(unit) == detail);
  // More than 64 live units: none is dropped, none is prepared again.
  require(made() == 200 && preparationCounters().kept >= 200);
  for (const auto &unit : units)
    require(refused(unit) == detail);
  require(made() == 200);

  // All but three end. The kept ones drop to the live ones as new units come.
  units.resize(3);
  const auto more = newMacros(root, 200, true);
  for (const auto &unit : more)
    require(refused(unit) == detail);
  require(made() == 400 && preparationCounters().kept < 300);
  for (const auto &unit : units)
    require(refused(unit) == detail);
  require(made() == 400);
  return 0;
}

// A cancelled request saves nothing and leaves nothing to a later one,
// whichever of its cancellation checks stops it.
GTI_UNIT_TEST_OWN_ENGINE(procedural_cancelled_saves_nothing) {
  std::string space;
  std::random_device random;
  while (space.size() < 64)
    space += "0123456789abcdef"[random() % 16];
  require(!::setenv("GTI_MACRO_CACHE_NAMESPACE", space.c_str(), 1) &&
          !::unsetenv("GTI_MACRO_ENGINE") &&
          !::unsetenv("GTI_MACRO_DISABLE_CACHE"));
  char program[] = "gti";
  char *arguments[] = {program, nullptr};
  require(!configure(1, arguments));
  const std::filesystem::path home = ::getpwuid(::geteuid())->pw_dir;
  const auto each = [&](const auto &visit) {
    for (const char *kind : {"producers", "libraries", "expansions"})
      visit(home / (".gti-macro-" + std::string(kind) + "-v1") / space);
  };
  const auto saved = [&] {
    size_t count = 0;
    each([&](const auto &directory) {
      std::error_code none;
      for (const auto &file :
           std::filesystem::directory_iterator(directory, none))
        count += file.path().filename().string().size() == 64;
    });
    return count;
  };
  const auto clear = [&] {
    each([](const auto &directory) {
      std::error_code none;
      std::filesystem::remove_all(directory, none);
    });
  };
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto macro = macroOf(root, "main.gti");
  struct Stop {};
  for (const int mode : {1, 0}) {
    clear();
    unsigned stopped = 0;
    for (unsigned at = 1;; ++at) {
      configureResidentForTest(mode, 1, 64);
      Caller caller("{a}");
      unsigned checks = 0;
      caller.request.cancelled = [&] {
        if (++checks == at)
          throw Stop{};
        return false;
      };
      bool replayed = false;
      try {
        const auto result =
            proceduralExecutor()(macro, caller.request, 1000, 2, 0, &replayed);
        require(checks < at && result.execution && !replayed);
        break;
      } catch (const Stop &) {
        ++stopped;
        require(saved() == 0);
      }
    }
    // Every stage was reached, and the request nothing stopped saves both.
    require(stopped >= 8 && saved() == 2);
  }
  clear();
  return 0;
}

// Whether a process has ended: gone, or (Linux) a zombie its new parent has
// not reaped yet.
bool ended(pid_t pid) {
  if (::kill(pid, 0) != 0)
    return errno == ESRCH;
#ifdef __linux__
  std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  std::getline(stat, line);
  const auto close = line.rfind(')');
  return close != std::string::npos && close + 2 < line.size() &&
         line[close + 2] == 'Z';
#else
  return false;
#endif
}

// A compiler that starts a resident worker and is then killed: its worker
// ends too, within the idle parent check. With `midRequest`, the compiler is
// killed while its worker executes a request (F-7): the worker ends at its
// next read or write.
void orphanCheck(const std::filesystem::path &root, bool midRequest) {
  int report[2];
  require(!::pipe(report));
  const pid_t compiler = ::fork();
  require(compiler >= 0);
  if (compiler == 0) {
    ::close(report[0]);
    const auto unit = macroOf(root, "main.gti");
    configureResidentForTest(1, 1, 64);
    holdResidentForTest([&](int pid) {
      const int worker = pid;
      if (::write(report[1], &worker, sizeof(worker)) != sizeof(worker))
        ::_exit(3);
      if (midRequest)
        for (;;)
          ::pause();
      return false;
    });
    run(unit, "{a}");
    const int done = 0;
    if (::write(report[1], &done, sizeof(done)) != sizeof(done))
      ::_exit(3);
    for (;;)
      ::pause();
  }
  ::close(report[1]);
  int worker = 0, done = -1;
  require(::read(report[0], &worker, sizeof(worker)) == sizeof(worker) &&
          worker > 0);
  if (!midRequest)
    require(::read(report[0], &done, sizeof(done)) == sizeof(done) &&
            done == 0);
  ::close(report[0]);
  require(!ended(worker));
  require(!::kill(compiler, SIGKILL));
  int status = 0;
  require(::waitpid(compiler, &status, 0) == compiler);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!ended(worker)) {
    require(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(20ms);
  }
}

// A worker belongs to the compiler, not to the thread that started it: a
// worker started by a request on a thread that has since exited keeps
// serving, with no retry and no second start. A killed compiler leaves no
// worker behind, idle or in the middle of a request.
GTI_UNIT_TEST(procedural_resident_lifetime) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  // Before anything here starts a thread: the forked compilers below must
  // not inherit locks held by other threads.
  orphanCheck(root, false);
  orphanCheck(root, true);

  const auto inspectMacro = macroOf(root, "main.gti");
  configureResidentForTest(0, 1, 64);
  const auto expected = run(inspectMacro, "{a}");
  configureResidentForTest(1, 1, 64);
  const auto base = residentCounters();
  std::thread starter([&] { require(run(inspectMacro, "{a}") == expected); });
  starter.join();
  std::this_thread::sleep_for(200ms);
  for (unsigned i = 0; i < 5; ++i)
    require(run(inspectMacro, "{a}") == expected);
  std::thread other([&] {
    for (unsigned i = 0; i < 5; ++i)
      require(run(inspectMacro, "{a}") == expected);
  });
  other.join();
  const auto after = residentCounters();
  require(after.starts - base.starts == 1 && after.retries == base.retries &&
          after.retirements == base.retirements &&
          after.executions - base.executions == 11);
  configureResidentForTest(1, 1, 64);
  return 0;
}
} // namespace
