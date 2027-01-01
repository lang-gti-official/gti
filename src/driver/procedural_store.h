#pragma once

// Private to the driver. A repository, build directory or environment variable
// must never supply either the authority key or the root of executable storage.
#include "build_source_identity.h"
#include "sha256.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#ifdef __APPLE__
#include <sys/random.h>
#endif
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lang::driver::worker::saved {

class File final {
public:
  explicit File(int value = -1) : fd(value) {}
  ~File() {
    if (fd >= 0)
      close(fd);
  }
  File(File &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
  File &operator=(File &&other) noexcept {
    std::swap(fd, other.fd);
    return *this;
  }
  int fd;
};

inline bool validName(std::string_view key) {
  return key.size() == 64 &&
         key.find_first_not_of("0123456789abcdef") == key.npos;
}

// RFC 2104 HMAC-SHA256. Our random keys are 32 bytes, shorter than one
// block. The outer hash consumes the raw inner digest, not its hex encoding.
inline std::string mac(std::string_view key, std::string_view prefix,
                       std::string_view payload) {
  if (key.size() > 64)
    return {};
  std::array<char, 64> pad{};
  auto start = [&](Sha256 &hash, unsigned char mask) {
    pad.fill(static_cast<char>(mask));
    for (size_t i = 0; i < key.size(); ++i)
      pad[i] ^= key[i];
    hash.update({pad.data(), pad.size()});
  };
  Sha256 inner, outer;
  start(inner, 0x36);
  inner.update(prefix);
  inner.update(payload);
  const auto hex = inner.finishHex();
  auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::array<char, 32> raw{};
  for (size_t i = 0; i < raw.size(); ++i)
    raw[i] = static_cast<char>(16 * digit(hex[2 * i]) + digit(hex[2 * i + 1]));
  start(outer, 0x5c);
  outer.update({raw.data(), raw.size()});
  return outer.finishHex();
}

inline bool matches(std::string_view a, std::string_view b) {
  if (a.size() != 64 || b.size() != 64)
    return false;
  unsigned difference = 0;
  for (size_t i = 0; i < 64; ++i)
    difference |= static_cast<unsigned char>(a[i] ^ b[i]);
  return difference == 0;
}

inline File directory(int parent, const char *name, bool create = true) {
  if (create && mkdirat(parent, name, 0700) && errno != EEXIST)
    return File();
  File dir(
      openat(parent, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
  struct stat st{};
  if (dir.fd < 0 || fstat(dir.fd, &st))
    return File();
  if (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) {
    errno = EPERM;
    return File();
  }
  return dir;
}

inline bool validFile(int fd, struct stat &st) {
  return fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
         st.st_uid == geteuid() && st.st_nlink == 1 && !(st.st_mode & 0077);
}

inline bool writeAll(int fd, std::string_view bytes) {
  while (!bytes.empty()) {
    auto count = write(fd, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      return false;
    bytes.remove_prefix(static_cast<size_t>(count));
  }
  return true;
}

inline File openFile(int dir, const char *name) {
  return File(
      openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
}

inline std::optional<std::string> readFile(int fd, size_t limit) {
  struct stat st{};
  if (!validFile(fd, st) || st.st_size <= 0 ||
      static_cast<uint64_t>(st.st_size) > limit)
    return std::nullopt;
  std::string bytes(static_cast<size_t>(st.st_size), '\0');
  size_t offset = 0;
  while (offset < bytes.size()) {
    auto n = pread(fd, bytes.data() + offset, bytes.size() - offset, offset);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return std::nullopt;
    offset += static_cast<size_t>(n);
  }
  return bytes;
}

// Hold the namespace lock only while changing a directory entry. No lock
// crosses compilation, worker launch or macro execution.
class Lock final {
  int fd;

public:
  explicit Lock(int dir) : fd(dir) {
    if (flock(fd, LOCK_EX))
      fd = -1;
  }
  Lock(const Lock &) = delete;
  ~Lock() {
    if (fd >= 0)
      flock(fd, LOCK_UN);
  }
  explicit operator bool() const { return fd >= 0; }
};

class Temporary final {
  int dir;
  std::string name;

public:
  explicit Temporary(int directory) : dir(directory) {}
  Temporary(const Temporary &) = delete;
  ~Temporary() {
    if (!name.empty())
      unlinkat(dir, name.c_str(), 0);
  }
  bool writeBytes(std::string_view prefix, std::string_view bytes,
                  bool durable) {
    std::array<unsigned char, 16> nonce{};
    if (getentropy(nonce.data(), nonce.size()))
      return false;
    std::string candidate = ".pending-";
    for (auto c : nonce) {
      constexpr char digits[] = "0123456789abcdef";
      candidate += digits[c >> 4];
      candidate += digits[c & 15];
    }
    File file(openat(dir, candidate.c_str(),
                     O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                     0600));
    if (file.fd < 0)
      return false;
    name = std::move(candidate);
    return writeAll(file.fd, prefix) && writeAll(file.fd, bytes) &&
           (!durable || !fsync(file.fd));
  }
  File reader() const { return openFile(dir, name.c_str()); }
  bool publish(const char *target,
               const std::function<bool()> &cancelled = {}) {
    if (cancelled && cancelled())
      return false;
    if (renameat(dir, name.c_str(), dir, target))
      return false;
    name.clear();
    return true;
  }
};

// A process that was killed leaves its temporaries. One day is far beyond any
// live request (30 seconds a link or an exchange step), so an older one has no
// owner. Only names this program makes, owned by this user, are removed.
inline bool abandoned(int dir, const char *name, mode_t type) {
  struct stat st{};
  return !fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) &&
         (st.st_mode & S_IFMT) == type && st.st_uid == geteuid() &&
         st.st_mtime < time(nullptr) - 24 * 60 * 60;
}
// Returns whether it saw every name.
template <class Visit> bool eachName(int dir, const Visit &visit) {
  // The directory's own description: a duplicate would share its offset.
  const int fd = openat(dir, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
  DIR *entries = fd < 0 ? nullptr : fdopendir(fd);
  if (!entries) {
    if (fd >= 0)
      close(fd);
    return false;
  }
  for (;;) {
    errno = 0;
    const dirent *entry = readdir(entries);
    if (!entry)
      break;
    visit(entry->d_name);
  }
  const bool all = !errno;
  closedir(entries);
  return all;
}
inline void removeAbandonedRecords(int dir) {
  eachName(dir, [&](std::string_view name) {
    constexpr std::string_view prefix = ".pending-";
    if (name.size() == prefix.size() + 32 && name.starts_with(prefix) &&
        abandoned(dir, name.data(), S_IFREG))
      unlinkat(dir, name.data(), 0);
  });
}
// Link directories, `gti-macro-` and mkdtemp's six characters. The files a
// link makes go, then the directory if that leaves it empty.
inline void removeAbandonedLinks(const char *temporary) {
  const File root(open(temporary, O_RDONLY | O_CLOEXEC | O_DIRECTORY));
  if (root.fd < 0)
    return;
  eachName(root.fd, [&](std::string_view name) {
    constexpr std::string_view prefix = "gti-macro-";
    if (name.size() != prefix.size() + 6 || !name.starts_with(prefix) ||
        !abandoned(root.fd, name.data(), S_IFDIR))
      return;
    const File link(openat(root.fd, name.data(),
                           O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
    if (link.fd < 0)
      return;
    for (const char *file : {"helper.o", "helper.dylib", "helper.so"})
      if (abandoned(link.fd, file, S_IFREG))
        unlinkat(link.fd, file, 0);
    unlinkat(root.fd, name.data(), AT_REMOVEDIR);
  });
}

// A name for as long as this directory keeps its contents: a random value in
// a file of its own, made exclusively and only for the first record that needs
// it. Empty if there is none or it cannot be read back.
inline std::string lifetime(const std::string &path, bool create) {
  constexpr size_t length = 32;
  const File dir(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY));
  if (dir.fd < 0)
    return {};
  constexpr const char *name = "macro-lifetime-v1";
  std::string value(length, '\0');
  if (create && !getentropy(value.data(), value.size())) {
    const File file(openat(dir.fd, name,
                           O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                           0600));
    if (file.fd >= 0 && !writeAll(file.fd, value))
      unlinkat(dir.fd, name, 0);
  }
  const auto kept = readFile(openFile(dir.fd, name).fd, length);
  return kept && kept->size() == length ? *kept : std::string();
}

// GTI_MACRO_CACHE_BYTES, set once before analysis threads: the most the records
// of one namespace's three stores may take together. 0 is no bound.
inline std::uint64_t byteLimit = std::uint64_t(2) << 30;
// Called between the steps of a publication and an eviction. Tests only.
inline void (*storeStep)(const char *step) = nullptr;
inline void reached(const char *step) {
  if (storeStep)
    storeStep(step);
}
inline std::uint64_t footprint(std::uint64_t size) {
  return (size + 4095) & ~std::uint64_t(4095);
}
inline timespec modified(const struct stat &st) {
#ifdef __APPLE__
  return st.st_mtimespec;
#else
  return st.st_mtim;
#endif
}
inline bool before(const timespec &a, const timespec &b) {
  return a.tv_sec != b.tv_sec ? a.tv_sec < b.tv_sec : a.tv_nsec < b.tv_nsec;
}

// What the records of a namespace take, so that a publication need not list
// them. Only a hint: a publication raises it before its rename and an eviction
// lowers it after its last unlink, so whoever is killed leaves it too high,
// and that only makes the next scan early. A scan also follows when there is
// no usable file, and a day after the last one, for what cannot be counted:
// lost power and compilers that do not keep the total.
struct Usage {
  static constexpr const char *name = ".usage-v1";
  static constexpr size_t length = 42; // "%020llu %020llu\n"
  std::uint64_t bytes = 0, scanned = 0;

  static Usage read(int dir) {
    const auto text = readFile(openFile(dir, name).fd, length);
    Usage u;
    if (!text || text->size() != length || (*text)[20] != ' ' ||
        text->back() != '\n')
      return {};
    const auto number = [&](size_t at, std::uint64_t &value) {
      const char *first = text->data() + at, *last = first + 20;
      const auto end = std::from_chars(first, last, value);
      return end.ec == std::errc{} && end.ptr == last;
    };
    return number(0, u.bytes) && number(21, u.scanned) ? u : Usage{};
  }
  bool write(int dir) const {
    std::array<char, length + 1> text{};
    std::snprintf(text.data(), text.size(), "%020llu %020llu\n",
                  static_cast<unsigned long long>(bytes),
                  static_cast<unsigned long long>(scanned));
    const std::string_view line(text.data(), length);
    const File file(
        openat(dir, name, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (validFile(file.fd, st) && st.st_size == length)
      return pwrite(file.fd, line.data(), length, 0) == length;
    // None yet, or not our file: the rename replaces a link, never its target.
    Temporary fresh(dir);
    return fresh.writeBytes({}, line, false) && fresh.publish(name);
  }
  bool stale() const {
    const auto now = static_cast<std::uint64_t>(time(nullptr));
    return scanned > now || now - scanned > 24 * 60 * 60;
  }
};

// Producer proofs outlive every project. Project proofs rest on records of one
// project cache: another name, another domain and a binding, which only builds
// that use the same cache can state, keep them apart.
enum class Record { Library, Producer, Expansion, Project };
class Store final {
  File home;
  File root;
  std::string space;
  std::string secret;
  std::string key;
  std::string label;
  std::string accepted;
  Record kind;
  const char *failure = "store-unavailable";
  template <class T = bool> T failed(const char *why, T result = false) {
    failure = why;
    return result;
  }
  static constexpr std::string_view authority = "gti-native-macro-v1:";
  static constexpr const char *producers = ".gti-macro-producers-v1",
                              *libraries = ".gti-macro-libraries-v1",
                              *expansions = ".gti-macro-expansions-v1";
  // One of the three directories of this namespace.
  File sibling(const char *store, bool create = true) const {
    const File base = directory(home.fd, store, create);
    return base.fd < 0 ? File() : directory(base.fd, space.c_str(), create);
  }
  // The stores share one total, so they share one lock: the producers'
  // directory. The total lies beside the expansions, whose directory's own
  // lock says that a process evicts.
  File shared() const { return sibling(producers); }

  struct Entry {
    timespec used;
    std::uint64_t bytes;
    ino_t inode;
    unsigned store;
    bool future;
    std::string name;
  };
  enum class Found { Record, Other, Gone, Unknown };
  static Found entry(int dir, const char *name, Entry &out) {
    struct stat st{};
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW))
      return errno == ENOENT ? Found::Gone : Found::Unknown;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid())
      return Found::Other;
    out.used = modified(st);
    out.bytes = footprint(static_cast<std::uint64_t>(st.st_size));
    out.inode = st.st_ino;
    return Found::Record;
  }
  // Remove the least recently used records of this namespace until the rest
  // take at most 7/8 of the bound, if they take more than the bound, and
  // correct the total. Only regular files of this user with a record's name
  // count or go. A record that was replaced or used since the scan stays.
  // Returns whether what others published meanwhile calls for another round.
  bool evict(int lock, int usage,
             const std::function<bool()> &cancelled) const {
    const File role(openat(usage, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY));
    if (role.fd < 0 || flock(role.fd, LOCK_EX | LOCK_NB))
      return false; // The process that evicts sees what this one added.
    reached("evicting");
    Usage start;
    {
      // Not between another's raise and rename: the scan would miss a record
      // that this total already counts.
      const Lock held(lock);
      if (!held)
        return false;
      start = Usage::read(usage);
    }
    std::array<File, 3> stores;
    std::vector<Entry> entries;
    std::uint64_t kept = 0;
    // Records that could not be seen would make the total too low.
    bool complete = true;
    for (unsigned store = 0; store < stores.size(); ++store) {
      stores[store] =
          sibling(std::array{producers, libraries, expansions}[store], false);
      if (stores[store].fd < 0) {
        complete &= errno == ENOENT;
        continue;
      }
      complete &= eachName(stores[store].fd, [&](std::string_view name) {
        constexpr std::string_view project = "project-";
        const bool own = !store && name.starts_with(project);
        if (!validName(own ? name.substr(project.size()) : name))
          return;
        Entry found{};
        const auto kind = entry(stores[store].fd, name.data(), found);
        complete &= kind != Found::Unknown;
        if (kind != Found::Record)
          return;
        found.store = store;
        found.name = name;
        kept += found.bytes;
        entries.push_back(std::move(found));
      });
    }
    if (!complete)
      return false;
    reached("scanned");
    unsigned removed = 0;
    const auto count = entries.size();
    if (byteLimit && kept > byteLimit) {
      // A time after the scan's is from another clock. It says nothing about
      // use and must not keep a record for ever.
      timespec now{};
      clock_gettime(CLOCK_REALTIME, &now);
      for (auto &one : entries)
        one.future = before(now, one.used);
      std::ranges::sort(entries, [](const Entry &a, const Entry &b) {
        if (a.future != b.future)
          return a.future;
        return before(a.used, b.used) ||
               (!before(b.used, a.used) && a.name < b.name);
      });
      const auto target = byteLimit - byteLimit / 8;
      for (const auto &one : entries) {
        // The last one used stays if it fits, however large it is.
        if (kept <= target || (kept <= byteLimit && &one == &entries.back()) ||
            (cancelled && cancelled()))
          break;
        {
          const Lock held(lock);
          Entry current{};
          if (!held)
            return false;
          const int dir = stores[one.store].fd;
          const auto kind = entry(dir, one.name.c_str(), current);
          if (kind == Found::Gone)
            kept -= one.bytes;
          if (kind != Found::Record || current.inode != one.inode ||
              current.bytes != one.bytes || before(one.used, current.used) ||
              before(current.used, one.used) ||
              unlinkat(dir, one.name.c_str(), 0))
            continue;
          kept -= one.bytes;
          ++removed;
          reached("unlinked");
        }
        if (!one.store && std::getenv("GTI_TRACE_MACRO_PROOFS"))
          std::fprintf(stderr, "macro-proof-store op=evict slot=%s\n",
                       one.name.c_str());
      }
    }
    if (removed && std::getenv("GTI_TRACE_MACRO_UNITS"))
      std::fprintf(
          stderr, "macro-store evicted=%u records=%zu bytes=%llu limit=%llu\n",
          removed, count - removed, static_cast<unsigned long long>(kept),
          static_cast<unsigned long long>(byteLimit));
    reached("lowering");
    const Lock held(lock);
    const auto end = Usage::read(usage);
    // Without the total this scan started from, what others added is unknown.
    if (!held || end.scanned != start.scanned || end.bytes < start.bytes)
      return false;
    const Usage now{kept + (end.bytes - start.bytes),
                    static_cast<std::uint64_t>(time(nullptr))};
    const bool written = now.write(usage);
    // Let the role go before the lock: whoever publishes next can take it.
    flock(role.fd, LOCK_UN);
    return written && byteLimit && kept <= byteLimit && now.bytes > byteLimit &&
           !(cancelled && cancelled());
  }
  bool initialize(std::string_view identity, Record record,
                  std::string_view binding) {
    if (!validName(identity) ||
        (record == Record::Project ? !validName(binding) : !binding.empty()) ||
        getuid() != geteuid())
      return false;
    struct passwd user{}, *result = nullptr;
    std::array<char, 16384> buf{};
    if (getpwuid_r(geteuid(), &user, buf.data(), buf.size(), &result) ||
        !result || !user.pw_dir || user.pw_dir[0] != '/')
      return false;
    home = File(
        open(user.pw_dir, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY));
    struct stat st{};
    if (home.fd < 0 || fstat(home.fd, &st) || st.st_uid != geteuid() ||
        (st.st_mode & 0022))
      return false;
    auto trust = directory(home.fd, ".gti-macro-authority-v1");
    if (trust.fd < 0)
      return false;
    {
      Lock lock(trust.fd);
      if (!lock)
        return false;
      auto fd = openFile(trust.fd, "key");
      if (fd.fd < 0 && errno == ENOENT) {
        std::string bytes(32, '\0');
        Temporary tmp(trust.fd);
        if (getentropy(bytes.data(), bytes.size()) ||
            !tmp.writeBytes({}, bytes, true) || !tmp.publish("key"))
          return false;
        fd = openFile(trust.fd, "key");
      }
      auto bytes = readFile(fd.fd, 32);
      if (!bytes || bytes->size() != 32)
        return false;
      secret = std::move(*bytes);
    }
    // A test can isolate its records but cannot redirect this to a project.
    const char *isolated = std::getenv("GTI_MACRO_CACHE_NAMESPACE");
    if (isolated && !validName(isolated))
      return false;
    space = isolated ? isolated : "default";
    root = sibling(record == Record::Expansion ? expansions
                   : record == Record::Library ? libraries
                                               : producers);
    if (root.fd < 0)
      return false;
    key = record == Record::Project ? "project-" : "";
    key += identity;
    label =
        std::string(record == Record::Expansion ? "gti-native-expansion-v1:"
                    : record == Record::Library ? authority
                    : record == Record::Project ? "gti-native-project-v1:"
                                                : "gti-native-producer-v1:") +
        space + ":" + key;
    if (!binding.empty())
      (label += ":") += binding;
    return true;
  }

public:
  explicit Store(std::string_view identity, Record record = Record::Library,
                 std::string_view binding = {})
      : kind(record) {
    if (!initialize(identity, record, binding))
      root = File();
  }
  bool available() const { return root.fd >= 0; }
  // For opt-in driver diagnostics after a failed read or publication only.
  const char *failureReason() const { return failure; }
  const std::string &name() const { return key; }
  enum class Lookup { Miss, Invalid, Hit };
  // The HMAC covers the domain, namespace, full library key (which binds
  // producer, host, entry and service tables), and every linked byte.
  Lookup read(size_t limit, std::string &image) {
    accepted.clear();
    auto file = openFile(root.fd, key.c_str());
    if (file.fd < 0)
      return errno == ENOENT ? failed("absent", Lookup::Miss)
                             : failed("open", Lookup::Invalid);
    auto record = readFile(file.fd, limit + 64);
    if (!record || record->size() <= 64) {
      // Evicted or replaced between its opening and its reading.
      struct stat st{};
      if (fstat(file.fd, &st))
        return failed("stat", Lookup::Invalid);
      if (!st.st_nlink)
        return failed("unlinked", Lookup::Miss);
      if (st.st_size <= 64)
        return failed("truncated", Lookup::Invalid);
      if (static_cast<uint64_t>(st.st_size) > limit + 64)
        return failed("read-limit", Lookup::Invalid);
      return failed("read-refused", Lookup::Invalid);
    }
    const auto body = std::string_view(*record).substr(64);
    const auto tag = mac(secret, label, body);
    if (!matches(std::string_view(*record).substr(0, 64), tag))
      return failed("authentication", Lookup::Invalid);
    image.assign(body);
    accepted = tag;
    // The record's time says when it was last used. Whether this succeeds,
    // and which of two processes is last, changes only what is evicted first.
    const timespec now[2] = {{0, UTIME_OMIT}, {0, UTIME_NOW}};
    futimens(file.fd, now);
    return Lookup::Hit;
  }
  // Hand the worker a private snapshot, never a mutable path to the
  // persisted record. Keep its name alive until dlclose on Darwin.
  Temporary snapshot() const { return Temporary(root.fd); }
  bool publish(std::string_view image, const std::function<bool()> &cancelled) {
    const auto size = footprint(image.size() + 64);
    if (byteLimit && size > byteLimit)
      return failed("byte-limit");
    const File guard = shared(), counted = sibling(expansions);
    Temporary tmp(root.fd);
    if (guard.fd < 0 || counted.fd < 0)
      return failed("directory");
    if (!tmp.writeBytes(mac(secret, label, image), image, true))
      return failed("write");
    reached("written");
    Usage usage;
    {
      Lock lock(guard.fd);
      if (!lock)
        return failed("lock");
      if (cancelled && cancelled())
        return failed("cancelled");
      usage = Usage::read(counted.fd);
      usage.bytes += std::min(size, std::numeric_limits<std::uint64_t>::max() -
                                        usage.bytes);
      const bool raised = usage.write(counted.fd);
      // Where the total cannot be kept at all, every publication scans.
      if (!raised && Usage::read(counted.fd).scanned)
        return failed("usage");
      if (!raised)
        usage.scanned = 0;
      reached("raised");
      if (!tmp.publish(key.c_str()))
        return failed("rename");
      reached("renamed");
    }
    static std::atomic_flag swept[4];
    if (!swept[static_cast<size_t>(kind)].test_and_set())
      removeAbandonedRecords(root.fd);
    if (usage.stale() || (byteLimit && usage.bytes > byteLimit))
      try {
        while (evict(guard.fd, counted.fd, cancelled)) {
        }
      } catch (const std::bad_alloc &) {
        // The record is saved. The total stays high for the next publisher.
      }
    return true;
  }
  void quarantine() const {
    const File guard = shared();
    Lock lock(guard.fd);
    if (!lock || accepted.empty())
      return;
    auto current = openFile(root.fd, key.c_str());
    std::array<char, 64> tag{};
    if (current.fd >= 0 && pread(current.fd, tag.data(), tag.size(), 0) == 64 &&
        matches(accepted, {tag.data(), tag.size()}))
      unlinkat(root.fd, key.c_str(), 0);
  }
};

// The record of a proof for one cache directory and macro instance. Its name
// says which; the binding, which the HMAC covers, says what it rests on.
inline Store projectStore(std::string_view proof, const std::string &path,
                          std::string_view instance,
                          const std::string &lifetime) {
  if (proof.empty() || path.empty() || lifetime.empty())
    return Store({}, Record::Project);
  detail::IdentityBuilder slot, binding;
  slot.add("directory", path);
  slot.add("instance", instance);
  binding.add("proof", proof);
  // The HMAC also covers the record's name, which names the directory too.
  // The binding names it again so as not to depend on how names are formed.
  binding.add("directory", path);
  binding.add("lifetime", lifetime);
  return Store(slot.finish(), Record::Project, binding.finish());
}
} // namespace lang::driver::worker::saved
