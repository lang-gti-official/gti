#include "procedural_worker.h"
#include "gti/driver/project_records.h"
#include "gti/work_census.h"
#include "procedural_identity.h"
#include "procedural_protocol.h"
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <llvm/Support/CrashRecoveryContext.h>
#include <map>
#include <mutex>
#include <random>
#include <set>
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
// The hosts with the native macro worker. Elsewhere macros run in the
// interpreter and asking for the native engine is an error. A Linux host needs
// glibc 2.34 to start a worker that inherits no other descriptor.
#if defined(__APPLE__) || (defined(__linux__) && defined(__GLIBC__) &&         \
                           (__GLIBC__ * 100 + __GLIBC_MINOR__) >= 234)
constexpr bool nativeEngine = true;
#else
constexpr bool nativeEngine = false;
#endif
bool cacheEnabled = true;
std::atomic<bool> savingAllowed{true};
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
long long micros(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t)
      .count();
}
#if defined(__APPLE__) || defined(__linux__)
// Producer bytes are authorized only by the private driver, in a
// different directory and HMAC domain from executable library records.
std::string proofKey(std::string_view input, std::string_view variant = {}) {
  const auto &env = cachedLibraryEnvironment();
  if (!env || env->image.hash.size() != 64 || input.empty())
    return {};
  detail::IdentityBuilder key;
  key.add("format", "gti-producer-v2");
  // Within a stable locator, a shared store can retain several versions
  // (e.g. switching a configuration flag and back). The signed record
  // always carries the full evidence too. Projects still own one slot.
  if (!variant.empty())
    key.add("version", variant);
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
// The query is binary and the instance can contain paths. Only log digests,
// never the authentication tag, private binding, or record contents.
void traceProof(const char *op, const char *scope, const char *result,
                std::string_view query, std::string_view instance,
                const saved::Store *store = nullptr) {
  if (!std::getenv("GTI_TRACE_MACRO_PROOFS"))
    return;
  Sha256 q, i;
  q.update(query);
  i.update(instance);
  std::fprintf(stderr,
               "macro-proof-store op=%s scope=%s result=%s query=%s "
               "instance=%s slot=%s\n",
               op, scope, result, q.finishHex().c_str(), i.finishHex().c_str(),
               store && store->available() ? store->name().c_str() : "-");
}
std::string readProof(std::string_view key, std::string_view instance,
                      MacroProofAccess::Reach reach) {
  using Reach = MacroProofAccess::Reach;
  if (reach != Reach::Shared && reach != Reach::Project)
    return {};
  // Only a process that already counts as having used an earlier build's
  // records looks at project proofs. The answer never changes back, so
  // nothing it derives from one can reach the shared proofs.
  if (reach == Reach::Project && ProjectRecords::ownOnly()) {
    traceProof("read", "project", "own-only", key, instance);
    return {};
  }
  const bool shared = reach == Reach::Shared;
  auto store =
      shared ? saved::Store(proofKey(key, instance), saved::Record::Producer)
             : projectProof(key, instance, false);
  std::string bytes;
  const bool hit = store.available() &&
                   store.read(64u << 20, bytes) == saved::Store::Lookup::Hit;
  traceProof("read", shared ? "shared" : "project",
             hit ? "hit" : store.failureReason(), key, instance, &store);
  return bytes;
}
const MacroProofAccess proofAccess{
    []() { return cacheEnabled && !std::getenv("GTI_MACRO_DISABLE_CACHE"); },
    [](std::string_view key, std::string_view instance) {
      using Reach = MacroProofAccess::Reach;
      auto bytes = readProof(key, instance, Reach::Shared);
      if (bytes.empty())
        bytes = readProof(key, instance, Reach::Project);
      return bytes;
    },
    [](std::string_view key, std::string_view instance, std::string_view bytes,
       MacroProofAccess::Reach reach) {
      const bool shared = reach == MacroProofAccess::Reach::Shared;
      const char *scope = shared ? "shared" : "project";
      if (!savingAllowed || reach == MacroProofAccess::Reach::None) {
        traceProof("write", scope, "disabled", key, instance);
        return;
      }
      auto store = shared ? saved::Store(proofKey(key, instance),
                                         saved::Record::Producer)
                          : projectProof(key, instance, true);
      const bool published = store.available() && store.publish(bytes, {});
      traceProof("write", scope, published ? "saved" : store.failureReason(),
                 key, instance, &store);
    },
    []() {
      using Reach = MacroProofAccess::Reach;
      // Sealing a proof is work too: none is made that write() would drop.
      if (!savingAllowed)
        return Reach::None;
      return ProjectRecords::ownOnly()             ? Reach::Shared
             : ProjectRecords::directory().empty() ? Reach::None
                                                   : Reach::Project;
    },
    readProof};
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
// A connected pair for one worker's channel. Both ends are close-on-exec
// from creation on Linux, so a process the compiler forks on another thread
// (a linker, a tool) never inherits the compiler's end: a worker sees EOF as
// soon as the compiler dies. macOS has no SOCK_CLOEXEC; there the flag is set
// right after, and a worker still notices a dead compiler by its parent check.
void channelPair(int pair[2]) {
#ifdef __linux__
  require(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
#else
  require(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  require(!fcntl(pair[0], F_SETFD, FD_CLOEXEC) &&
          !fcntl(pair[1], F_SETFD, FD_CLOEXEC));
#endif
}
// A one-shot worker gets its image on fd 4; a resident worker (no image)
// receives each image's path in a Load frame.
void launch(Child &child, int socket, int image, bool resident = false) {
  // Move sources above both reserved destinations before adding dup actions.
  // A resident worker has no image descriptor.
  std::optional<FD> library;
  if (!resident)
    library.emplace(fcntl(image, F_DUPFD_CLOEXEC, 5));
  FD transport(fcntl(socket, F_DUPFD_CLOEXEC, 5));
  Actions a;
  require((resident || !posix_spawn_file_actions_adddup2(&a.files, library->fd,
                                                         imageFile)) &&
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
  char residentMode[] = "--internal-procedural-worker-resident";
  char residentValidating[] =
      "--internal-procedural-worker-resident-validating";
  const bool checking = validatingServices();
  char *argv[] = {exe.data(),
                  resident ? (checking ? residentValidating : residentMode)
                           : (checking ? validating : mode),
                  nullptr};
  // The worker's environment is empty, except that validation turns on the
  // allocator's fill of new and freed memory, so a read of memory a request
  // did not write sees a pattern rather than zeros or an earlier request's
  // bytes.
#ifdef __APPLE__
  char scribble[] = "MallocScribble=1", prescribble[] = "MallocPreScribble=1";
  char *filled[] = {scribble, prescribble, nullptr};
#else
  char perturb[] = "MALLOC_PERTURB_=165";
  char *filled[] = {perturb, nullptr};
#endif
  char *empty[] = {nullptr};
  char **env = checking ? filled : empty;
  pid_t pid = 0;
  if (int error = posix_spawn(&pid, exe.c_str(), &a.files, &a.attr, argv, env))
    throw ProceduralHostUnavailable(
        std::string("cannot start procedural worker: ") + std::strerror(error));
  child.pid = pid;
}
// No path or compiler inputs via argv, environment or stdin. Require a live
// compiler parent running this executable and the inherited local transport
// connected to it. Returns the parent.
pid_t checkParent() {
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
  return parent;
}
void serve() {
  const auto parent = checkParent();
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
  verifyMapped(where.dli_fbase, bytes);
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

// A resident worker: serves many requests, one at a time, for its parent
// compiler only, until the parent closes the channel or exits. Frames:
//   L <digest> <symbol> <path>  load the image at path (made by the parent,
//                               a fresh private directory per load)
//   E <request>                 execute one request on a loaded image
//   U <digest>                  unload; answers "unloaded" or "retained"
// Each frame keeps the checks of a one-shot worker. Any failed check or
// unexpected frame ends the worker, and the compiler treats it as dead.
//
// No parent-death signal: on Linux it is sent when the thread that started
// the worker exits, not the compiler, and the compiler starts workers from
// short-lived threads. A worker ends on EOF from the channel (only the
// compiler holds the other end) or when its parent changes, checked at least
// once a second while idle. In the middle of a request it ends at its next
// read or write.
void serveResident() {
  const auto parent = checkParent();
#ifdef __APPLE__
  {
    int yes = 1;
    require(!setsockopt(channel, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)));
  }
#endif
  struct Loaded {
    void *handle;
    macro_abi::Entry entry;
    std::string path, symbol;
  };
  std::map<std::string, Loaded> loaded;
  // Every name this worker ever loaded from. A load never reuses a name,
  // so no loader can answer a new load with an earlier image by its name.
  std::set<std::string> names;
  for (;;) {
    pollfd p{channel, POLLIN, 0};
    const int ready = poll(&p, 1, 1000);
    if (getppid() != parent)
      return;
    if (ready < 0 && errno == EINTR)
      continue;
    require(ready >= 0);
    if (!ready)
      continue;
    char first;
    const auto peeked = recv(channel, &first, 1, MSG_PEEK | MSG_DONTWAIT);
    if (peeked == 0)
      return; // The compiler closed the channel.
    if (peeked < 0 && (errno == EINTR || errno == EAGAIN))
      continue;
    require(peeked == 1);
    Pipe io(channel);
    const auto frame = io.read();
    require(getppid() == parent && frame.size() >= 2 && frame[1] == '\n');
    const std::string_view body = std::string_view(frame).substr(2);
    if (frame[0] == 'L') {
      const auto a = body.find('\n');
      require(a == 64);
      const auto b = body.find('\n', a + 1);
      require(b != body.npos);
      const std::string image(body.substr(0, a));
      const std::string symbol(body.substr(a + 1, b - a - 1));
      const std::string path(body.substr(b + 1));
      require(!loaded.contains(image) && !path.empty() && path[0] == '/' &&
              names.insert(path).second);
      FD file(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
      struct stat st{};
      require(!fstat(file.fd, &st) && S_ISREG(st.st_mode) &&
              st.st_uid == geteuid() && st.st_size > 0 &&
              static_cast<Word>(st.st_size) <= maxBytes);
      std::string bytes(st.st_size, '\0');
      require(pread(file.fd, bytes.data(), bytes.size(), 0) == st.st_size &&
              digest(bytes) == image);
      verifyImage(bytes, symbol);
      auto start = Clock::now();
      void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
      require(handle);
      auto entry =
          reinterpret_cast<macro_abi::Entry>(dlsym(handle, symbol.c_str()));
      require(entry);
      Dl_info where{};
      require(dladdr(reinterpret_cast<const void *>(entry), &where) &&
              where.dli_fname != nullptr);
      void *owner =
          dlopen(where.dli_fname, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
      const bool same = owner == handle;
      if (owner)
        require(!dlclose(owner));
      require(same);
      // By content: the mapped image is the one just verified.
      verifyMapped(where.dli_fbase, bytes);
      loaded.emplace(image, Loaded{handle, entry, path, symbol});
      io.write(std::to_string(micros(start)));
    } else if (frame[0] == 'E') {
      const auto q = Request::decode(body);
      const auto it = loaded.find(q.image);
      // The request's own entry, as a one-shot worker looks it up.
      require(it != loaded.end() && it->second.symbol == q.symbol);
      const auto start = Clock::now();
      auto response = execute(
          q, it->second.entry,
          [&](std::string_view query) {
            io.write(query);
            return io.read();
          },
          validatingServices());
      io.write(std::to_string(micros(start)));
      io.write(response.encode(digest(body)));
    } else if (frame[0] == 'U') {
      const auto it = loaded.find(std::string(body));
      require(it != loaded.end());
      require(!dlclose(it->second.handle));
      // dlclose need not unmap. Unloaded only when the loader no longer
      // knows the image by its name; otherwise the parent retires this
      // worker.
      void *still = dlopen(it->second.path.c_str(), RTLD_NOW | RTLD_NOLOAD);
      if (still)
        dlclose(still);
      loaded.erase(it);
      io.write(still ? "retained" : "unloaded");
    } else {
      require(false);
    }
  }
}

long long duration(const std::string &s) {
  auto n = std::stoll(s);
  require(n >= 0 && n <= 30000000 && std::to_string(n) == s);
  return n;
}
// Leftovers of killed compilers, not of this one: once per process.
void sweepAbandonedLinks() {
  static std::once_flag swept;
  std::call_once(swept, [] {
    std::error_code none;
    const auto temporary = std::filesystem::temp_directory_path(none);
    if (!none)
      saved::removeAbandonedLinks(temporary.c_str());
  });
}
// Resident libraries (RFC 0020 Phase 5). GTI_MACRO_RESIDENT=on (default),
// off (a fresh worker and compilation for every request) or compare (resident,
// and every request also emitted, linked and run on a fresh worker, which must
// give the same image and the same reply).
enum class Resident { Off, On, Compare };
Resident residentMode = Resident::On;
// Where GTI_TEST_PROCEDURAL_RESIDENT_KILL stops a worker.
enum class KillPoint { Reply, Query, Between };
struct ResidentLimits {
  unsigned workers = 1, libraries = 64, idleSeconds = 60;
  Word bytes = Word(256) << 20;
  // Test hooks, read only under GTI_COMPILER_VALIDATION (inert otherwise):
  // SIGKILL the worker at a point of this resident execution of the process
  // (one-based, zero is off); hold every compilation, and every answer to a
  // service query, for this many milliseconds.
  unsigned killAt = 0;
  KillPoint killPoint = KillPoint::Reply;
  unsigned compileDelay = 0, queryDelay = 0;
} residentLimits;
struct ResidentTotals {
  std::atomic<std::uint64_t> produced{0}, compilations{0}, storeHits{0},
      loads{0}, hits{0}, executions{0}, evictions{0}, retries{0}, starts{0},
      retirements{0}, deaths{0}, unloads{0};
} residentTotals;
// The per-process summary (under GTI_TRACE_MACRO_UNITS): after each
// eviction and at exit.
void residentSummary() {
  if (!std::getenv("GTI_TRACE_MACRO_UNITS"))
    return;
  const auto &t = residentTotals;
  std::fprintf(
      stderr,
      "macro-resident summary compilations=%llu links=%llu "
      "loads=%llu resident_hits=%llu store_hits=%llu "
      "executions=%llu evictions=%llu workers_started=%llu "
      "worker_deaths=%llu retries=%llu\n",
      (unsigned long long)t.compilations.load(),
      (unsigned long long)t.compilations.load(),
      (unsigned long long)t.loads.load(), (unsigned long long)t.hits.load(),
      (unsigned long long)t.storeHits.load(),
      (unsigned long long)t.executions.load(),
      (unsigned long long)t.evictions.load(),
      (unsigned long long)t.starts.load(), (unsigned long long)t.deaths.load(),
      (unsigned long long)t.retries.load());
}
// One verified image, shared by every request for its library key in this
// process. Its bytes never change.
struct ResidentImage {
  // key: the resident table's key (residentIdentity); library: the
  // library key when the request computed one, else "unavailable".
  std::string bytes, digest, key, library = "unavailable";
  // The table's serial for this image, never reused in the process.
  std::uint64_t generation = 0;
  bool saved = false;
  // Compiled here and not yet saved: the first request it served completely
  // publishes it, as a one-shot worker's image is published.
  mutable std::atomic<bool> unpublished{false};
};
// A load's own private directory and file, the layout of a link directory
// (gti-macro-XXXXXX/helper.*), so the abandoned-link sweep covers a killed
// compiler's. A name is never reused while its library is loaded: the
// directory lives until the library is confirmed unloaded or its worker is
// dead.
struct ImageFile {
  std::string directory, path;
};
ImageFile writeImageFile(std::string_view bytes) {
  ImageFile file;
  file.directory = privateMacroDirectory();
#ifdef __APPLE__
  file.path = file.directory + "/helper.dylib";
#else
  file.path = file.directory + "/helper.so";
#endif
  const int fd =
      open(file.path.c_str(),
           O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
  bool written = fd >= 0;
  for (size_t at = 0; written && at < bytes.size();) {
    const auto n = ::write(fd, bytes.data() + at, bytes.size() - at);
    if (n < 0 && errno == EINTR)
      continue;
    written = n > 0;
    if (written)
      at += n;
  }
  if (fd >= 0)
    ::close(fd);
  if (!written || file.path.find('\n') != std::string::npos) {
    ::unlink(file.path.c_str());
    ::rmdir(file.directory.c_str());
    throw ProceduralHostUnavailable("cannot stage a native macro image");
  }
  return file;
}
void removeImageFile(const ImageFile &file) {
  ::unlink(file.path.c_str());
  ::rmdir(file.directory.c_str());
}
struct ResidentWorker {
  Child proc;
  int fd = -1;
  // A serial never reused in the process, beside the pid.
  std::uint64_t serial = 0;
  // The pid it was started with, for traces after it is reaped.
  int pid = -1;
  bool busy = false, dead = false;
  Clock::time_point idle = Clock::now();
  // Loaded images by digest, with their files and generations.
  struct Loaded {
    ImageFile file;
    std::uint64_t generation;
    std::string key, library;
  };
  std::map<std::string, Loaded> loaded;
  // Kills and reaps the worker, then removes its files: no image file
  // outlives the process that could have mapped it.
  ~ResidentWorker() {
    if (fd >= 0)
      ::close(fd);
    if (proc.pid > 0) {
      kill(proc.pid, SIGKILL);
      int status = 0;
      while (waitpid(proc.pid, &status, 0) < 0 && errno == EINTR) {
      }
      proc.pid = -1;
    }
    for (const auto &[image, load] : loaded)
      removeImageFile(load.file);
  }
};
// A compilation ended without a result or a failure of its own. A request
// that waited for it compiles the macro itself.
struct ProducerGone {};
class ResidentHost;
// What one request holds of the resident state: its table entry, the
// compilation others may wait for, and its worker. The destructor gives all of
// it back, so a request that ends in any way settles what it started, and a
// wait needs no clock. See ClaimsOwner.
struct Claims {
  ResidentHost &host;
  const std::string key;
  const Word id;
  const bool trace;
  std::uint64_t entry = 0;
  std::optional<std::promise<std::shared_ptr<const ResidentImage>>> producing;
  ResidentWorker *worker = nullptr;
  Claims(ResidentHost &host, std::string key, Word id, bool trace)
      : host(host), key(std::move(key)), id(id), trace(trace) {}
  Claims(const Claims &) = delete;
  ~Claims();
};
// Owns what a request must give back. An exception of any type runs this
// destructor. A crash that an editor recovers from (runGuarded) abandons the
// stack without unwinding it, so the object is on the heap and the recovery
// context deletes it instead.
template <class T> class Owned {
  T *object;
  llvm::CrashRecoveryContextCleanupRegistrar<
      T, llvm::CrashRecoveryContextDeleteCleanup<T>>
      recovery;

public:
  explicit Owned(T *owned) : object(owned), recovery(owned) {}
  Owned(const Owned &) = delete;
  ~Owned() {
    recovery.unregister();
    delete object;
  }
  T *operator->() const { return object; }
  T &operator*() const { return *object; }
};
using ClaimsOwner = Owned<Claims>;
// A value the first caller makes and later ones share. Callers that come while
// it is made wait for it, for as long as its maker lives or until they are
// cancelled. A maker that ends in any way without a value, also in a crash
// the thread recovers from, gives its turn back, and a waiter makes the value
// itself. No lock is held while the value is made or a caller is asked whether
// it is cancelled.
template <class T> class Once {
  std::mutex mutex;
  std::condition_variable changed;
  std::shared_ptr<const T> value;
  bool making = false;
  struct Turn {
    std::shared_ptr<Once> once;
    bool mine = false;
    ~Turn() {
      if (!mine)
        return;
      {
        const std::lock_guard lock(once->mutex);
        once->making = false;
      }
      once->changed.notify_all();
    }
  };

public:
  static std::shared_ptr<const T> get(const std::shared_ptr<Once> &once,
                                      const std::function<bool()> &cancelled,
                                      const std::function<T()> &make) {
    const Owned<Turn> turn(new Turn{once});
    for (;;) {
      {
        std::unique_lock lock(once->mutex);
        if (once->making)
          once->changed.wait_for(lock, 20ms);
        if (once->value)
          return once->value;
        if (!once->making) {
          once->making = turn->mine = true;
          break;
        }
      }
      if (cancelled && cancelled())
        throw SyntaxError("Syntax request cancelled.");
    }
    auto made = std::make_shared<const T>(make());
    const std::lock_guard lock(once->mutex);
    return once->value = std::move(made);
  }
};
// The compiler process's resident state: the image table (one compilation in
// flight per key) and its own workers. Nothing is shared with another
// process; it starts empty in every process and its workers end with it.
// Tests: run once by the next request that finds its key's image ready,
// after its lookup and before it takes the image.
std::mutex residentLookupMutex;
std::function<void()> residentLookupHold;
std::function<void()> takeLookupHold() {
  const std::lock_guard lock(residentLookupMutex);
  return std::exchange(residentLookupHold, nullptr);
}
class ResidentHost {
  struct Entry {
    std::shared_future<std::shared_ptr<const ResidentImage>> image;
    std::uint64_t used = 0, serial = 0;
    // Requests that looked this entry up and have not let it go, counted
    // under the mutex from the lookup on: an entry with holders is active.
    unsigned holders = 0;
    Word size = 0;
    bool ready = false;
  };
  std::mutex mutex;
  std::condition_variable freed;
  std::map<std::string, Entry> table;
  Word tableBytes = 0;
  std::uint64_t clock = 0, generations = 0, serials = 0, entries = 0;
  unsigned executions = 0;
  std::vector<std::unique_ptr<ResidentWorker>> workers;

  static void worker(bool trace, Word id, const char *event, const char *reason,
                     const ResidentWorker &w) {
    if (trace)
      std::fprintf(stderr,
                   "macro-resident worker request=%llu event=%s reason=%s "
                   "pid=%d serial=%llu\n",
                   static_cast<unsigned long long>(id), event, reason, w.pid,
                   static_cast<unsigned long long>(w.serial));
  }
  static void evict(bool trace, Word id, std::string_view key,
                    std::string_view library, std::uint64_t generation,
                    const char *where, const char *reason,
                    const ResidentWorker *w, const char *result) {
    if (trace)
      std::fprintf(stderr,
                   "macro-resident evict request=%llu key=%.*s library=%.*s "
                   "generation=%llu where=%s reason=%s active=0 pid=%d "
                   "serial=%llu result=%s\n",
                   static_cast<unsigned long long>(id), int(key.size()),
                   key.data(), int(library.size()), library.data(),
                   static_cast<unsigned long long>(generation), where, reason,
                   w ? w->pid : -1,
                   static_cast<unsigned long long>(w ? w->serial : 0), result);
  }
  std::unique_ptr<ResidentWorker> start() {
    int pair[2];
    channelPair(pair);
    FD child(pair[1]);
    auto worker = std::make_unique<ResidentWorker>();
    worker->fd = pair[0];
#ifdef __APPLE__
    int yes = 1;
    require(
        !setsockopt(worker->fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)));
#endif
    launch(worker->proc, child.fd, -1, true);
    worker->serial = ++serials;
    worker->pid = worker->proc.pid;
    return worker;
  }
  // Digests no table entry holds: a worker unloads them when next idle.
  std::vector<std::string> stale(const ResidentWorker &worker) {
    std::vector<std::string> found;
    for (const auto &[image, load] : worker.loaded) {
      const bool live = std::ranges::any_of(table, [&](const auto &entry) {
        return entry.second.ready && entry.second.image.get()->digest == image;
      });
      if (!live)
        found.push_back(image);
    }
    return found;
  }
  // Unloads from a worker this thread holds busy. False when the worker
  // must be retired: it did not unload (the loader kept the image) or failed.
  // Whether the worker has ended (and is reaped). Under the lock or with
  // the worker held busy.
  static bool ended(ResidentWorker &worker) {
    if (worker.proc.pid <= 0)
      return true;
    int status = 0;
    if (waitpid(worker.proc.pid, &status, WNOHANG) != worker.proc.pid)
      return false;
    worker.proc.pid = -1;
    return true;
  }
  bool unload(ResidentWorker &worker, const std::vector<std::string> &images,
              Word id, bool trace) {
    try {
      for (const auto &image : images) {
        Pipe pipe(worker.fd);
        pipe.closed = [&] { worker.proc.ended(pipe); };
        pipe.write("U\n" + image);
        const auto answer = pipe.read();
        ResidentWorker::Loaded load;
        {
          const std::lock_guard lock(mutex);
          auto it = worker.loaded.find(image);
          require(it != worker.loaded.end());
          load = it->second;
          if (answer == "unloaded")
            worker.loaded.erase(it);
        }
        evict(trace, id, load.key, load.library, load.generation, "worker",
              "bound", &worker, answer.c_str());
        if (answer != "unloaded")
          return false;
        ++residentTotals.unloads;
        removeImageFile(load.file);
      }
      return true;
    } catch (const std::exception &) {
      return false;
    }
  }
  // Under the lock. Its loaded images go with it (reason=death unless the
  // worker was retired in good order).
  void retire(ResidentWorker *worker, const char *reason, bool death, Word id,
              bool trace) {
    auto it = std::ranges::find_if(
        workers, [&](const auto &w) { return w.get() == worker; });
    require(it != workers.end());
    ResidentHost::worker(trace, id, "retire", reason, *worker);
    for (const auto &[image, load] : worker->loaded)
      evict(trace, id, load.key, load.library, load.generation, "worker",
            death ? "death" : "retired", worker, "dropped");
    if (death)
      ++residentTotals.deaths;
    workers.erase(it);
    ++residentTotals.retirements;
  }

public:
  std::shared_ptr<const ResidentImage>
  image(Claims &claims,
        const std::function<std::shared_ptr<ResidentImage>()> &produce,
        const std::function<bool()> &cancelled, bool &produced, bool &waited) {
    for (;;) {
      std::shared_future<std::shared_ptr<const ResidentImage>> future;
      bool ready = false;
      {
        const std::lock_guard lock(mutex);
        auto [it, inserted] = table.try_emplace(claims.key);
        if (inserted) {
          it->second.image = claims.producing.emplace().get_future().share();
          it->second.serial = ++entries;
        } else if (!it->second.ready)
          waited = true;
        ready = it->second.ready;
        future = it->second.image;
        it->second.used = ++clock;
        ++it->second.holders;
        claims.entry = it->second.serial;
      }
      if (claims.producing) {
        std::shared_ptr<ResidentImage> image;
        try {
          // Set only under validation (configureResident) or by a test.
          if (residentLimits.compileDelay)
            std::this_thread::sleep_for(
                std::chrono::milliseconds(residentLimits.compileDelay));
          image = produce();
        } catch (const std::exception &) {
          settle(claims, std::current_exception());
          throw;
        }
        {
          const std::lock_guard lock(mutex);
          auto &entry = table.at(claims.key);
          entry.ready = true;
          entry.size = image->bytes.size();
          tableBytes += entry.size;
          image->key = claims.key;
          image->generation = ++generations;
        }
        claims.producing->set_value(image);
        claims.producing.reset();
        produced = true;
        ++residentTotals.produced;
        return image;
      }
      if (ready)
        if (auto hold = takeLookupHold())
          hold();
      // For as long as the producer lives: it settles the result however it
      // ends. Only a cancelled request leaves earlier.
      while (future.wait_for(20ms) != std::future_status::ready)
        if (cancelled && cancelled())
          throw SyntaxError("Syntax request cancelled.");
      try {
        return future.get();
      } catch (const SyntaxError &) {
        // The producing request was cancelled; this one was not.
        if (cancelled && cancelled())
          throw;
      } catch (const ProducerGone &) {
      }
    }
  }
  // Ends a compilation without an image: its entry goes, and everyone who
  // waits gets `outcome`.
  void settle(Claims &claims, std::exception_ptr outcome) {
    {
      const std::lock_guard lock(mutex);
      table.erase(claims.key);
    }
    claims.entry = 0;
    claims.producing->set_exception(std::move(outcome));
    claims.producing.reset();
  }
  // The request that looked up `serial` lets its entry go.
  void let(const std::string &key, std::uint64_t serial) {
    const std::lock_guard lock(mutex);
    auto it = table.find(key);
    if (it != table.end() && it->second.serial == serial) {
      require(it->second.holders > 0);
      --it->second.holders;
    }
  }
  // Drops a key's image when it is the one given (a saved image that failed).
  void forget(const std::string &key,
              const std::shared_ptr<const ResidentImage> &image, Word id,
              bool trace) {
    const std::lock_guard lock(mutex);
    auto it = table.find(key);
    if (it != table.end() && it->second.ready &&
        it->second.image.get() == image) {
      evict(trace, id, key, image->library, image->generation, "table",
            "retired", nullptr, "dropped");
      tableBytes -= it->second.size;
      table.erase(it);
    }
  }
  ResidentWorker *acquire(const std::string &image,
                          const std::function<bool()> &cancelled, Word id,
                          bool trace) {
    std::unique_lock lock(mutex);
    for (;;) {
      // An idle worker that ended (killed from outside) is dropped here,
      // before any request is sent to it; one past the idle limit too.
      for (size_t i = 0; i < workers.size();) {
        auto &w = *workers[i];
        if (!w.busy && !w.dead && w.proc.pid > 0) {
          int status = 0;
          if (waitpid(w.proc.pid, &status, WNOHANG) == w.proc.pid) {
            w.proc.pid = -1;
            w.dead = true;
          }
        }
        if (!w.busy && w.dead)
          retire(&w, "exited", true, id, trace);
        else if (!w.busy && residentLimits.idleSeconds &&
                 Clock::now() - w.idle >=
                     std::chrono::seconds(residentLimits.idleSeconds))
          retire(&w, "idle", false, id, trace);
        else
          ++i;
      }
      ResidentWorker *best = nullptr;
      for (auto &w : workers)
        if (!w->busy) {
          if (w->loaded.contains(image)) {
            best = w.get();
            break;
          }
          if (!best)
            best = w.get();
        }
      if (!best && workers.size() < residentLimits.workers) {
        workers.push_back(start());
        best = workers.back().get();
        ++residentTotals.starts;
        worker(trace, id, "start", "demand", *best);
      }
      if (best) {
        best->busy = true;
        return best;
      }
      freed.wait_for(lock, 20ms);
      if (cancelled && cancelled())
        throw SyntaxError("Syntax request cancelled.");
    }
  }
  // The kill hook between requests: an idle worker ends, and the next
  // request finds it gone.
  void stop(ResidentWorker *worker) {
    const std::lock_guard lock(mutex);
    if (std::ranges::none_of(
            workers, [&](const auto &w) { return w.get() == worker; }) ||
        worker->busy || worker->proc.pid <= 0)
      return;
    ::kill(worker->proc.pid, SIGKILL);
    int status = 0;
    while (waitpid(worker->proc.pid, &status, 0) < 0 && errno == EINTR) {
    }
    worker->proc.pid = -1;
    worker->dead = true;
  }
  bool holds(ResidentWorker &worker, const std::string &image) {
    const std::lock_guard lock(mutex);
    return worker.loaded.contains(image);
  }
  // Recorded before the Load frame is sent, so the file goes with the
  // worker whatever happens to it.
  void loading(ResidentWorker &worker, const ResidentImage &image,
               ImageFile file) {
    const std::lock_guard lock(mutex);
    require(
        worker.loaded
            .emplace(image.digest,
                     ResidentWorker::Loaded{std::move(file), image.generation,
                                            image.key, image.library})
            .second);
  }
  // Counts this resident execution; whether the kill hook stops it at
  // `point`. Only under validation.
  unsigned count() {
    const std::lock_guard lock(mutex);
    return ++executions;
  }
  static bool stopAt(unsigned execution, KillPoint point) {
    return residentLimits.killAt && validatingServices() &&
           execution == residentLimits.killAt &&
           residentLimits.killPoint == point;
  }
  void release(ResidentWorker *worker, bool keep, const char *reason, Word id,
               bool trace) {
    if (keep) {
      // Unload what the table no longer holds before anyone else uses it.
      std::vector<std::string> images;
      {
        const std::lock_guard lock(mutex);
        images = stale(*worker);
      }
      keep = unload(*worker, images, id, trace);
      if (!keep)
        reason = "unload-failed";
    }
    // A death only when the worker process ended; a worker retired for a
    // request's outcome or a kept image is alive until killed here.
    const bool death = !keep && ended(*worker);
    if (!keep && death && std::string_view(reason) == "unload-failed")
      reason = "died";
    else if (!keep && !death && std::string_view(reason) == "unload-failed")
      reason = "retained";
    const std::lock_guard lock(mutex);
    if (keep) {
      worker->busy = false;
      worker->idle = Clock::now();
    } else
      retire(worker, reason, death, id, trace);
    freed.notify_all();
  }
  // Evicts least recently used inactive images until the table is within its
  // bounds, then unloads them from idle workers. An image a request holds is
  // active and is never evicted; a worker executing a request is never sent
  // an unload. Returns how many images were evicted.
  unsigned trim(Word id, bool trace) {
    unsigned evicted = 0;
    std::vector<ResidentWorker *> idle;
    {
      const std::lock_guard lock(mutex);
      while (table.size() > residentLimits.libraries ||
             tableBytes > residentLimits.bytes) {
        auto victim = table.end();
        for (auto it = table.begin(); it != table.end(); ++it)
          if (it->second.ready && it->second.holders == 0 &&
              (victim == table.end() || it->second.used < victim->second.used))
            victim = it;
        if (victim == table.end())
          break;
        evict(trace, id, victim->first, victim->second.image.get()->library,
              victim->second.image.get()->generation, "table", "bound", nullptr,
              "evicted");
        tableBytes -= victim->second.size;
        table.erase(victim);
        ++evicted;
        ++residentTotals.evictions;
      }
      if (evicted)
        for (auto &w : workers)
          if (!w->busy && !stale(*w).empty()) {
            w->busy = true;
            idle.push_back(w.get());
          }
    }
    for (auto *w : idle)
      release(w, true, nullptr, id, trace);
    if (evicted)
      residentSummary();
    return evicted;
  }
  // Tests: the resident memory of each live worker, in bytes.
  std::vector<std::uint64_t> memory() {
    const std::lock_guard lock(mutex);
    std::vector<std::uint64_t> sizes;
    for (const auto &w : workers) {
      if (w->proc.pid <= 0)
        continue;
#ifdef __APPLE__
      rusage_info_v2 info{};
      require(!proc_pid_rusage(w->proc.pid, RUSAGE_INFO_V2,
                               reinterpret_cast<rusage_info_t *>(&info)));
      sizes.push_back(info.ri_resident_size);
#else
      std::ifstream statm("/proc/" + std::to_string(w->proc.pid) + "/statm");
      std::uint64_t total = 0, resident = 0;
      require(bool(statm >> total >> resident));
      sizes.push_back(resident * std::uint64_t(sysconf(_SC_PAGESIZE)));
#endif
    }
    return sizes;
  }
  // Tests: back to the empty state of a new process. No request may run.
  void reset() {
    const std::lock_guard lock(mutex);
    require(
        std::ranges::none_of(workers, [](const auto &w) { return w->busy; }));
    workers.clear();
    table.clear();
    tableBytes = 0;
    executions = 0;
  }
  // At exit: idle workers are killed and their files removed. A worker busy
  // in another thread ends when this process does (its channel closes).
  void shutdown() {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock)
      return;
    std::erase_if(workers, [](const auto &w) { return !w->busy; });
  }
};
Claims::~Claims() {
  try {
    if (worker)
      host.release(worker, false, "stopped", id, trace);
    if (producing)
      host.settle(*this, std::make_exception_ptr(ProducerGone()));
    if (entry)
      host.let(key, entry);
  } catch (...) {
  }
}
// Tests: run once, on the next resident request after its request is sent,
// with the worker's pid; true when it killed the worker.
std::mutex residentHoldMutex;
std::function<bool(int)> residentHold;
std::function<bool(int)> takeResidentHold() {
  const std::lock_guard lock(residentHoldMutex);
  return std::exchange(residentHold, nullptr);
}
ResidentHost &residentHost() {
  static ResidentHost *host = [] {
    auto *made = new ResidentHost;
    std::atexit([] {
      residentHost().shutdown();
      if (residentTotals.executions)
        residentSummary();
    });
    return made;
  }();
  return *host;
}
// Tests: run once by the next request that prepares a unit, in its turn.
std::mutex preparationHoldMutex;
std::function<void()> preparationHold;
std::function<void()> takePreparationHold() {
  const std::lock_guard lock(preparationHoldMutex);
  return std::exchange(preparationHold, nullptr);
}
std::atomic<std::uint64_t> preparations{0};
// What a request needs from its unit before it runs: the plan and the
// identities made from it. One flight serves all requests for the same
// verified graph, even after eviction and restoration of the MIR. A refusal
// stays with its unit. Other failures give up the turn to the next request.
// Nothing here is stored outside the process.
class PreparedMacro {
public:
  // The plan for one request. Every request gets its own copy of a plan that
  // nothing has used, because using a plan numbers the types it meets.
  ProceduralLowering plan(std::shared_ptr<const VerifiedMacroUnit> unit) const {
    return pristine_.attached(std::move(unit));
  }
  const std::string &resident() const { return resident_; }
  // Made on first use, because it reads the compiler executable.
  std::optional<std::string>
  library(const std::shared_ptr<const VerifiedMacroUnit> &unit,
          const std::function<bool()> &cancelled) const {
    return *Once<std::optional<std::string>>::get(
        library_, cancelled, [&] { return libraryIdentity(plan(unit)); });
  }
  // `made`: whether this call made the plan; `wait`: microseconds spent
  // waiting for or making it.
  static std::shared_ptr<const PreparedMacro>
  of(const std::shared_ptr<const VerifiedMacroUnit> &unit,
     const std::function<bool()> &cancelled, bool &made, long long &wait);
  // The units whose preparation is kept, for tests.
  static size_t kept();

private:
  struct Outcome {
    std::shared_ptr<const PreparedMacro> macro;
    std::exception_ptr refusal;
  };
  using Flight = std::shared_ptr<Once<Outcome>>;
  struct Slot {
    std::weak_ptr<const VerifiedMacroUnit> unit;
    Flight outcome;
  };
  struct Plan {
    Flight outcome = std::make_shared<Once<Outcome>>();
    size_t bytes = 0;
    std::uint64_t used = 0;
  };
  struct Slots {
    std::mutex mutex;
    std::map<const VerifiedMacroUnit *, Slot> units;
    std::map<std::string, Plan> plans;
    size_t pruneAt = 64, bytes = 0;
    std::uint64_t clock = 0;

    // Hold no MIR here. Never evict a flight in progress or one still owned
    // by a live unit. Keep recent detached plans for reloaded proofs, bounded
    // independently of the resident image table and its worker processes.
    void trim() {
      const auto over = [&] {
        return plans.size() > 64 || bytes > (size_t(64) << 20);
      };
      if (units.size() < pruneAt && !over())
        return;
      std::erase_if(
          units, [](const auto &entry) { return entry.second.unit.expired(); });
      pruneAt = std::max<size_t>(64, 2 * units.size());
      while (over()) {
        auto victim = plans.end();
        for (auto it = plans.begin(); it != plans.end(); ++it)
          if (it->second.outcome.use_count() == 1 &&
              (victim == plans.end() || it->second.used < victim->second.used))
            victim = it;
        if (victim == plans.end())
          break;
        bytes -= victim->second.bytes;
        plans.erase(victim);
      }
    }
  };
  static Slots &slots() {
    static Slots all;
    return all;
  }
  explicit PreparedMacro(const ProceduralLowering &plan)
      : pristine_(plan.detached()), resident_(residentIdentity(plan)) {}
  ProceduralLowering pristine_;
  std::string resident_;
  std::shared_ptr<Once<std::optional<std::string>>> library_ =
      std::make_shared<Once<std::optional<std::string>>>();
};
size_t PreparedMacro::kept() {
  const std::lock_guard lock(slots().mutex);
  return slots().units.size();
}
std::shared_ptr<const PreparedMacro>
PreparedMacro::of(const std::shared_ptr<const VerifiedMacroUnit> &unit,
                  const std::function<bool()> &cancelled, bool &made,
                  long long &wait) {
  made = false;
  Flight prepared;
  auto &all = slots();
  require(unit != nullptr);
  const auto &binding = unit->planIdentity();
  {
    const std::lock_guard lock(all.mutex);
    auto &slot = all.units[unit.get()];
    if (slot.unit.lock() == unit) {
      prepared = slot.outcome;
    } else {
      // A new owner (possibly at an old address). The binding includes
      // exact IDs stored by the detached plan; the image key does not.
      if (binding.empty()) {
        prepared = std::make_shared<Once<Outcome>>();
      } else {
        auto &plan = all.plans[binding];
        plan.used = ++all.clock;
        prepared = plan.outcome;
      }
      slot = Slot{unit, prepared};
      all.trim();
    }
  }
  const auto start = Clock::now();
  const auto outcome = Once<Outcome>::get(prepared, cancelled, [&] {
    const StagedWorkScope planWork(true, StagedWorkPhase::Plan);
    made = true;
    ++preparations;
    if (auto hold = takePreparationHold())
      hold();
    try {
      return Outcome{std::shared_ptr<const PreparedMacro>(
                         new PreparedMacro(ProceduralLowering::macro(unit))),
                     nullptr};
    } catch (const BackendUnsupportedError &) {
      return Outcome{nullptr, std::current_exception()};
    }
  });
  if (made && !binding.empty()) {
    const size_t bytes =
        outcome->macro ? outcome->macro->pristine_.retainedBytes() : 0;
    const std::lock_guard lock(all.mutex);
    const auto it = all.plans.find(binding);
    if (it != all.plans.end() && it->second.outcome == prepared) {
      if (outcome->refusal)
        all.plans.erase(it);
      else {
        it->second.bytes = bytes;
        all.bytes += bytes;
        all.trim();
      }
    }
  }
  wait = micros(start);
  if (outcome->refusal)
    std::rethrow_exception(outcome->refusal);
  return outcome->macro;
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
  const auto began = start;
  bool prepared = false;
  long long preparation = 0;
  auto macro = PreparedMacro::of(unit, r.cancelled, prepared, preparation);
  auto plan = macro->plan(unit);
  if (steps == UINT64_MAX || plan.services().size() > maxEdges)
    throw std::runtime_error("unsupported worker budget or service count");
  const bool enabled =
      cacheEnabled && !inspection && !std::getenv("GTI_MACRO_DISABLE_CACHE");
  const bool traceKeys = std::getenv("GTI_TRACE_MACRO_LIBRARY_KEYS");
  const bool resident = residentMode != Resident::Off && !inspection;
  const auto key =
      enabled || traceKeys ? macro->library(unit, r.cancelled) : std::nullopt;
  long long emission = 0, link = 0, completion = 0;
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
  if (plan.scratchSize() > macro_abi::stackScratchWords)
    q.scratch = plan.scratchSize();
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
  // One conversation with a worker that holds the image: the input services
  // it asks for, its duration and its reply. Nothing reaches the caller's
  // request before complete() finishes the broker.
  struct Served {
    std::string reply;
    std::unique_ptr<InputBroker> broker;
    size_t queries = 0, serviceBytes = 0;
    long long serviceTime = 0, execution = 0, received = 0;
  };
  std::function<void()> onQuery;
  const auto converse = [&](Pipe &pipe) {
    Served s;
    s.broker = std::make_unique<InputBroker>(plan, r, q);
    auto message = pipe.read();
    // The versioned service frame starts with the binary protocol tag.
    // Only the terminal duration is ASCII decimal.
    while (!message.empty() &&
           static_cast<unsigned char>(message.front()) == protocol) {
      auto serviceStart = Clock::now();
      if (inspection)
        inspection->queries.push_back(message);
      if (onQuery)
        onQuery();
      auto answer = s.broker->answer(message);
      ++s.queries;
      s.serviceBytes += message.size() + answer.size();
      pipe.write(answer);
      s.serviceTime += micros(serviceStart);
      message = pipe.read();
    }
    s.execution = duration(message);
    auto reading = Clock::now();
    s.reply = pipe.read();
    s.received = micros(reading);
    return s;
  };
  struct Timing {
    long long ready = 0, loading = 0, sent = 0, transfer = 0;
    size_t sentBytes = 0;
  };
  // Whether a completed request saves what it made, decided once, at its last
  // cancellation check. So a cancelled request saves neither its library nor
  // its expansion.
  std::optional<bool> decided;
  const auto keeps = [&] {
    if (!decided)
      decided = savingAllowed && !(r.cancelled && r.cancelled());
    return *decided;
  };
  std::function<void()> saveExpansion;
  // Decodes and checks the reply, then publishes it to the caller. `served`
  // is set once the reply decoded: what fails after that is the request's
  // own outcome, which a fresh worker gives as well.
  const auto complete = [&](Served &s, const std::string &binding,
                            std::string_view bytes, const Timing &t,
                            bool *served) {
    const auto completing = Clock::now();
    auto response = Response::decode(s.reply, binding);
    if (served)
      *served = true;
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
    result = s.broker->finish(response, recording ? &observations : nullptr);
    if (trace && s.queries)
      std::fprintf(stderr,
                   "macro-input request=%llu queries=%zu observations=%llu "
                   "service_us=%lld bytes=%zu receipt=%s\n",
                   static_cast<unsigned long long>(q.id), s.queries,
                   static_cast<unsigned long long>(response.observations),
                   s.serviceTime, s.serviceBytes, response.receipt.c_str());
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
          response.edges.size(), result.execution.steps, emission, link,
          t.ready, t.loading, s.execution, t.sent, s.received, t.transfer,
          t.sentBytes, s.reply.size());
    completion = micros(completing);
    if (recording)
      saveExpansion = [&, response = std::move(response),
                       observations = std::move(observations)]() mutable {
        expansion->save(response, q, observations, {});
      };
  };
  // A fresh worker for this one request: it loads the image from `image`,
  // serves the request and exits.
  // `shadow`: compare mode's second run of a request, traced as its own
  // record so a request still has one macro-worker line.
  const auto oneShot = [&](int image, std::string_view bytes, Timing &t,
                           std::string &binding, bool shadow = false) {
    q.image = digest(bytes);
    auto raw = q.encode();
    binding = digest(raw);
    int pair[2];
    channelPair(pair);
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
    t.sent = micros(startup);
    t.sentBytes = raw.size();
    t.loading = duration(pipe.read());
    t.ready = micros(startup);
    if (trace)
      std::fprintf(stderr,
                   "%s request=%llu pid=%d parent=%d entry=%s "
                   "image=%s binding=%s\n",
                   shadow ? "macro-resident compare" : "macro-worker",
                   static_cast<unsigned long long>(q.id), proc.pid, getpid(),
                   q.symbol.c_str(), q.image.c_str(), binding.c_str());
    auto s = converse(pipe);
    proc.finish(pipe);
    t.transfer = micros(startup) - t.loading - s.execution;
    return s;
  };
  auto executeImage = [&](int image, std::string_view bytes) {
    Timing t;
    std::string binding;
    auto s = oneShot(image, bytes, t, binding);
    complete(s, binding, bytes, t, nullptr);
  };
  // Where the request's time went outside the worker, emission and link
  // (macro-native): every part of run() from its entry is in one field.
  const auto phases = [&](long long image, long long acquire,
                          long long exchange, long long after) {
    if (trace)
      std::fprintf(stderr,
                   "macro-phases request=%llu prepared=%u prepare_us=%lld "
                   "image_us=%lld acquire_us=%lld exchange_us=%lld "
                   "complete_us=%lld after_us=%lld total_us=%lld\n",
                   static_cast<unsigned long long>(q.id), unsigned(prepared),
                   preparation, image, acquire, exchange, completion, after,
                   micros(began));
  };
  if (resident) {
    // Resident: one compilation per library key in this process, run on a
    // long-lived worker of this process. See ResidentHost.
    auto &host = residentHost();
    const bool comparing = residentMode == Resident::Compare;
    const char *state = "resident";
    unsigned compiled = 0, loads = 0, hits = 0, retries = 0, evicted = 0;
    bool published = false;
    pid_t servedBy = -1;
    // The image this request runs: the producer of its key in this process
    // reads the persistent store or compiles; every other request waits for
    // that and shares it.
    const auto produce = [&]() -> std::shared_ptr<ResidentImage> {
      if (r.cancelled && r.cancelled())
        throw SyntaxError("Syntax request cancelled.");
      auto image = std::make_shared<ResidentImage>();
      if (key)
        image->library = *key;
      state = enabled ? "unavailable" : "disabled";
      if (store && store->available()) {
        std::string savedBytes;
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
            image->bytes = std::move(savedBytes);
            image->saved = true;
            state = "hit";
          } catch (const std::runtime_error &) {
            state = "invalid";
            store->quarantine();
          }
          break;
        }
      }
      if (!image->saved) {
        const StagedWorkScope imageWork(true, StagedWorkPhase::Image);
        start = Clock::now();
        auto object = ProceduralObject::emit(plan, nullptr);
        emission = micros(start);
        sweepAbandonedLinks();
        start = Clock::now();
        linkProcedural(object, nullptr,
                       [&](const auto &, std::string_view bytes) {
                         link = micros(start);
                         verifyImage(bytes, q.symbol);
                         image->bytes = std::string(bytes);
                       });
        require(!image->bytes.empty());
        compiled = 1;
        image->unpublished = store && store->available();
      }
      image->digest = digest(image->bytes);
      if (trace)
        std::fprintf(stderr, "macro-scratch request=%llu words=%zu\n",
                     static_cast<unsigned long long>(q.id), plan.scratchSize());
      return image;
    };
    const auto &residentKey = macro->resident();
    bool produced = false, waited = false;
    // The request's entry is active, never evicted, until it lets it go.
    const ClaimsOwner claims(new Claims(host, residentKey, q.id, trace));
    auto phase = Clock::now();
    std::shared_ptr<const ResidentImage> image =
        host.image(*claims, produce, r.cancelled, produced, waited);
    const auto imageTime = micros(phase);
    if (!produced)
      state = "resident";
    else if (image->saved)
      ++residentTotals.storeHits;
    q.image = image->digest;
    auto raw = q.encode();
    auto binding = digest(raw);
    // Compare mode: make the plan again from the unit (never the prepared
    // one), emit and link it (never the table or the store), run that image
    // on a one-shot worker, and require the same image and the same reply
    // byte for byte.
    const auto compareFresh = [&](const std::string &reply) {
      const auto fresh = ProceduralLowering::macro(unit);
      auto object = ProceduralObject::emit(fresh, nullptr);
      std::string freshReply;
      linkProcedural(
          object, nullptr, [&](const auto &path, std::string_view bytes) {
            verifyImage(bytes, q.symbol);
            if (digest(bytes) != image->digest)
              throw std::runtime_error(
                  "resident image differs from a fresh emission "
                  "of its producer");
            FD file(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
            Timing t;
            std::string freshBinding;
            auto s = oneShot(file.fd, bytes, t, freshBinding, true);
            require(freshBinding == binding);
            freshReply = std::move(s.reply);
          });
      if (freshReply != reply)
        throw std::runtime_error(
            "resident response differs from a fresh worker's");
    };
    auto *&worker = claims->worker;
    phase = Clock::now();
    worker = host.acquire(image->digest, r.cancelled, q.id, trace);
    const auto acquireTime = micros(phase);
    phase = Clock::now();
    long long exchangeTime = 0;
    bool served = false, injected = false;
    const auto execution = host.count();
    const auto workerSerial = worker->serial;
    try {
      Pipe pipe(worker->fd, r.cancelled, 30s);
      pipe.closed = [&] { worker->proc.ended(pipe); };
      pipe.check();
      servedBy = worker->proc.pid;
      Timing t;
      auto startup = Clock::now();
      if (!host.holds(*worker, image->digest)) {
        auto file = writeImageFile(image->bytes);
        const auto path = file.path;
        host.loading(*worker, *image, std::move(file));
        pipe.write("L\n" + image->digest + "\n" + q.symbol + "\n" + path);
        t.loading = duration(pipe.read());
        loads = 1;
      } else {
        hits = 1;
      }
      t.ready = micros(startup);
      // The validation kill hook at the reply: the worker is stopped before
      // the request is sent, so it cannot answer before the kill lands (a
      // reply read whole is used, and the kill would then reach the next
      // request instead). The request frame must fit the socket buffer: a
      // stopped worker reads nothing, so a larger frame would wait for the
      // pipe's timeout. The hook's requests are a few hundred bytes.
      const bool killAtReply =
          ResidentHost::stopAt(execution, KillPoint::Reply);
      if (killAtReply)
        kill(worker->proc.pid, SIGSTOP);
      pipe.write("E\n" + raw);
      t.sent = micros(startup);
      t.sentBytes = raw.size() + 2;
      if (auto hold = takeResidentHold())
        injected = hold(worker->proc.pid);
      if (killAtReply) {
        injected = true;
        kill(worker->proc.pid, SIGKILL);
      }
      // Validation hooks inside the exchange: hold or stop the worker at
      // its first service query.
      onQuery = [&] {
        if (residentLimits.queryDelay && validatingServices())
          std::this_thread::sleep_for(
              std::chrono::milliseconds(residentLimits.queryDelay));
        if (!injected && ResidentHost::stopAt(execution, KillPoint::Query)) {
          injected = true;
          kill(worker->proc.pid, SIGKILL);
        }
      };
      if (trace)
        std::fprintf(stderr,
                     "macro-worker request=%llu pid=%d parent=%d entry=%s "
                     "image=%s binding=%s resident=1\n",
                     static_cast<unsigned long long>(q.id), worker->proc.pid,
                     getpid(), q.symbol.c_str(), q.image.c_str(),
                     binding.c_str());
      auto s = converse(pipe);
      t.transfer = micros(startup) - t.loading - s.execution;
      if (comparing)
        compareFresh(s.reply);
      complete(s, binding, image->bytes, t, &served);
      onQuery = nullptr;
      exchangeTime = micros(phase);
    } catch (const std::exception &e) {
      onQuery = nullptr;
      const bool cancelled = r.cancelled && r.cancelled();
      host.release(worker, false, e.what(), q.id, trace);
      worker = nullptr;
      // Validation never retries (a resident failure fails the request),
      // except a kill the validation-only test hook injected.
      if (served || cancelled || comparing ||
          (validatingServices() && !injected)) {
        if (image->saved && !cancelled &&
            !dynamic_cast<const ProceduralHostUnavailable *>(&e)) {
          if (store)
            store->quarantine();
          host.forget(residentKey, image, q.id, trace);
        }
        throw;
      }
      // The worker died, broke the protocol or stalled before its reply
      // decoded. Nothing of that attempt reached the caller: run the request
      // again from its start on a fresh one-shot worker. This is a defect of
      // the resident worker and is always reported.
      const std::string reason = e.what();
      retries = 1;
      std::fprintf(stderr,
                   "gti: resident macro worker failed (%s); request %llu "
                   "retried on a fresh worker\n",
                   reason.c_str(), static_cast<unsigned long long>(q.id));
      if (trace)
        std::fprintf(stderr, "macro-resident retry request=%llu reason=%s\n",
                     static_cast<unsigned long long>(q.id), reason.c_str());
      auto file = writeImageFile(image->bytes);
      try {
        FD fd(open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        executeImage(fd.fd, image->bytes);
      } catch (const std::exception &again) {
        removeImageFile(file);
        if (image->saved && !(r.cancelled && r.cancelled()) &&
            !dynamic_cast<const ProceduralHostUnavailable *>(&again)) {
          if (store)
            store->quarantine();
          host.forget(residentKey, image, q.id, trace);
        }
        throw;
      }
      removeImageFile(file);
      loads = 1;
      hits = 0;
      servedBy = -1;
      std::fprintf(stderr,
                   "gti: resident macro defect: request %llu succeeded on a "
                   "fresh worker after: %s\n",
                   static_cast<unsigned long long>(q.id), reason.c_str());
    }
    if (!exchangeTime)
      exchangeTime = micros(phase); // the retry on a fresh worker included
    phase = Clock::now();
    if (worker) {
      auto *kept = std::exchange(worker, nullptr);
      host.release(kept, true, nullptr, q.id, trace);
      if (ResidentHost::stopAt(execution, KillPoint::Between))
        host.stop(kept);
    }
    // Publish a compiled image only after a request it served completed and
    // validated, as a one-shot worker's image is.
    if (keeps()) {
      if (image->unpublished.exchange(false) && store && store->available() &&
          proceduralLinker()->current())
        published = store->publish(image->bytes, {});
      if (saveExpansion)
        saveExpansion();
    }
    const auto generation = image->generation;
    image.reset();
    host.let(claims->key, std::exchange(claims->entry, 0));
    evicted = host.trim(q.id, trace);
    residentTotals.compilations += compiled;
    residentTotals.loads += loads;
    residentTotals.hits += hits;
    residentTotals.retries += retries;
    ++residentTotals.executions;
    if (trace)
      std::fprintf(
          stderr,
          "macro-library request=%llu key=%s state=%s compilations=%u "
          "links=%u loads=%u executions=1 published=%u "
          "resident_hits=%u evictions=%u resident_retries=%u "
          "worker=%d worker_serial=%llu generation=%llu waited=%u "
          "mode=%s resident_key=%s\n",
          static_cast<unsigned long long>(q.id),
          key ? key->c_str() : "unavailable", state, compiled, compiled, loads,
          unsigned(published), hits, evicted, retries, int(servedBy),
          static_cast<unsigned long long>(retries ? 0 : workerSerial),
          static_cast<unsigned long long>(generation), unsigned(waited),
          comparing ? "compare" : "on", residentKey.c_str());
    phases(imageTime, acquireTime, exchangeTime, micros(phase));
    return result;
  }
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
    std::optional<StagedWorkScope> imageWork(std::in_place, true,
                                             StagedWorkPhase::Image);
    start = Clock::now();
    auto object =
        ProceduralObject::emit(plan, inspection ? &inspection->ir : nullptr);
    emission = micros(start);
    if (inspection)
      inspection->object = object.bytes();
    sweepAbandonedLinks();
    start = Clock::now();
    linkProcedural(
        object, nullptr, [&](const auto &path, std::string_view bytes) {
          link = micros(start);
          verifyImage(bytes, q.symbol);
          imageWork.reset();
          FD image(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
          executeImage(image.fd, bytes);
          // Publish only after worker exit, response validation and the final
          // cancellation check. No compiler error is retried via an
          // interpreter.
          if (keeps() && store && store->available() &&
              proceduralLinker()->current())
            published = store->publish(bytes, {});
        });
  }
  if (saveExpansion && keeps())
    saveExpansion();
  if (trace)
    std::fprintf(stderr,
                 "macro-library request=%llu key=%s state=%s compilations=%u "
                 "links=%u loads=1 executions=1 published=%u\n",
                 static_cast<unsigned long long>(q.id),
                 key ? key->c_str() : "unavailable", state, unsigned(!hit),
                 unsigned(!hit), unsigned(published));
  phases(0, 0, 0, 0);
  return result;
}
#endif
MirProceduralEvaluation
evaluateNative(std::shared_ptr<const VerifiedMacroUnit> unit,
               MirProceduralRequest &r, size_t steps, size_t depth,
               uint64_t requestId, bool *replayed) {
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
    result.execution.detail = e.what();
    return result;
  } catch (const ProceduralImageDefect &e) {
    std::fprintf(stderr, "%s\n",
                 proceduralImageDefectReport(macro, e.what()).c_str());
    std::abort();
  } catch (const std::exception &e) {
    MirProceduralEvaluation result;
    result.unsupportedProgram =
        dynamic_cast<const BackendUnsupportedError *>(&e) != nullptr;
    result.hostFailed = !result.unsupportedProgram;
    result.execution.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.execution.detail = e.what();
    return result;
  }
}
// The analyzer's cancellation check may throw its own type to end the
// analysis. Inside the engine a check only answers: the engine then stops as
// for any failure, giving back its worker, table entry and files, and another
// request that waited for this one's compilation never sees the exception.
// What the check threw continues once the engine is done. Every check of a
// request is made on the request's own thread: the engine starts none.
class CancellationScope {
  MirProceduralRequest &request;
  std::function<bool()> check;
  std::exception_ptr thrown;

public:
  explicit CancellationScope(MirProceduralRequest &r)
      : request(r), check(r.cancelled) {
    if (check)
      request.cancelled = [this] {
        if (thrown)
          return true;
        try {
          return check();
        } catch (...) {
          thrown = std::current_exception();
          return true;
        }
      };
  }
  CancellationScope(const CancellationScope &) = delete;
  ~CancellationScope() { request.cancelled = check; }
  void rethrow() const {
    if (thrown)
      std::rethrow_exception(thrown);
  }
};
MirProceduralEvaluation runNative(std::shared_ptr<const VerifiedMacroUnit> unit,
                                  MirProceduralRequest &r, size_t steps,
                                  size_t depth, uint64_t requestId,
                                  bool *replayed) {
  const CancellationScope cancellation(r);
  auto result =
      evaluateNative(std::move(unit), r, steps, depth, requestId, replayed);
  cancellation.rethrow();
  return result;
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
std::vector<Response>
residentProbe(const std::vector<std::pair<std::string, std::string>> &images,
              Request q, bool unloadBetween) {
  ResidentWorker worker;
  {
    int pair[2];
    channelPair(pair);
    FD child(pair[1]);
    worker.fd = pair[0];
#ifdef __APPLE__
    int yes = 1;
    require(
        !setsockopt(worker.fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)));
#endif
    launch(worker.proc, child.fd, -1, true);
  }
  std::vector<Response> replies;
  std::string previous;
  for (const auto &[bytes, symbol] : images) {
    Pipe pipe(worker.fd);
    pipe.closed = [&] { worker.proc.ended(pipe); };
    if (unloadBetween && !previous.empty()) {
      pipe.write("U\n" + previous);
      require(pipe.read() == "unloaded");
      removeImageFile(worker.loaded.at(previous).file);
      worker.loaded.erase(previous);
    }
    q.image = digest(bytes);
    q.symbol = symbol;
    auto file = writeImageFile(bytes);
    const auto path = file.path;
    require(worker.loaded
                .emplace(q.image,
                         ResidentWorker::Loaded{std::move(file), 0, {}, {}})
                .second);
    pipe.write("L\n" + q.image + "\n" + symbol + "\n" + path);
    (void)duration(pipe.read());
    const auto raw = q.encode();
    pipe.write("E\n" + raw);
    auto message = pipe.read();
    require(message.empty() ||
            static_cast<unsigned char>(message.front()) != protocol);
    (void)duration(message);
    replies.push_back(Response::decode(pipe.read(), digest(raw)));
    previous = q.image;
  }
  return replies;
}
MirProceduralEvaluation
runProcedural(std::shared_ptr<const VerifiedMacroUnit> unit,
              MirProceduralRequest &r, size_t steps, size_t depth) {
  return run(std::move(unit), r, steps, depth);
}
std::vector<std::uint64_t> residentWorkerMemory() {
  return residentHost().memory();
}
ResidentCounters residentCounters() {
  const auto &t = residentTotals;
  return {t.produced,  t.compilations, t.loads,  t.hits,        t.executions,
          t.evictions, t.retries,      t.starts, t.retirements, t.unloads};
}
void holdResidentLookupForTest(std::function<void()> hold) {
  const std::lock_guard lock(residentLookupMutex);
  residentLookupHold = std::move(hold);
}
void holdPreparationForTest(std::function<void()> hold) {
  const std::lock_guard lock(preparationHoldMutex);
  preparationHold = std::move(hold);
}
PreparationCounters preparationCounters() {
  return {preparations, PreparedMacro::kept()};
}
void holdResidentForTest(std::function<bool(int)> hold) {
  const std::lock_guard lock(residentHoldMutex);
  residentHold = std::move(hold);
}
void configureResidentForTest(int mode, unsigned workers, unsigned libraries,
                              std::uint64_t bytes) {
  require(mode >= 0 && mode <= 2 && workers >= 1 && workers <= 8 &&
          libraries >= 1 && bytes >= 1);
  residentHost().reset();
  residentMode = mode == 0   ? Resident::Off
                 : mode == 1 ? Resident::On
                             : Resident::Compare;
  residentLimits.workers = workers;
  residentLimits.libraries = libraries;
  residentLimits.bytes = bytes;
  residentLimits.idleSeconds = 0;
  residentLimits.compileDelay = 0;
}
void delayResidentCompilationForTest(unsigned milliseconds) {
  residentLimits.compileDelay = milliseconds;
}
#endif
void disableLibraryCache() { cacheEnabled = false; }
bool allowSaving(bool allowed) { return savingAllowed.exchange(allowed); }
void endWorkers() {
#if defined(__APPLE__) || defined(__linux__)
  residentHost().shutdown();
#endif
}
namespace {
// Reads GTI_MACRO_RESIDENT and its limits once, before analysis threads.
std::optional<int> configureResident() {
#if defined(__APPLE__) || defined(__linux__)
  const auto number = [](const char *name, unsigned low,
                         unsigned long long high, auto &slot) {
    const char *text = std::getenv(name);
    if (!text)
      return true;
    unsigned long long value = 0;
    const char *end = text + std::strlen(text);
    const auto [last, error] = std::from_chars(text, end, value);
    if (error != std::errc{} || last != end || !*text || value < low ||
        value > high) {
      std::fprintf(stderr,
                   "gti: %s must be a whole number from %u to %llu, not "
                   "'%s'\n",
                   name, low, high, text);
      return false;
    }
    slot = static_cast<std::remove_reference_t<decltype(slot)>>(value);
    return true;
  };
  if (const char *mode = std::getenv("GTI_MACRO_RESIDENT")) {
    const std::string_view m(mode);
    if (m == "on")
      residentMode = Resident::On;
    else if (m == "off")
      residentMode = Resident::Off;
    else if (m == "compare")
      residentMode = Resident::Compare;
    else {
      std::fprintf(stderr,
                   "gti: GTI_MACRO_RESIDENT must be on, off or compare, not "
                   "'%s'\n",
                   mode);
      return 1;
    }
  }
  auto &l = residentLimits;
  if (!number("GTI_MACRO_RESIDENT_WORKERS", 1, 8, l.workers) ||
      !number("GTI_MACRO_RESIDENT_LIBRARIES", 1, 1u << 20, l.libraries) ||
      !number("GTI_MACRO_RESIDENT_BYTES", 1, ~0ull, l.bytes) ||
      !number("GTI_MACRO_RESIDENT_IDLE", 0, 86400, l.idleSeconds) ||
      !number("GTI_MACRO_CACHE_BYTES", 0, ~0ull, saved::byteLimit))
    return 1;
  // The test hooks exist only under validation; elsewhere they are not read.
  if (!validatingServices())
    return std::nullopt;
  if (!number("GTI_TEST_PROCEDURAL_COMPILE_DELAY_MS", 0, 60000,
              l.compileDelay) ||
      !number("GTI_TEST_PROCEDURAL_QUERY_DELAY_MS", 0, 60000, l.queryDelay))
    return 1;
  // GTI_TEST_PROCEDURAL_RESIDENT_KILL=<n>[:reply|query|between]
  if (const char *text = std::getenv("GTI_TEST_PROCEDURAL_RESIDENT_KILL")) {
    std::string_view spec(text), point = "reply";
    if (const auto colon = spec.find(':'); colon != spec.npos) {
      point = spec.substr(colon + 1);
      spec = spec.substr(0, colon);
    }
    unsigned value = 0;
    const auto [last, error] =
        std::from_chars(spec.data(), spec.data() + spec.size(), value);
    if (error != std::errc{} || last != spec.data() + spec.size() || !value ||
        (point != "reply" && point != "query" && point != "between")) {
      std::fprintf(stderr,
                   "gti: GTI_TEST_PROCEDURAL_RESIDENT_KILL must be "
                   "<n>[:reply|query|between] with n from 1, not '%s'\n",
                   text);
      return 1;
    }
    l.killAt = value;
    l.killPoint = point == "reply"   ? KillPoint::Reply
                  : point == "query" ? KillPoint::Query
                                     : KillPoint::Between;
  }
#endif
  return std::nullopt;
}
} // namespace
int workerMain(bool resident) {
#if defined(__APPLE__) || defined(__linux__)
  try {
    if (resident)
      serveResident();
    else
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
  if (argc == 2 &&
      std::string_view(argv[1]) == "--internal-procedural-worker-resident")
    return workerMain(true);
  if (argc == 2 && std::string_view(argv[1]) ==
                       "--internal-procedural-worker-resident-validating") {
    validateServices();
    return workerMain(true);
  }
  // The in-process engine these variables controlled is gone. Naming one is
  // an error, so no build runs on another engine than the one it asked for.
  for (const char *removed : {"GTI_NATIVE_MACROS", "GTI_NATIVE_MACRO_TRACE"})
    if (std::getenv(removed)) {
      std::fprintf(stderr,
                   "gti: %s was removed; unset it and select the macro engine "
                   "with GTI_MACRO_ENGINE\n",
                   removed);
      return 1;
    }
  // The one place that chooses the engine. Native is the default wherever the
  // worker exists, and nothing falls back from it to the interpreter later.
  const char *selected = std::getenv("GTI_MACRO_ENGINE");
  const std::string_view engine =
      selected ? selected : (nativeEngine ? "aot" : "interpreter");
  if (engine == "interpreter")
    return std::nullopt;
  if (engine != "aot") {
    std::fprintf(stderr,
                 "gti: invalid GTI_MACRO_ENGINE '%s': use aot (native, the "
                 "default) or interpreter\n",
                 selected);
    return 1;
  }
  if (!nativeEngine) {
    std::fprintf(stderr,
                 "gti: GTI_MACRO_ENGINE=aot is not available: this compiler "
                 "was built for a platform without the native macro worker\n");
    return 1;
  }
  // Resident settings are read only by the worker engine.
  if (auto status = configureResident())
    return status;
#if defined(__APPLE__) || defined(__linux__)
  installProceduralExecutor(runNative, &proofAccess);
#else
  installProceduralExecutor(runNative);
#endif
  return std::nullopt;
}
} // namespace lang::driver::worker
