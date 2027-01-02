#include "gti/driver/output_publication.h"

#include "sha256.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lang::driver {
namespace {

constexpr std::string_view kStore = ".gti-outputs";
constexpr std::string_view kGenerationPrefix = "generation-";
constexpr std::string_view kPendingPrefix = "pending-";
constexpr std::string_view kExecutable = "executable";
constexpr std::string_view kCurrent = "current";
constexpr std::size_t kMaxComponentBytes = 100;
constexpr unsigned kMaxPathDepth = 16;
#ifndef _WIN32
constexpr std::string_view kData = "data";
constexpr std::size_t kMaxTrackedRecordBytes = 2 * 1024 * 1024;
constexpr std::size_t kNonceDigits = 32;

bool hexIdentity(std::string_view key, std::size_t digits = 64) {
  return key.size() == digits &&
         key.find_first_not_of("0123456789abcdef") == key.npos;
}
#endif

char lowerAscii(char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

std::string foldedName(std::string_view name) {
  std::string folded(name);
  std::ranges::transform(folded, folded.begin(), lowerAscii);
  return folded;
}

bool portableComponent(std::string_view name) {
  if (name.empty() || name.size() > kMaxComponentBytes || name.back() == '.' ||
      name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                             "abcdefghijklmnopqrstuvwxyz0123456789._-") !=
          name.npos)
    return false;
  const std::string folded = foldedName(name);
  const auto stem = std::string_view(folded).substr(0, folded.find('.'));
  if (folded == kStore || folded == kCurrent || folded == kExecutable ||
      folded == ".gti" || folded.starts_with(".gti-") ||
      folded.starts_with(kGenerationPrefix) ||
      folded.starts_with(kPendingPrefix))
    return false;
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul")
    return false;
  return stem.size() != 4 ||
         (stem.substr(0, 3) != "com" && stem.substr(0, 3) != "lpt") ||
         stem.back() < '1' || stem.back() > '9';
}

#ifndef _WIN32
bool safeIdentifier(std::string_view identity) {
  return !identity.empty() && llvm::json::isUTF8(identity) &&
         identity.find('\0') == identity.npos;
}

bool normalizeRecord(TrackedOutputPublication &record, std::string &error) {
  if (!hexIdentity(record.plan.key) ||
      !safeIdentifier(record.plan.effectivePlan) ||
      !safeIdentifier(record.plan.toolchain)) {
    error = "invalid tracked output plan or toolchain identity";
    return false;
  }
  if (record.files.empty() || record.files.size() > kMaxTrackedOutputFiles ||
      record.producers.empty() ||
      record.producers.size() > record.files.size()) {
    error = "invalid tracked output file or producer count";
    return false;
  }
  std::ranges::sort(record.producers, {},
                    &TrackedOutputProducerIdentity::owner);
  std::set<std::string_view> owners;
  for (auto &producer : record.producers) {
    if (!safeIdentifier(producer.owner) || !safeIdentifier(producer.producer) ||
        !safeIdentifier(producer.publicSnapshot) ||
        !owners.insert(producer.owner).second) {
      error = "invalid or duplicate tracked output producer identity";
      return false;
    }
    std::ranges::sort(producer.inputs, {}, &TrackedOutputInput::name);
    std::string_view previous;
    for (const auto &input : producer.inputs) {
      if (!safeIdentifier(input.name) || !safeIdentifier(input.digest) ||
          input.name == previous) {
        error = "invalid or duplicate tracked input identity";
        return false;
      }
      previous = input.name;
    }
  }
  std::ranges::sort(record.files, {}, &TrackedOutputEntry::name);
  std::vector<std::string> names;
  std::uint64_t total = 0;
  for (const auto &file : record.files) {
    names.push_back(file.name);
    if (!hexIdentity(file.digest) || file.size > kMaxTrackedOutputBytes ||
        file.size > kMaxTrackedOutputTotalBytes - total ||
        !owners.contains(file.owner)) {
      error = "invalid length, digest or owner for tracked output '" +
              file.name + "'";
      return false;
    }
    total += file.size;
  }
  if (const auto invalid = validateTrackedOutputNames(names)) {
    error = *invalid;
    return false;
  }
  return true;
}
#endif

} // namespace

