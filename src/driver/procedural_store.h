#pragma once

// Private to the driver. A repository, build directory or environment variable
// must never supply either the authority key or the root of executable storage.
#include "build_source_identity.h"
#include "sha256.h"
#include <array>
#include <atomic>
#include <cerrno>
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
#include <optional>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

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

inline File directory(int parent, const char *name) {
  if (mkdirat(parent, name, 0700) && errno != EEXIST)
    return File();
  File dir(
      openat(parent, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
  struct stat st{};
  if (dir.fd < 0 || fstat(dir.fd, &st) || st.st_uid != geteuid() ||
      (st.st_mode & 0777) != 0700)
    return File();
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
template <class Visit> void eachName(int dir, const Visit &visit) {
  // The directory's own description: a duplicate would share its offset.
  const int fd = openat(dir, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
  DIR *entries = fd < 0 ? nullptr : fdopendir(fd);
  if (!entries) {
    if (fd >= 0)
      close(fd);
    return;
  }
  while (const dirent *entry = readdir(entries))
    visit(entry->d_name);
  closedir(entries);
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

// Producer proofs outlive every project. Project proofs rest on records of one
// project cache: another name, another domain and a binding, which only builds
// that use the same cache can state, keep them apart.
enum class Record { Library, Producer, Expansion, Project };
class Store final {
  File root;
  std::string secret;
  std::string key;
  std::string label;
  std::string accepted;
  Record kind;
  static constexpr std::string_view authority = "gti-native-macro-v1:";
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
    File home(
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
    auto base = directory(
        home.fd, record == Record::Expansion ? ".gti-macro-expansions-v1"
                 : record == Record::Library ? ".gti-macro-libraries-v1"
                                             : ".gti-macro-producers-v1");
    if (base.fd < 0)
      return false;
    // A test can isolate its records but cannot redirect this to a project.
    const char *space = std::getenv("GTI_MACRO_CACHE_NAMESPACE");
    if (space && !validName(space))
      return false;
    root = directory(base.fd, space ? space : "default");
    if (root.fd < 0)
      return false;
    key = record == Record::Project ? "project-" : "";
    key += identity;
    label =
        std::string(record == Record::Expansion ? "gti-native-expansion-v1:"
                    : record == Record::Library ? authority
                    : record == Record::Project ? "gti-native-project-v1:"
                                                : "gti-native-producer-v1:") +
        (space ? space : "default") + ":" + key;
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
  const std::string &name() const { return key; }
  enum class Lookup { Miss, Invalid, Hit };
  // The HMAC covers the domain, namespace, full library key (which binds
  // producer, host, entry and service tables), and every linked byte.
  Lookup read(size_t limit, std::string &image) {
    accepted.clear();
    auto file = openFile(root.fd, key.c_str());
    if (file.fd < 0 && errno == ENOENT)
      return Lookup::Miss;
    auto record = readFile(file.fd, limit + 64);
    if (!record || record->size() <= 64)
      return Lookup::Invalid;
    const auto body = std::string_view(*record).substr(64);
    const auto tag = mac(secret, label, body);
    if (!matches(std::string_view(*record).substr(0, 64), tag))
      return Lookup::Invalid;
    image.assign(body);
    accepted = tag;
    return Lookup::Hit;
  }
  // Hand the worker a private snapshot, never a mutable path to the
  // persisted record. Keep its name alive until dlclose on Darwin.
  Temporary snapshot() const { return Temporary(root.fd); }
  bool publish(std::string_view image, const std::function<bool()> &cancelled) {
    Temporary tmp(root.fd);
    if (!tmp.writeBytes(mac(secret, label, image), image, true))
      return false;
    Lock lock(root.fd);
    if (!lock || !tmp.publish(key.c_str(), cancelled))
      return false;
    static std::atomic_flag swept[4];
    if (!swept[static_cast<size_t>(kind)].test_and_set())
      removeAbandonedRecords(root.fd);
    return true;
  }
  void quarantine() const {
    Lock lock(root.fd);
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
