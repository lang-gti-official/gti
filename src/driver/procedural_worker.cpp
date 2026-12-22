#include "procedural_worker.h"
#include "gti/driver/project_records.h"
#include "procedural_identity.h"
#include "procedural_protocol.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#if defined(__APPLE__) || defined(__linux__)
#include "procedural_replay.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/un.h>
#endif
#endif
namespace lang::driver::worker {
namespace {
bool cacheEnabled = true;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
long long micros(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t)
      .count();
}
#if defined(__APPLE__) || defined(__linux__)
// Producer bytes are authorized only by the private driver, in a
// different directory and HMAC domain from executable library records.
std::string proofKey(std::string_view input) {
  const auto &env = cachedLibraryEnvironment();
  if (!env || env->image.hash.size() != 64 || input.empty())
    return {};
  detail::IdentityBuilder key;
  key.add("format", "gti-producer-v1");
  key.add("compiler", env->image.hash);
  key.add("query", input);
  return key.finish();
}
// One record for each cache directory and macro, bound to the complete key and
// to the directory's present contents. A later proof replaces it.
saved::Store projectProof(std::string_view input, std::string_view instance,
                          bool create) {
  const auto path = ProjectRecords::directory().string();
  const auto key = proofKey(input);
  return saved::projectStore(key, path, instance,
                             path.empty() || key.empty()
                                 ? std::string()
                                 : saved::lifetime(path, create));
}
const MacroProofAccess proofAccess{
    []() { return cacheEnabled && !std::getenv("GTI_MACRO_DISABLE_CACHE"); },
    [](std::string_view key, std::string_view instance) {
      std::string bytes;
      const auto read = [&](saved::Store store) {
        return store.available() &&
               store.read(64u << 20, bytes) == saved::Store::Lookup::Hit;
      };
      // Only a process that already counts as having used an earlier build's
      // records looks at the project's proofs. That answer never changes back,
      // so nothing it derives from one can reach the shared proofs.
      if (!read(saved::Store(proofKey(key), saved::Record::Producer)) &&
          !ProjectRecords::ownOnly())
        read(projectProof(key, instance, false));
      return bytes;
    },
    [](std::string_view key, std::string_view instance, std::string_view bytes,
       MacroProofAccess::Reach reach) {
      auto store = reach == MacroProofAccess::Reach::Shared
                       ? saved::Store(proofKey(key), saved::Record::Producer)
                       : projectProof(key, instance, true);
      if (store.available())
        store.publish(bytes, {});
    },
    []() {
      using Reach = MacroProofAccess::Reach;
      return ProjectRecords::ownOnly()             ? Reach::Shared
             : ProjectRecords::directory().empty() ? Reach::None
                                                   : Reach::Project;
    }};
constexpr int channel = 3, imageFile = 4;
#endif
// The worker's exit status when its own exchange deadline passed.
constexpr int workerDeadlineExit = 3;
#if defined(__APPLE__) || defined(__linux__)
struct FD {
  int fd;
  explicit FD(int n) : fd(n) { require(fd >= 0); }
  FD(const FD &) = delete;
  ~FD() { close(); }
  void close() {
    if (fd != -1)
      ::close(std::exchange(fd, -1));
  }
};
struct Pipe {
  int fd;
  // Reports a worker that closed its end before answering by how it ended.
  std::function<void()> closed;
  std::function<bool()> cancel;
  Clock::time_point deadline;
  Pipe(int fd, std::function<bool()> cancel = {},
       std::chrono::nanoseconds limit = 30s)
      : fd(fd), cancel(std::move(cancel)), deadline(Clock::now() + limit) {
#ifdef __APPLE__
    int yes = 1;
    require(!setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)));
#endif
  }
  void check() {
    if (cancel && cancel())
      throw SyntaxError("Syntax request cancelled.");
    if (Clock::now() >= deadline)
      throw ProceduralHostUnavailable("procedural worker timed out");
  }
  void transfer(char *to, const char *from, size_t n) {
    while (n) {
      check();
      pollfd p{fd, static_cast<short>(to ? POLLIN : POLLOUT), 0};
      auto ready = poll(&p, 1, 20);
      if (!ready || (ready < 0 && errno == EINTR))
        continue;
      require(ready > 0);
      int flags = MSG_DONTWAIT;
#ifdef __linux__
      flags |= MSG_NOSIGNAL;
#endif
      auto count = to ? recv(fd, to, n, flags) : send(fd, from, n, flags);
      if (count < 0 &&
          (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        continue;
      if (count <= 0) {
        if (closed)
          closed();
        throw std::runtime_error("procedural worker terminated during request");
      }
      n -= count;
      if (to)
        to += count;
      else
        from += count;
    }
  }
  void write(std::string_view bytes) {
    require(bytes.size() <= maxBytes);
    char len[4];
    for (unsigned i = 0; i < 4; i++)
      len[i] = static_cast<char>((bytes.size() >> (8 * i)) & 255);
    transfer(nullptr, len, 4);
    transfer(nullptr, bytes.data(), bytes.size());
    auto sum = digest(bytes);
    transfer(nullptr, sum.data(), sum.size());
  }
  std::string read() {
    char len[4];
    transfer(len, nullptr, 4);
    Word n = 0;
    for (unsigned i = 0; i < 4; i++)
      n |= Word(static_cast<unsigned char>(len[i])) << (8 * i);
    require(n <= maxBytes);
    std::string data(n, '\0');
    transfer(data.data(), nullptr, n);
    std::string sum(64, '\0');
    transfer(sum.data(), nullptr, 64);
    require(sum == digest(data));
    return data;
  }
};
std::string executable(pid_t pid) {
#ifdef __APPLE__
  char name[PROC_PIDPATHINFO_MAXSIZE];
  if (proc_pidpath(pid, name, sizeof(name)) <= 0)
    throw ProceduralHostUnavailable(
        "the running compiler's executable is no longer at its path");
  return name;
#else
  return "/proc/" + std::to_string(pid) + "/exe";
#endif
}
struct Child {
  pid_t pid = -1;
  ~Child() {
    if (pid <= 0)
      return;
    int status = 0;
    pid_t ready;
    do {
      ready = waitpid(pid, &status, WNOHANG);
    } while (ready < 0 && errno == EINTR);
    if (!ready) {
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
    }
  }
  // The worker closed its transport early: wait for it, then report how it
  // ended. A clean exit without an answer is still a termination.
  void ended(Pipe &pipe) {
    for (;;) {
      pipe.check();
      int status = 0;
      auto result = waitpid(pid, &status, WNOHANG);
      if (result == pid) {
        pid = -1;
        requireWorkerExit(status);
        throw std::runtime_error(
            "procedural worker terminated during request (exit status 0)");
      }
      if (result < 0 && errno != EINTR) {
        pid = -1;
        throw ProceduralHostUnavailable("lost procedural worker");
      }
      std::this_thread::sleep_for(1ms);
    }
  }
  void finish(Pipe &pipe) {
    for (;;) {
      pipe.check();
      int status = 0;
      auto result = waitpid(pid, &status, WNOHANG);
      if (result == pid) {
        pid = -1;
        requireWorkerExit(status);
        char extra;
        require(recv(pipe.fd, &extra, 1, MSG_DONTWAIT) == 0);
        return;
      }
      if (result < 0 && errno != EINTR) {
        pid = -1;
        throw ProceduralHostUnavailable("lost procedural worker");
      }
      std::this_thread::sleep_for(1ms);
    }
  }
};
struct Actions {
  posix_spawn_file_actions_t files;
  posix_spawnattr_t attr;
  Actions() {
    require(!posix_spawn_file_actions_init(&files));
    if (posix_spawnattr_init(&attr)) {
      posix_spawn_file_actions_destroy(&files);
      throw std::runtime_error("cannot configure procedural worker");
    }
  }
  ~Actions() {
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
  }
};
void launch(Child &child, int socket, int image) {
  // Move sources above both reserved destinations before adding dup actions.
  FD library(fcntl(image, F_DUPFD_CLOEXEC, 5)),
      transport(fcntl(socket, F_DUPFD_CLOEXEC, 5));
  Actions a;
  require(!posix_spawn_file_actions_adddup2(&a.files, library.fd, imageFile) &&
          !posix_spawn_file_actions_adddup2(&a.files, transport.fd, channel));
  for (int fd = 0; fd < 3; ++fd)
    require(!posix_spawn_file_actions_addopen(&a.files, fd, "/dev/null", O_RDWR,
                                              0));
#ifdef __APPLE__
  require(!posix_spawnattr_setflags(&a.attr, POSIX_SPAWN_CLOEXEC_DEFAULT));
#elif defined(__GLIBC__) && ((__GLIBC__ * 100 + __GLIBC_MINOR__) >= 234)
  require(!posix_spawn_file_actions_addclosefrom_np(&a.files, 5));
#else
  throw std::runtime_error("host lacks closed descriptor spawn");
#endif
  auto exe = executable(getpid());
#ifdef __APPLE__
  // The worker is started by path, which must still hold this compiler.
  struct stat file{};
  const auto running = runningImage(getpid());
  if (!running || ::stat(exe.c_str(), &file) ||
      *running != std::pair<uint64_t, uint64_t>(file.st_dev, file.st_ino))
    throw ProceduralHostUnavailable(
        "the running compiler's executable was replaced");
#endif
  char mode[] = "--internal-procedural-worker";
  char validating[] = "--internal-procedural-worker-validating";
  char *argv[] = {exe.data(), validatingServices() ? validating : mode,
                  nullptr};
  char *env[] = {nullptr};
  pid_t pid = 0;
  if (int error = posix_spawn(&pid, exe.c_str(), &a.files, &a.attr, argv, env))
    throw ProceduralHostUnavailable(
        std::string("cannot start procedural worker: ") + std::strerror(error));
  child.pid = pid;
}
void serve() {
  // No path or compiler inputs via argv, environment or stdin. Require
  // a live compiler parent and the inherited local transport.
  auto parent = getppid();
  const auto image = runningImage(getpid());
  require(parent > 1 && image && image == runningImage(parent));
  sockaddr_storage addr{};
  socklen_t len = sizeof(addr);
  require(!getpeername(channel, reinterpret_cast<sockaddr *>(&addr), &len) &&
          addr.ss_family == AF_UNIX);
#ifdef __APPLE__
  pid_t peer = 0;
  len = sizeof(peer);
  require(!getsockopt(channel, SOL_LOCAL, LOCAL_PEERPID, &peer, &len) &&
          peer == parent);
#else
  ucred peer{};
  len = sizeof(peer);
  require(!getsockopt(channel, SOL_SOCKET, SO_PEERCRED, &peer, &len) &&
          peer.pid == parent);
#endif
  Pipe io(channel);
  auto raw = io.read();
  auto q = Request::decode(raw);
  struct stat st{};
  require(getppid() == parent && !fstat(imageFile, &st) &&
          S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_size > 0 &&
          static_cast<Word>(st.st_size) <= maxBytes);
  std::string bytes(st.st_size, '\0');
  require(pread(imageFile, bytes.data(), bytes.size(), 0) == st.st_size &&
          digest(bytes) == q.image);
  verifyImage(bytes, q.symbol);
  auto start = Clock::now();
#ifdef __APPLE__
  const char *file = "/dev/fd/4";
#else
  const char *file = "/proc/self/fd/4";
#endif
  void *handle = dlopen(file, RTLD_NOW | RTLD_LOCAL);
  require(handle);
  auto entry =
      reinterpret_cast<macro_abi::Entry>(dlsym(handle, q.symbol.c_str()));
  require(entry);
  // The entry must lie in the image just loaded, not in a library that image
  // depends on or one already in the worker. dladdr names the image holding
  // the address; reopening that image without loading anything must give
  // back the handle this request owns.
  Dl_info where{};
  require(dladdr(reinterpret_cast<const void *>(entry), &where) &&
          where.dli_fname != nullptr);
  void *owner = dlopen(where.dli_fname, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
  const bool same = owner == handle;
  if (owner)
    require(!dlclose(owner));
  require(same);
  io.write(std::to_string(micros(start)));
  start = Clock::now();
  auto response = execute(q, entry, [&](std::string_view query) {
    io.write(query);
    return io.read();
  });
  auto duration = micros(start);
  require(!dlclose(handle));
  io.write(std::to_string(duration));
  io.write(response.encode(digest(raw)));
}

long long duration(const std::string &s) {
  auto n = std::stoll(s);
  require(n >= 0 && n <= 30000000 && std::to_string(n) == s);
  return n;
}
MirProceduralEvaluation run(std::shared_ptr<const VerifiedMacroUnit> unit,
                            MirProceduralRequest &r, size_t steps, size_t depth,
                            Inspection *inspection = nullptr,
                            uint64_t requestId = 0, bool *replayed = nullptr) {
  const bool trace = std::getenv("GTI_TRACE_MACRO_UNITS");
  // Separate process epochs as well as successive invocations. A handle
  // embeds the generation, and the full request identity binds each packet.
  static const Word epoch = []() {
    std::random_device random;
    return (Word(random()) << 32) | random();
  }();
  static std::atomic<Word> next{1};
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  auto start = Clock::now();
  auto plan = ProceduralLowering::macro(unit);
  if (steps == UINT64_MAX || plan.services().size() > maxEdges)
    throw std::runtime_error("unsupported worker budget or service count");
  const bool enabled =
      cacheEnabled && !inspection && !std::getenv("GTI_MACRO_DISABLE_CACHE");
  const bool traceKeys = std::getenv("GTI_TRACE_MACRO_LIBRARY_KEYS");
  const auto key = enabled || traceKeys ? libraryIdentity(plan) : std::nullopt;
  long long emission = 0, link = 0;
  Request q{};
  q.generation = next.fetch_add(1);
  q.id = requestId ? requestId : epoch ^ q.generation;
  require(q.id && q.generation < (Word(1) << 40));
  q.depth = depth;
  q.limits = ProceduralTransport::limits(r.arena);
  q.input = ProceduralTransport::snapshot(r);
  q.input.steps = steps;
  q.symbol = plan.symbol();
  q.grammar = unit->grammar();
  q.literals = plan.literals();
  q.sites.assign(plan.services().begin(), plan.services().end());
  MirProceduralEvaluation result;
  if (traceKeys)
    std::fprintf(stderr, "macro-library-key request=%llu producer=%s key=%s\n",
                 static_cast<unsigned long long>(q.id),
                 unit->producerIdentity().c_str(),
                 key ? key->c_str() : "unavailable");
  std::optional<replay::Entry> expansion;
  if (replayed && enabled && key && !std::getenv("GTI_MACRO_DISABLE_REPLAY")) {
    expansion.emplace(*key, q);
    if (auto reused = expansion->lookup(plan, r, q)) {
      *replayed = true;
      if (trace)
        std::fprintf(
            stderr,
            "macro-replay request=%llu engine=aot steps=%zu observations=%zu "
            "compilations=0 links=0 loads=0 executions=0\n",
            static_cast<unsigned long long>(q.id), reused->execution.steps,
            r.inputs ? r.inputs->observations.size() : 0);
      return std::move(*reused);
    }
  }
  std::optional<saved::Store> store;
  if (enabled && key)
    store.emplace(*key);
  const char *state = enabled ? "unavailable" : "disabled";
  std::string savedBytes;
  bool hit = false;
  if (store && store->available()) {
    switch (store->read(maxBytes, savedBytes)) {
    case saved::Store::Lookup::Miss:
      state = "miss";
      break;
    case saved::Store::Lookup::Invalid:
      state = "invalid";
      break;
    case saved::Store::Lookup::Hit:
      try {
        verifyImage(savedBytes, plan.symbol());
        hit = true;
        state = "hit";
      } catch (const std::runtime_error &) {
        state = "invalid";
        store->quarantine();
      }
      break;
    }
  }
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  auto executeImage = [&](int image, std::string_view bytes) {
    q.image = digest(bytes);
    auto raw = q.encode();
    auto binding = digest(raw);
    int pair[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    FD parent(pair[0]), child(pair[1]);
    Pipe pipe(parent.fd, r.cancelled,
              inspection ? inspection->deadline
                         : std::chrono::nanoseconds(30s));
    Child proc;
    pipe.closed = [&] { proc.ended(pipe); };
    pipe.check();
    auto startup = Clock::now();
    launch(proc, child.fd, image);
    child.close();
    pipe.write(raw);
    auto sent = micros(startup);
    auto loading = duration(pipe.read());
    auto ready = micros(startup);
    if (trace)
      std::fprintf(stderr,
                   "macro-worker request=%llu pid=%d parent=%d entry=%s "
                   "image=%s binding=%s\n",
                   static_cast<unsigned long long>(q.id), proc.pid, getpid(),
                   q.symbol.c_str(), q.image.c_str(), binding.c_str());
    InputBroker broker(plan, r, q);
    size_t queries = 0, serviceBytes = 0;
    long long serviceTime = 0;
    auto message = pipe.read();
    // The versioned service frame starts with the binary protocol tag.
    // Only the terminal duration is ASCII decimal.
    while (!message.empty() &&
           static_cast<unsigned char>(message.front()) == protocol) {
      auto serviceStart = Clock::now();
      if (inspection)
        inspection->queries.push_back(message);
      auto answer = broker.answer(message);
      ++queries;
      serviceBytes += message.size() + answer.size();
      pipe.write(answer);
      serviceTime += micros(serviceStart);
      message = pipe.read();
    }
    auto execution = duration(message);
    auto reading = Clock::now();
    auto reply = pipe.read();
    auto received = micros(reading);
    proc.finish(pipe);
    auto transfer = micros(startup) - loading - execution;
    auto response = Response::decode(reply, binding);
    if (inspection) {
      inspection->library = std::string(bytes);
      inspection->request = q;
      inspection->response = response;
    }
    // A host check that failed while serving the image is reported
    // with the check it names; the worker itself exited normally.
    requireServedHost(response);
    std::string observations;
    const bool recording = expansion && expansion->available();
    result = broker.finish(response, recording ? &observations : nullptr);
    if (trace && queries)
      std::fprintf(stderr,
                   "macro-input request=%llu queries=%zu observations=%llu "
                   "service_us=%lld bytes=%zu receipt=%s\n",
                   static_cast<unsigned long long>(q.id), queries,
                   static_cast<unsigned long long>(response.observations),
                   serviceTime, serviceBytes, response.receipt.c_str());
    if (trace)
      std::fprintf(
          stderr,
          "macro-native request=%llu calls=%llu services=%zu steps=%zu "
          "emit_us=%lld link_us=%lld ready_us=%lld load_us=%lld "
          "execute_us=%lld spawn_send_us=%lld receive_us=%lld "
          "ipc_start_stop_us=%lld sent=%zu received=%zu\n",
          static_cast<unsigned long long>(q.id),
          static_cast<unsigned long long>(
              response.packet[macro_abi::Invocations]),
          response.edges.size(), result.execution.steps, emission, link, ready,
          loading, execution, sent, received, transfer, raw.size(),
          reply.size());
    if (recording)
      expansion->save(response, q, observations, r.cancelled);
  };
  bool published = false;
  if (hit) {
    auto snapshot = store->snapshot();
    saved::File reader;
    if (snapshot.writeBytes({}, savedBytes, false))
      reader = snapshot.reader();
    if (reader.fd < 0) {
      hit = false;
      state = "unavailable";
    } else {
      try {
        executeImage(reader.fd, savedBytes);
      } catch (const ProceduralHostUnavailable &) {
        // The host could not run the request. That says nothing about the
        // authenticated image, which stays saved for the next one.
        throw;
      } catch (...) {
        if (!(r.cancelled && r.cancelled()))
          store->quarantine();
        throw;
      }
    }
  }
  if (!hit) {
    start = Clock::now();
    auto object =
        ProceduralObject::emit(plan, inspection ? &inspection->ir : nullptr);
    emission = micros(start);
    if (inspection)
      inspection->object = object.bytes();
    // Once is enough: leftovers of killed compilers, not of this one.
    static std::once_flag swept;
    std::call_once(swept, [] {
      std::error_code none;
      const auto temporary = std::filesystem::temp_directory_path(none);
      if (!none)
        saved::removeAbandonedLinks(temporary.c_str());
    });
    start = Clock::now();
    linkProcedural(
        object, nullptr, [&](const auto &path, std::string_view bytes) {
          link = micros(start);
          verifyImage(bytes, q.symbol);
          FD image(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
          executeImage(image.fd, bytes);
          // Publish only after worker exit, response validation and the final
          // cancellation check. No compiler error is retried via an
          // interpreter.
          if (store && store->available() && proceduralLinker()->current() &&
              !(r.cancelled && r.cancelled()))
            published = store->publish(bytes, r.cancelled);
        });
  }
  if (trace)
    std::fprintf(stderr,
                 "macro-library request=%llu key=%s state=%s compilations=%u "
                 "links=%u loads=1 executions=1 published=%u\n",
                 static_cast<unsigned long long>(q.id),
                 key ? key->c_str() : "unavailable", state, unsigned(!hit),
                 unsigned(!hit), unsigned(published));
  return result;
}
#endif
MirProceduralEvaluation forced(std::shared_ptr<const VerifiedMacroUnit> unit,
                               MirProceduralRequest &r, size_t steps,
                               size_t depth, uint64_t requestId,
                               bool *replayed) {
  const std::string macro(unit->functionName(unit->entry()));
  try {
#if defined(__APPLE__) || defined(__linux__)
    return run(std::move(unit), r, steps, depth, nullptr, requestId, replayed);
#else
    (void)unit;
    (void)r;
    (void)steps;
    (void)depth;
    (void)requestId;
    (void)replayed;
    throw std::runtime_error("unsupported procedural worker host");
#endif
  } catch (const ProceduralHostUnavailable &e) {
    // The request did not run: no step, failure point or result to report.
    MirProceduralEvaluation result;
    result.hostUnavailable = e.what();
    result.execution.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.execution.detail =
        std::string("native macro host unavailable: ") + e.what();
    return result;
  } catch (const ProceduralImageDefect &e) {
    std::fprintf(stderr,
                 "internal compiler error: native code for the procedural "
                 "macro '%s' is defective: %s\n",
                 macro.c_str(), e.what());
    std::abort();
  } catch (const std::exception &e) {
    MirProceduralEvaluation result;
    result.unsupportedProgram =
        dynamic_cast<const BackendUnsupportedError *>(&e) != nullptr;
    result.execution.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.execution.detail =
        std::string("Forced AOT macro execution failed: ") + e.what();
    return result;
  }
}
} // namespace
#if defined(__APPLE__) || defined(__linux__)
void requireWorkerExit(int status) {
  if (WIFEXITED(status) && !WEXITSTATUS(status))
    return;
  if (WIFEXITED(status) && WEXITSTATUS(status) == workerDeadlineExit)
    throw ProceduralHostUnavailable("procedural worker timed out");
  if (WIFSIGNALED(status)) {
    const int signal = WTERMSIG(status);
    static constexpr std::pair<int, const char *> names[] = {
        {SIGKILL, "SIGKILL"}, {SIGTERM, "SIGTERM"}, {SIGSEGV, "SIGSEGV"},
        {SIGBUS, "SIGBUS"},   {SIGILL, "SIGILL"},   {SIGABRT, "SIGABRT"},
        {SIGFPE, "SIGFPE"},   {SIGTRAP, "SIGTRAP"}, {SIGPIPE, "SIGPIPE"}};
    std::string name = "signal " + std::to_string(signal);
    for (auto [number, spelling] : names)
      if (number == signal)
        name += std::string(" (") + spelling + ")";
    // Only a kill from outside means the host could not run the request.
    // A signal the image raised itself (a fault) stays a termination.
    if (signal == SIGKILL || signal == SIGTERM)
      throw ProceduralHostUnavailable("procedural worker killed by " + name);
    throw std::runtime_error("procedural worker terminated by " + name);
  }
  throw std::runtime_error(
      "procedural worker terminated during request (exit status " +
      std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) + ")");
}
MirProceduralEvaluation inspect(std::shared_ptr<const VerifiedMacroUnit> unit,
                                MirProceduralRequest &r, size_t steps,
                                size_t depth, Inspection &inspection) {
  return run(std::move(unit), r, steps, depth, &inspection);
}
#endif
void disableLibraryCache() { cacheEnabled = false; }
int workerMain() {
#if defined(__APPLE__) || defined(__linux__)
  try {
    serve();
    return 0;
  } catch (const ProceduralHostUnavailable &) {
    // The worker's own deadline passed (the host stalled), not a fault.
    return workerDeadlineExit;
  } catch (...) {
    return 1;
  }
#else
  return 1;
#endif
}
std::optional<int> configure(int argc, char **argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--internal-procedural-worker")
    return workerMain();
  if (argc == 2 &&
      std::string_view(argv[1]) == "--internal-procedural-worker-validating") {
    validateServices();
    return workerMain();
  }
  if (const char *engine = std::getenv("GTI_MACRO_ENGINE")) {
    if (std::string_view(engine) == "aot") {
      // The worker engine and the in-process engine (GTI_NATIVE_MACROS) are
      // separate opt-ins. Selecting both is a configuration error, not a
      // precedence rule.
      const char *inProcess = std::getenv("GTI_NATIVE_MACROS");
      const std::string_view mode(inProcess ? inProcess : "");
      if (mode == "force" || mode == "prefer") {
        std::fprintf(stderr,
                     "gti: GTI_MACRO_ENGINE=aot and GTI_NATIVE_MACROS=%s "
                     "select two native macro engines; set only one\n",
                     inProcess);
        return 1;
      }
#if defined(__APPLE__) || defined(__linux__)
      installProceduralExecutor(forced, &proofAccess);
#else
      installProceduralExecutor(forced);
#endif
    } else if (std::string_view(engine) != "interpreter") {
      std::fprintf(stderr, "gti: invalid GTI_MACRO_ENGINE\n");
      return 1;
    }
  }
  return std::nullopt;
}
} // namespace lang::driver::worker