std::optional<std::string>
validateTrackedOutputNames(std::span<const std::string> names) {
  if (names.size() > kMaxTrackedOutputFiles)
    return "too many declared tracked outputs";
  struct Entry {
    std::string spelling;
    bool file;
  };
  std::map<std::string, Entry> seen;
  for (const auto &name : names) {
    const auto invalid = [&] {
      return "invalid portable tracked output path '" + name + "'";
    };
    if (name.empty() || name.size() > kMaxTrackedOutputPathBytes)
      return invalid();
    const std::string_view path(name);
    std::size_t start = 0;
    unsigned depth = 0;
    for (;;) {
      const auto separator = path.find('/', start);
      const std::size_t end = separator == path.npos ? path.size() : separator;
      if (++depth > kMaxPathDepth ||
          !portableComponent(path.substr(start, end - start)))
        return invalid();
      const std::string_view prefix = path.substr(0, end);
      const bool file = separator == path.npos;
      auto [entry, added] = seen.try_emplace(foldedName(prefix),
                                             Entry{std::string(prefix), file});
      if (!added &&
          (file || entry->second.file || entry->second.spelling != prefix))
        return "duplicate or conflicting tracked output path '" + name + "'";
      if (file)
        break;
      start = end + 1;
    }
  }
  return std::nullopt;
}

std::filesystem::path TrackedOutputPublication::generationDirectory(
    const std::filesystem::path &root) const {
  return root / kStore / plan.key / generation;
}

std::filesystem::path TrackedOutputPublication::executablePath(
    const std::filesystem::path &root) const {
  return generationDirectory(root) / kExecutable;
}

#ifndef _WIN32
namespace {

std::string encodeRecord(const TrackedOutputPublication &record) {
  std::string bytes;
  llvm::raw_string_ostream stream(bytes);
  llvm::json::OStream json(stream);
  auto writeEntry = [&](const TrackedOutputEntry &entry) {
    json.attribute("name", entry.name);
    json.attribute("owner", entry.owner);
    json.attribute("length", entry.size);
    json.attribute("sha256", entry.digest);
  };
  json.object([&] {
    json.attribute("schema", 1);
    json.attribute("plan", record.plan.key);
    json.attribute("effective_plan", record.plan.effectivePlan);
    json.attribute("toolchain", record.plan.toolchain);
    json.attribute("generation", record.generation);
    json.attributeObject("executable", [&] { writeEntry(record.executable); });
    json.attributeArray("producers", [&] {
      for (const auto &producer : record.producers) {
        json.object([&] {
          json.attribute("owner", producer.owner);
          json.attribute("producer", producer.producer);
          json.attribute("public_snapshot", producer.publicSnapshot);
          json.attributeArray("inputs", [&] {
            for (const auto &input : producer.inputs) {
              json.object([&] {
                json.attribute("name", input.name);
                json.attribute("identity", input.digest);
              });
            }
          });
        });
      }
    });
    json.attributeArray("files", [&] {
      for (const auto &entry : record.files)
        json.object([&] { writeEntry(entry); });
    });
  });
  stream << '\n';
  return bytes;
}

bool loadString(const llvm::json::Object &object, llvm::StringRef field,
                std::string &result) {
  const auto value = object.getString(field);
  if (!value)
    return false;
  result = value->str();
  return true;
}

std::optional<TrackedOutputEntry>
decodeEntry(const llvm::json::Object *object) {
  if (!object)
    return std::nullopt;
  const auto size = object->getInteger("length");
  TrackedOutputEntry result;
  if (!size || *size < 0 || !loadString(*object, "name", result.name) ||
      !loadString(*object, "owner", result.owner) ||
      !loadString(*object, "sha256", result.digest) ||
      !hexIdentity(result.digest))
    return std::nullopt;
  result.size = *size;
  return result;
}

std::optional<TrackedOutputPublication> decodeRecord(std::string_view bytes,
                                                     std::string_view planKey) {
  auto value = llvm::json::parse(bytes);
  if (!value) {
    llvm::consumeError(value.takeError());
    return std::nullopt;
  }
  const auto *object = value->getAsObject();
  if (!object || object->getInteger("schema") != 1)
    return std::nullopt;
  TrackedOutputPublication record;
  if (!loadString(*object, "plan", record.plan.key) ||
      record.plan.key != planKey ||
      !loadString(*object, "effective_plan", record.plan.effectivePlan) ||
      !loadString(*object, "toolchain", record.plan.toolchain) ||
      !loadString(*object, "generation", record.generation) ||
      !std::string_view(record.generation).starts_with(kGenerationPrefix) ||
      !hexIdentity(
          std::string_view(record.generation).substr(kGenerationPrefix.size()),
          kNonceDigits))
    return std::nullopt;
  auto executable = decodeEntry(object->getObject("executable"));
  if (!executable || executable->name != kExecutable ||
      !executable->owner.empty() || executable->size == 0)
    return std::nullopt;
  record.executable = std::move(*executable);
  const auto *files = object->getArray("files");
  const auto *producers = object->getArray("producers");
  if (!files || files->size() > kMaxTrackedOutputFiles || !producers ||
      producers->size() > files->size())
    return std::nullopt;
  for (const auto &file : *files) {
    auto entry = decodeEntry(file.getAsObject());
    if (!entry)
      return std::nullopt;
    record.files.push_back(std::move(*entry));
  }
  for (const auto &value : *producers) {
    const auto *object = value.getAsObject();
    if (!object)
      return std::nullopt;
    const auto *inputs = object->getArray("inputs");
    TrackedOutputProducerIdentity producer;
    if (!inputs || !loadString(*object, "owner", producer.owner) ||
        !loadString(*object, "producer", producer.producer) ||
        !loadString(*object, "public_snapshot", producer.publicSnapshot))
      return std::nullopt;
    for (const auto &value : *inputs) {
      const auto *object = value.getAsObject();
      TrackedOutputInput input;
      if (!object || !loadString(*object, "name", input.name) ||
          !loadString(*object, "identity", input.digest))
        return std::nullopt;
      producer.inputs.push_back(std::move(input));
    }
    record.producers.push_back(std::move(producer));
  }
  std::string error;
  if (!normalizeRecord(record, error) || encodeRecord(record) != bytes)
    return std::nullopt;
  return record;
}

class Descriptor final {
public:
  explicit Descriptor(int descriptor = -1) : fd(descriptor) {}
  Descriptor(Descriptor &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
  Descriptor &operator=(Descriptor &&other) noexcept {
    std::swap(fd, other.fd);
    return *this;
  }
  ~Descriptor() {
    if (fd >= 0)
      close(fd);
  }
  explicit operator bool() const { return fd >= 0; }
  int get() const { return fd; }

private:
  int fd;
};

constexpr int kDirectoryFlags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
constexpr int kReadFlags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
constexpr int kCreateFlags =
    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;

std::string systemError(std::string_view operation) {
  const std::error_code code(errno, std::generic_category());
  return std::string(operation) + ": " + code.message();
}

Descriptor directory(int parent, const char *name, bool create,
                     bool privateDirectory) {
  bool made = false;
  if (create) {
    made = mkdirat(parent, name, 0700) == 0;
    if (!made && errno != EEXIST)
      return Descriptor();
  }
  Descriptor result(openat(parent, name, kDirectoryFlags));
  if (!result)
    return result;
  if (privateDirectory) {
    struct stat status{};
    if (fstat(result.get(), &status))
      return Descriptor();
    if (status.st_uid != geteuid() || (status.st_mode & 0777) != 0700) {
      errno = EPERM;
      return Descriptor();
    }
  }
  if (made && fsync(parent) != 0)
    return Descriptor();
  return result;
}

Descriptor openPathDirectory(const std::filesystem::path &path, bool create) {
  Descriptor result(open(path.is_absolute() ? "/" : ".", kDirectoryFlags));
  for (const auto &component : path.relative_path()) {
    if (component == "." || component.empty())
      continue;
    if (component == ".." ||
        component.native().find('\0') != std::string::npos) {
      errno = EINVAL;
      return Descriptor();
    }
    if (!result)
      return result;
    result = directory(result.get(), component.c_str(), create, false);
  }
  return result;
}

Descriptor openPlan(const std::filesystem::path &root, const std::string &key,
                    bool write, std::string &error) {
  if (!hexIdentity(key)) {
    error = "invalid tracked output plan key";
    return Descriptor();
  }
  const auto output = openPathDirectory(root, write);
  const auto store = output
                         ? directory(output.get(), kStore.data(), write, true)
                         : Descriptor();
  auto plan =
      store ? directory(store.get(), key.c_str(), write, true) : Descriptor();
  if (!plan) {
    error = systemError("cannot open tracked output plan directory");
    return plan;
  }
  int locked;
  do {
    locked = flock(plan.get(), write ? LOCK_EX : LOCK_SH);
  } while (locked != 0 && errno == EINTR);
  if (locked != 0) {
    error = systemError("cannot lock tracked output plan");
    return Descriptor();
  }
  return plan;
}

bool regularFile(int file, struct stat &status, bool stored) {
  if (file < 0 || fstat(file, &status) != 0)
    return false;
  if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
      (stored && (status.st_uid != geteuid() || status.st_nlink != 1 ||
                  (status.st_mode & 0077)))) {
    errno = EINVAL;
    return false;
  }
  return true;
}

bool writeAll(int file, std::string_view bytes) {
  while (!bytes.empty()) {
    const auto count = write(file, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      return false;
    bytes.remove_prefix(static_cast<std::size_t>(count));
  }
  return true;
}

std::optional<TrackedOutputEntry> streamFile(int descriptor, bool stored,
                                             std::uint64_t limit,
                                             std::string *bytes = nullptr,
                                             int copy = -1,
                                             bool executable = false) {
  struct stat status{};
  if (!regularFile(descriptor, status, stored) ||
      (executable && !(status.st_mode & S_IXUSR)) ||
      static_cast<std::uint64_t>(status.st_size) > limit)
    return std::nullopt;
  if (bytes)
    bytes->reserve(static_cast<std::size_t>(status.st_size));
  Sha256 digest;
  std::uint64_t total = 0;
  std::array<char, 64 * 1024> buffer;
  for (;;) {
    const auto count = read(descriptor, buffer.data(), buffer.size());
    if (count == -1 && errno == EINTR)
      continue;
    if (count < 0 || static_cast<std::uint64_t>(count) > limit - total)
      return std::nullopt;
    if (count == 0)
      break;
    const std::string_view chunk(buffer.data(),
                                 static_cast<std::size_t>(count));
    digest.update(chunk);
    total += chunk.size();
    if (bytes)
      bytes->append(chunk);
    if (copy >= 0 && !writeAll(copy, chunk))
      return std::nullopt;
  }
  if (total != static_cast<std::uint64_t>(status.st_size))
    return std::nullopt;
  return TrackedOutputEntry{
      .name = {}, .owner = {}, .size = total, .digest = digest.finishHex()};
}

Descriptor openLinkedExecutable(const std::filesystem::path &path) {
  const auto parent = openPathDirectory(path.parent_path(), false);
  if (!parent)
    return Descriptor();
  const auto filename = path.filename().native();
  if (filename.empty() || filename == "." || filename == ".." ||
      filename.find('\0') != std::string::npos) {
    errno = EINVAL;
    return Descriptor();
  }
  return Descriptor(openat(parent.get(), filename.c_str(), kReadFlags));
}

std::optional<TrackedOutputPublication>
readRecord(int plan, std::string_view planKey, std::string &error) {
  const Descriptor file(openat(plan, kCurrent.data(), kReadFlags));
  if (!file) {
    error = systemError("cannot open tracked output publication record");
    return std::nullopt;
  }
  std::string bytes;
  if (streamFile(file.get(), true, kMaxTrackedRecordBytes, &bytes)) {
    if (auto record = decodeRecord(bytes, planKey))
      return record;
  }
  error = "invalid tracked output publication record";
  return std::nullopt;
}

Descriptor fileDirectory(int root, const std::string &name, bool create) {
  auto parent = directory(root, ".", false, true);
  for (std::size_t start = 0; parent;) {
    const auto separator = name.find('/', start);
    if (separator == name.npos)
      break;
    const auto component = name.substr(start, separator - start);
    parent = directory(parent.get(), component.c_str(), create, true);
    start = separator + 1;
  }
  return parent;
}

std::string relativeBasename(const std::string &name) {
  const auto separator = name.rfind('/');
  return separator == name.npos ? name : name.substr(separator + 1);
}

bool verifyFile(int directory, const char *name,
                const TrackedOutputEntry &entry, std::string *bytes = nullptr,
                bool executable = false) {
  const Descriptor file(openat(directory, name, kReadFlags));
  if (auto actual =
          streamFile(file.get(), true, entry.size, bytes, -1, executable))
    return actual->size == entry.size && actual->digest == entry.digest;
  return false;
}

bool verifyGeneration(int plan, const TrackedOutputPublication &record,
                      std::string &error, std::string_view selectedName = {},
                      std::string *selectedBytes = nullptr) {
  const auto generation =
      directory(plan, record.generation.c_str(), false, true);
  if (!generation || !verifyFile(generation.get(), kExecutable.data(),
                                 record.executable, nullptr, true)) {
    error = "missing or corrupt tracked output executable";
    return false;
  }
  const auto data = directory(generation.get(), kData.data(), false, true);
  if (!data) {
    error = systemError("cannot open tracked output data");
    return false;
  }
  for (const auto &entry : record.files) {
    const auto parent = fileDirectory(data.get(), entry.name, false);
    const auto filename = relativeBasename(entry.name);
    auto *bytes = entry.name == selectedName ? selectedBytes : nullptr;
    if (!parent || !verifyFile(parent.get(), filename.c_str(), entry, bytes)) {
      error = "missing or corrupt tracked output '" + entry.name + "'";
      return false;
    }
  }
  return true;
}

template <class Visit> void visitChildren(int directory, Visit visit) {
  const int descriptor = openat(directory, ".", kDirectoryFlags);
  if (descriptor < 0)
    return;
  DIR *entries = fdopendir(descriptor);
  if (!entries) {
    close(descriptor);
    return;
  }
  while (const auto *entry = readdir(entries)) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..")
      visit(name);
  }
  closedir(entries);
}

bool removeGeneration(int parent, const char *name, unsigned depth = 0) {
  if (depth > kMaxPathDepth + 2)
    return false;
  const auto child = directory(parent, name, false, true);
  if (child) {
    visitChildren(child.get(), [&](std::string_view item) {
      removeGeneration(child.get(), item.data(), depth + 1);
    });
    return unlinkat(parent, name, AT_REMOVEDIR) == 0 || errno == ENOENT;
  }
  // Remove a symlink itself and never walk its destination.
  return unlinkat(parent, name, 0) == 0 || errno == ENOENT;
}

void removePending(int plan, std::string_view name) {
  const auto generation = std::string(kGenerationPrefix) +
                          std::string(name.substr(kPendingPrefix.size()));
  if (removeGeneration(plan, generation.c_str()))
    unlinkat(plan, name.data(), 0);
}

void cleanupAbandoned(int plan, std::string_view currentGeneration) {
  // Pending records are created before generation directories, then renamed
  // to 'current' at commit. Successfully published generations stay readable.
  // The plan lock excludes other live writers for the whole transaction.
  visitChildren(plan, [&](std::string_view name) {
    if (!name.starts_with(kPendingPrefix))
      return;
    const auto nonce = name.substr(kPendingPrefix.size());
    if (!hexIdentity(nonce, kNonceDigits))
      return;
    struct stat status{};
    if (fstatat(plan, name.data(), &status, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(status.st_mode) || status.st_uid != geteuid() ||
        status.st_nlink != 1 || (status.st_mode & 0077))
      return;
    if (currentGeneration.ends_with(nonce))
      unlinkat(plan, name.data(), 0);
    else
      removePending(plan, name);
  });
}

class PendingGeneration final {
public:
  explicit PendingGeneration(int plan) : plan(plan) {}
  PendingGeneration(const PendingGeneration &) = delete;
  ~PendingGeneration() {
    if (recordName.empty())
      return;
    if (generationMade)
      removePending(plan, recordName);
    else
      unlinkat(plan, recordName.c_str(), 0);
  }

  bool start(TrackedOutputPublication &record, std::string &error) {
    std::array<unsigned char, kNonceDigits / 2> nonce{};
    if (getentropy(nonce.data(), nonce.size()) != 0) {
      error = systemError("cannot generate tracked output staging name");
      return false;
    }
    std::string digits;
    for (auto value : nonce) {
      constexpr std::string_view hex = "0123456789abcdef";
      digits.push_back(hex[value >> 4]);
      digits.push_back(hex[value & 15]);
    }
    record.generation = std::string(kGenerationPrefix) + digits;
    struct stat status{};
    if (fstatat(plan, record.generation.c_str(), &status,
                AT_SYMLINK_NOFOLLOW) == 0 ||
        errno != ENOENT) {
      error = "tracked output generation directory already exists or is "
              "inaccessible";
      return false;
    }
    auto candidate = std::string(kPendingPrefix) + digits;
    recordFile =
        Descriptor(openat(plan, candidate.c_str(), kCreateFlags, 0600));
    if (!recordFile) {
      error = systemError("cannot reserve tracked output generation");
      return false;
    }
    recordName = std::move(candidate);
    // Persist the recovery marker before making the generation's directory.
    if (fsync(recordFile.get()) || fsync(plan) ||
        mkdirat(plan, record.generation.c_str(), 0700)) {
      error = systemError("cannot create tracked output generation");
      return false;
    }
    generationMade = true;
    return true;
  }

  bool prepare(const TrackedOutputPublication &record, std::string &error) {
    const auto bytes = encodeRecord(record);
    if (bytes.size() > kMaxTrackedRecordBytes) {
      error = "tracked output publication record exceeds its byte limit";
      return false;
    }
    if (!writeAll(recordFile.get(), bytes) || fchmod(recordFile.get(), 0400) ||
        fsync(recordFile.get()) || fsync(plan)) {
      error = systemError("cannot prepare tracked output publication record");
      return false;
    }
    return true;
  }

  bool commit(std::string &error) {
    if (renameat(plan, recordName.c_str(), plan, kCurrent.data())) {
      error = systemError("cannot commit tracked output publication");
      return false;
    }
    recordName.clear();
    // The record is already visible to readers. Its final flush must not
    // report a failed publication after the atomic replacement has occurred.
    (void)fsync(plan);
    return true;
  }

private:
  int plan;
  Descriptor recordFile;
  std::string recordName;
  bool generationMade = false;
};

std::string digestBytes(std::string_view bytes) {
  Sha256 digest;
  digest.update(bytes);
  return digest.finishHex();
}

bool copyExecutable(int generation, const std::filesystem::path &linked,
                    TrackedOutputEntry &entry, std::string &error) {
  const auto input = openLinkedExecutable(linked);
  const Descriptor output(
      openat(generation, kExecutable.data(), kCreateFlags, 0600));
  auto identity = output && input
                      ? streamFile(input.get(), false,
                                   std::numeric_limits<std::int64_t>::max(),
                                   nullptr, output.get(), true)
                      : std::nullopt;
  if (!identity || identity->size == 0 || fchmod(output.get(), 0500) ||
      fsync(output.get())) {
    error = "cannot stage the linked executable for tracked output publication";
    return false;
  }
  entry = std::move(*identity);
  entry.name = kExecutable;
  return true;
}

bool stageFiles(int generation, std::span<const TrackedOutputFile> files,
                std::string &error) {
  const auto data = directory(generation, kData.data(), true, true);
  if (!data) {
    error = systemError("cannot create tracked output data directory");
    return false;
  }
  for (const auto &file : files) {
    const auto parent = fileDirectory(data.get(), file.name, true);
    const auto name = relativeBasename(file.name);
    const Descriptor output(
        parent ? openat(parent.get(), name.c_str(), kCreateFlags, 0600) : -1);
    if (!output || !writeAll(output.get(), file.bytes) ||
        fchmod(output.get(), 0400) || fsync(output.get()) ||
        fsync(parent.get())) {
      error = "cannot stage tracked output '" + file.name + "'";
      return false;
    }
  }
  return true;
}

bool matchesExecutable(const TrackedOutputPublication &record,
                       const std::filesystem::path &path) {
  const auto linked = openLinkedExecutable(path);
  const auto identity = streamFile(linked.get(), false, record.executable.size,
                                   nullptr, -1, true);
  return identity && identity->size == record.executable.size &&
         identity->digest == record.executable.digest;
}

} // namespace

std::optional<TrackedOutputPublication> matchTrackedOutputPublication(
    const std::filesystem::path &root, const TrackedOutputPlan &plan,
    const std::filesystem::path &linkedExecutable,
    std::span<const TrackedOutputProducerIdentity> producers,
    std::span<const TrackedOutputEntry> declaredFiles) {
  std::string error;
  const auto store = openPlan(root, plan.key, false, error);
  if (!store)
    return std::nullopt;
  auto record = readRecord(store.get(), plan.key, error);
  if (!record || record->plan != plan ||
      producers.size() != record->producers.size() ||
      declaredFiles.size() != record->files.size())
    return std::nullopt;

  TrackedOutputPublication expected{
      .plan = plan,
      .generation = {},
      .executable = {},
      .producers = {producers.begin(), producers.end()},
      .files = {declaredFiles.begin(), declaredFiles.end()}};
  for (auto &file : expected.files) {
    file.size = 0;
    file.digest = std::string(64, '0');
  }
  if (!normalizeRecord(expected, error) ||
      record->producers != expected.producers ||
      !std::ranges::equal(record->files, expected.files,
                          [](const auto &actual, const auto &declared) {
                            return actual.name == declared.name &&
                                   actual.owner == declared.owner;
                          }) ||
      !matchesExecutable(*record, linkedExecutable) ||
      !verifyGeneration(store.get(), *record, error))
    return std::nullopt;
  record->cacheHit = true;
  return record;
}

std::optional<TrackedOutputPublication> publishTrackedOutputs(
    const std::filesystem::path &root, const TrackedOutputPlan &plan,
    const std::filesystem::path &linkedExecutable,
    std::span<const TrackedOutputProducerIdentity> producers,
    std::span<const TrackedOutputFile> files, std::string &error,
    const std::function<bool(const TrackedOutputPublication &, std::string &)>
        &beforeCommit) {
  error.clear();
  const auto ready = [&](const TrackedOutputPublication &publication) {
    if (!beforeCommit || beforeCommit(publication, error))
      return true;
    if (error.empty())
      error = "tracked output publication was rejected before commit";
    return false;
  };
  TrackedOutputPublication record{
      .plan = plan,
      .generation = {},
      .executable = {},
      .producers = {producers.begin(), producers.end()},
      .files = {}};
  if (files.size() > kMaxTrackedOutputFiles) {
    error = "too many tracked output files";
    return std::nullopt;
  }
  std::size_t total = 0;
  for (const auto &file : files) {
    if (file.bytes.size() > kMaxTrackedOutputBytes ||
        file.bytes.size() > kMaxTrackedOutputTotalBytes - total) {
      error = "tracked output byte limit exceeded";
      return std::nullopt;
    }
    total += file.bytes.size();
    record.files.push_back({.name = file.name,
                            .owner = file.owner,
                            .size = file.bytes.size(),
                            .digest = digestBytes(file.bytes)});
  }
  if (!normalizeRecord(record, error))
    return std::nullopt;
  const auto store = openPlan(root, plan.key, true, error);
  if (!store)
    return std::nullopt;
  std::string cacheError;
  auto current = readRecord(store.get(), plan.key, cacheError);
  cleanupAbandoned(store.get(), current ? std::string_view(current->generation)
                                        : std::string_view{});
  if (current && current->plan == plan &&
      current->producers == record.producers &&
      current->files == record.files &&
      matchesExecutable(*current, linkedExecutable) &&
      verifyGeneration(store.get(), *current, cacheError)) {
    current->cacheHit = true;
    if (!ready(*current))
      return std::nullopt;
    return current;
  }

  // Build the complete generation under a unique name. The pending record
  // owns it until the single commit point transfers it to published storage.
  PendingGeneration transaction(store.get());
  if (!transaction.start(record, error))
    return std::nullopt;
  const auto generation =
      directory(store.get(), record.generation.c_str(), false, true);
  if (!generation) {
    error = systemError("cannot open tracked output generation");
    return std::nullopt;
  }
  if (!copyExecutable(generation.get(), linkedExecutable, record.executable,
                      error) ||
      !stageFiles(generation.get(), files, error) ||
      !verifyGeneration(store.get(), record, error) ||
      !transaction.prepare(record, error) || !ready(record) ||
      !transaction.commit(error))
    return std::nullopt;
  return record;
}

std::optional<TrackedOutputPublication>
readTrackedOutputPublication(const std::filesystem::path &root,
                             std::string_view planKey, std::string &error) {
  const auto store = openPlan(root, std::string(planKey), false, error);
  if (!store)
    return std::nullopt;
  auto record = readRecord(store.get(), planKey, error);
  if (!record || !verifyGeneration(store.get(), *record, error))
    return std::nullopt;
  return record;
}

std::optional<std::string> readTrackedOutput(const std::filesystem::path &root,
                                             std::string_view planKey,
                                             std::string_view name,
                                             std::string &error) {
  const std::string requestedName(name);
  if (const auto invalid = validateTrackedOutputNames({&requestedName, 1})) {
    error = *invalid;
    return std::nullopt;
  }
  const auto store = openPlan(root, std::string(planKey), false, error);
  if (!store)
    return std::nullopt;
  const auto record = readRecord(store.get(), planKey, error);
  if (!record)
    return std::nullopt;
  if (std::ranges::find(record->files, name, &TrackedOutputEntry::name) ==
      record->files.end()) {
    error = "tracked output '" + requestedName +
            "' is not in the current publication";
    return std::nullopt;
  }
  std::string bytes;
  if (!verifyGeneration(store.get(), *record, error, name, &bytes))
    return std::nullopt;
  return bytes;
}

#else

std::optional<TrackedOutputPublication>
matchTrackedOutputPublication(const std::filesystem::path &,
                              const TrackedOutputPlan &,
                              const std::filesystem::path &,
                              std::span<const TrackedOutputProducerIdentity>,
                              std::span<const TrackedOutputEntry>) {
  return std::nullopt;
}

std::optional<TrackedOutputPublication> publishTrackedOutputs(
    const std::filesystem::path &, const TrackedOutputPlan &,
    const std::filesystem::path &,
    std::span<const TrackedOutputProducerIdentity>,
    std::span<const TrackedOutputFile>, std::string &error,
    const std::function<bool(const TrackedOutputPublication &, std::string &)>
        &) {
  error = "tracked output publication is unavailable on this host";
  return std::nullopt;
}

std::optional<TrackedOutputPublication>
readTrackedOutputPublication(const std::filesystem::path &, std::string_view,
                             std::string &error) {
  error = "tracked output publication is unavailable on this host";
  return std::nullopt;
}

std::optional<std::string> readTrackedOutput(const std::filesystem::path &,
                                             std::string_view, std::string_view,
                                             std::string &error) {
  error = "tracked output publication is unavailable on this host";
  return std::nullopt;
}

#endif // _WIN32

} // namespace lang::driver
