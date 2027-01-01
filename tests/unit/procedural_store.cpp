// Authenticate the exact binary payload and reject malformed cache names.
#include "unit_test.h"
#if defined(__APPLE__) || defined(__linux__)
#include "../../src/compiler/verified_macro_unit.h"
#include "../../src/driver/procedural_store.h"
#include "../../src/driver/procedural_worker.h"
#include "gti/driver/project_records.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <source_location>
#include <sys/wait.h>
#include <thread>
#include <vector>

GTI_UNIT_TEST(procedural_store) {
  auto require = [](bool ok) {
    if (!ok)
      std::abort();
  };
  using namespace lang::driver::worker::saved;
  // RFC 4231, test case 1, split across the prefix and payload.
  const auto tag = mac(std::string(20, '\x0b'), "Hi ", "There");
  require(matches(
      tag, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
  require(!matches(tag, tag.substr(1)));
  require(!matches(tag, mac(std::string(20, '\x0b'), "Hi ", {"There\0", 6})));
  require(validName(tag) && !validName("../" + tag.substr(3)));
  // Cancellation after a durable write but before rename leaves the old
  // generation readable and drops only the unfinished temporary.
  char path[] = "/tmp/gti-store-XXXXXX";
  require(mkdtemp(path));
  File dir(open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC));
  {
    Temporary old(dir.fd), pending(dir.fd);
    require(old.writeBytes({}, "first", true) && old.publish("record"));
    require(pending.writeBytes({}, "second", true));
    require(!pending.publish("record", [] { return true; }));
  }
  require(readFile(openFile(dir.fd, "record").fd, 10) == "first");
  // A directory's lifetime starts with the first record that needs it, and
  // nothing replaces a value that is there, usable or not.
  require(lifetime(path, false).empty());
  const auto value = lifetime(path, true);
  require(value.size() == 32 && lifetime(path, true) == value &&
          lifetime(path, false) == value);
  // Of several that start at once, one creates the value. The others read it,
  // or go without while it is incomplete.
  for (int round = 0; round < 50; ++round) {
    require(!unlinkat(dir.fd, "macro-lifetime-v1", 0));
    std::array<std::string, 8> seen;
    {
      std::vector<std::jthread> racing;
      for (auto &one : seen)
        racing.emplace_back([&] { one = lifetime(path, true); });
    }
    const auto kept = lifetime(path, false);
    require(kept.size() == 32 && kept != value);
    for (const auto &one : seen)
      require(one.empty() || one == kept);
    require(std::ranges::find(seen, kept) != seen.end());
  }
  require(!truncate((std::string(path) + "/macro-lifetime-v1").c_str(), 31));
  require(lifetime(path, true).empty());
  require(!unlinkat(dir.fd, "macro-lifetime-v1", 0));
  require(!symlinkat("elsewhere", dir.fd, "macro-lifetime-v1") &&
          lifetime(path, true).empty());
  require(!unlinkat(dir.fd, "macro-lifetime-v1", 0));
  require(!unlinkat(dir.fd, "record", 0) && !rmdir(path));
  require(lifetime(path, true).empty());
  return 0;
}

// A project's proof is no producer proof, under any name, and the reverse.
GTI_UNIT_TEST(procedural_store_project) {
  using namespace lang::driver::worker::saved;
  std::array<unsigned char, 32> random{};
  std::string space;
  auto require = [](bool ok) {
    if (!ok)
      std::abort();
  };
  require(!getentropy(random.data(), random.size()));
  for (const auto byte : random)
    for (const auto digit : {byte >> 4, byte & 15})
      space += "0123456789abcdef"[digit];
  require(!setenv("GTI_MACRO_CACHE_NAMESPACE", space.c_str(), 1));
  const std::string name(64, 'a'), one(64, '1'), two(64, '2');
  const Store shared(name, Record::Producer);
  require(shared.available() &&
          !Store(name, Record::Producer, one).available() &&
          !Store(name, Record::Project).available() &&
          !Store({}, Record::Project).available());
  const auto root = std::string(getpwuid(geteuid())->pw_dir) +
                    "/.gti-macro-producers-v1/" + space;
  const auto producer = root + "/" + name, project = root + "/project-" + name;
  std::string bytes;
  const auto finds = [&](Record record, const std::string &binding) {
    return Store(name, record, binding).read(100, bytes);
  };
  using enum Store::Lookup;
  require(Store(name, Record::Project, one).publish("proof", {}));
  require(finds(Record::Producer, {}) == Miss);
  require(finds(Record::Project, one) == Hit && bytes == "proof");
  require(finds(Record::Project, two) == Invalid);
  require(!rename(project.c_str(), producer.c_str()));
  require(finds(Record::Producer, {}) == Invalid);
  require(Store(name, Record::Producer).publish("proof", {}));
  require(finds(Record::Producer, {}) == Hit);
  require(!rename(producer.c_str(), project.c_str()));
  require(finds(Record::Project, one) == Invalid);
  require(!unlink(project.c_str()));

  // A record of one project under another's name and with the same lifetime
  // value is refused by its HMAC, not missed for its name.
  auto first = projectStore("proof", "/first", "macro", one);
  auto second = projectStore("proof", "/second", "macro", one);
  require(first.publish("bytes", {}) && first.name() != second.name());
  require(second.read(100, bytes) == Miss);
  require(!rename((root + "/" + first.name()).c_str(),
                  (root + "/" + second.name()).c_str()));
  require(second.read(100, bytes) == Invalid);
  require(!unlink((root + "/" + second.name()).c_str()) &&
          !rmdir(root.c_str()));
  std::filesystem::remove_all(std::string(getpwuid(geteuid())->pw_dir) +
                              "/.gti-macro-expansions-v1/" + space);
  return 0;
}

// A clean build never reads a project's proof, also when the directory gets
// one while it runs, as from another process.
GTI_UNIT_TEST_OWN_ENGINE(procedural_store_clean_build) {
  using namespace lang::driver::worker::saved;
  using lang::driver::ProjectRecords;
  auto require = [](bool ok, const char *what) {
    if (!ok) {
      std::cerr << what << '\n';
      std::exit(1);
    }
  };
  std::array<unsigned char, 32> random{};
  std::string space;
  require(!getentropy(random.data(), random.size()), "no entropy");
  for (const auto byte : random)
    for (const auto digit : {byte >> 4, byte & 15})
      space += "0123456789abcdef"[digit];
  require(!setenv("GTI_MACRO_CACHE_NAMESPACE", space.c_str(), 1) &&
              !setenv("GTI_MACRO_ENGINE", "interpreter", 1) &&
              !unsetenv("GTI_MACRO_DISABLE_CACHE"),
          "no environment");
  char program[] = "gti";
  char *arguments[] = {program, nullptr};
  require(!lang::driver::worker::configure(1, arguments) &&
              !lang::proceduralExecutor() && !lang::macroProofAccess(),
          "the interpreter installed a native engine");
  require(!unsetenv("GTI_MACRO_ENGINE") &&
              !lang::driver::worker::configure(1, arguments) &&
              lang::proceduralExecutor(),
          "native is not the default engine");
  const auto *access = lang::macroProofAccess();
  require(access != nullptr, "no proof host");
  const auto cache =
      std::filesystem::absolute("procedural-store-clean") / "cache";
  std::filesystem::remove_all(cache.parent_path());
  ProjectRecords::open(cache);
  std::filesystem::create_directories(cache);
  using Reach = lang::MacroProofAccess::Reach;
  require(access->saves() == Reach::Shared, "the build is not clean");
  access->write("query", "macro", "proof", Reach::Project);
  require(std::filesystem::is_regular_file(cache / "macro-lifetime-v1"),
          "no project record was saved");
  require(access->read("query", "macro").empty(), "a clean build read one");
  require(access->readFrom &&
              access->readFrom("query", "macro", Reach::Project).empty(),
          "a scoped read bypassed the clean build guard");
  require(ProjectRecords::ownOnly(), "a clean build counted one as read");
  access->write("both", "second", "shared", Reach::Shared);
  ProjectRecords::read("another build's record");
  require(access->read("query", "macro") == "proof",
          "a build with earlier records does not read it");
  access->write("both", "second", "project", Reach::Project);
  require(access->read("both", "second") == "shared" &&
              access->readFrom("both", "second", Reach::Shared) == "shared" &&
              access->readFrom("both", "second", Reach::Project) == "project",
          "a shared record hid the independent project candidate");
  require(access->readFrom("query", "macro", Reach::Shared).empty() &&
              access->readFrom("both", "second", Reach::None).empty() &&
              access->readFrom("different", "second", Reach::Project).empty(),
          "a scoped read accepted a different authority or query");
  // A deferred publication must recheck the overlay guard even if it was
  // authorized at preparation time. Neither candidate may be replaced.
  const bool allowed = lang::driver::worker::allowSaving(false);
  require(access->saves() == Reach::None, "an overlay authorized publication");
  access->write("both", "second", "dirty", Reach::Shared);
  access->write("both", "second", "dirty", Reach::Project);
  lang::driver::worker::allowSaving(allowed);
  access->write("both", "second", "dirty", Reach::None);
  require(access->readFrom("both", "second", Reach::Shared) == "shared" &&
              access->readFrom("both", "second", Reach::Project) == "project",
          "an unauthorized publication replaced an authenticated proof");
  require(std::filesystem::remove(cache / "macro-lifetime-v1") &&
              access->readFrom("both", "second", Reach::Project).empty(),
          "a scoped read ignored the project lifetime");
  std::filesystem::remove_all(cache.parent_path());
  for (const char *kind : {"producers", "expansions"})
    std::filesystem::remove_all(std::string(getpwuid(geteuid())->pw_dir) +
                                "/.gti-macro-" + kind + "-v1/" + space);
  return 0;
}

namespace {
namespace fs = std::filesystem;
namespace saved = lang::driver::worker::saved;
using saved::Record;
using saved::Store;
using Lookup = Store::Lookup;

std::function<void()> cleanup; // Before a failure exits past destructors.
void check(bool ok, std::source_location at = std::source_location::current()) {
  if (ok)
    return;
  std::cerr << "procedural_store.cpp:" << at.line() << ": failed\n";
  if (cleanup)
    cleanup();
  std::exit(1);
}

// A namespace of its own for this process and the ones it starts. Records are
// one block of 4 KiB unless a test says otherwise.
struct Space {
  std::string name;
  std::array<fs::path, 3> stores;
  // Another namespace, on the stores' volume, which the working directory may
  // not share: files can be renamed and linked between the two.
  fs::path elsewhere;
  pid_t owner = getpid();
  Space() {
    std::array<unsigned char, 32> random{};
    check(!getentropy(random.data(), random.size()));
    for (const auto byte : random)
      for (const auto digit : {byte >> 4, byte & 15})
        name += "0123456789abcdef"[digit];
    check(!setenv("GTI_MACRO_CACHE_NAMESPACE", name.c_str(), 1));
    const fs::path home(getpwuid(geteuid())->pw_dir);
    stores = {home / ".gti-macro-producers-v1" / name,
              home / ".gti-macro-libraries-v1" / name,
              home / ".gti-macro-expansions-v1" / name};
    auto other = name;
    other[0] = other[0] == 'a' ? 'b' : 'a';
    elsewhere = stores[1].parent_path() / other;
    cleanup = [this] { remove(); };
  }
  Space(const Space &) = delete;
  ~Space() {
    remove();
    cleanup = {};
  }
  void remove() const {
    if (getpid() != owner)
      return;
    for (const auto &store : stores) {
      std::error_code ignored;
      if (!fs::is_symlink(store))
        fs::permissions(store, fs::perms::owner_all, ignored);
      fs::remove_all(store, ignored);
    }
    std::error_code ignored;
    fs::remove_all(elsewhere, ignored);
  }
  fs::path usage() const { return stores[2] / ".usage-v1"; }
  // What the records take, seen from outside the store's own code.
  std::uint64_t taken() const {
    std::uint64_t sum = 0;
    for (const auto &store : stores)
      if (fs::exists(store))
        for (const auto &one : fs::directory_iterator(store))
          if (one.path().filename().string()[0] != '.' &&
              one.is_regular_file() && !one.is_symlink())
            sum += (one.file_size() + 4095) / 4096 * 4096;
    return sum;
  }
  std::uint64_t total() const {
    std::ifstream file(usage());
    std::uint64_t bytes = 0;
    file >> bytes;
    return bytes;
  }
};
std::string id(unsigned n) {
  auto text = std::to_string(n);
  return std::string(64 - text.size(), '0') + text;
}
fs::path path(const Space &space, Record kind, unsigned n) {
  return space.stores[kind == Record::Expansion ? 2 : kind == Record::Library] /
         id(n);
}
Lookup find(unsigned n, Record kind = Record::Library) {
  std::string bytes;
  const auto found = Store(id(n), kind).read(1u << 20, bytes);
  check(found != Lookup::Hit || bytes.starts_with("record " + id(n)));
  return found;
}
bool save(unsigned n, Record kind = Record::Library, size_t size = 100) {
  auto bytes = "record " + id(n);
  bytes.resize(std::max(size, bytes.size()), 'x');
  return Store(id(n), kind).publish(bytes, {});
}
void used(const fs::path &file, long long secondsAgo) {
  const timespec at{static_cast<time_t>(time(nullptr) - secondsAgo), 0};
  const timespec both[2] = {at, at};
  check(!utimensat(AT_FDCWD, file.c_str(), both, AT_SYMLINK_NOFOLLOW));
}
unsigned scans, removals;
void counting(const char *step) {
  scans += std::string_view(step) == "scanned";
  removals += std::string_view(step) == "unlinked";
}
constexpr std::uint64_t block = 4096;
constexpr Record kinds[] = {Record::Producer, Record::Library,
                            Record::Expansion};
} // namespace

// One bound over the three stores, the least recently used record first.
GTI_UNIT_TEST(procedural_store_bound) {
  check(saved::byteLimit == std::uint64_t(2) << 30);
  const Space space;
  saved::byteLimit = 8 * block;
  for (unsigned n = 0; n < 8; ++n) {
    check(save(n, kinds[n % 3]));
    used(path(space, kinds[n % 3], n), 1000 - n);
  }
  check(space.taken() == 8 * block && space.total() == 8 * block);
  // A hit is a use: 0 goes to the end of the order. One record too many
  // leaves seven, of whichever store.
  check(find(0, Record::Producer) == Lookup::Hit);
  check(save(8));
  check(space.taken() == 7 * block && space.total() == 7 * block);
  check(find(1, kinds[1]) == Lookup::Miss && find(2, kinds[2]) == Lookup::Miss);
  for (unsigned n : {0u, 3u, 4u, 5u, 6u, 7u})
    check(find(n, kinds[n % 3]) == Lookup::Hit);
  check(find(8) == Lookup::Hit);
  // An evicted record can be saved again.
  check(save(1, kinds[1]) && find(1, kinds[1]) == Lookup::Hit);

  // A record over the bound is not written. One that just fits stays alone.
  check(!save(9, Record::Library, 8 * block) && find(9) == Lookup::Miss &&
        space.taken() == 8 * block);
  check(save(9, Record::Library, 8 * block - 64) && find(9) == Lookup::Hit &&
        space.taken() == 8 * block);

  // 0 is no bound.
  saved::byteLimit = 0;
  for (unsigned n = 10; n < 40; ++n)
    check(save(n));
  check(space.taken() == 38 * block && space.total() == 38 * block);
  saved::byteLimit = 8 * block;
  check(save(40) && space.taken() == 7 * block);

  // An editor that saves one library for each edit stays within the bound and
  // lists the directories once for each eighth of it, not once for each edit.
  saved::byteLimit = 64 * block;
  saved::storeStep = counting;
  scans = removals = 0;
  for (unsigned n = 100; n < 1100; ++n) {
    check(save(n) && space.taken() <= saved::byteLimit);
    check(find(n) == Lookup::Hit);
  }
  check(removals >= 1000 - 64 && scans <= 1000 / 8 + 1);
  // Hits and publications within the bound list nothing.
  saved::byteLimit = 1000 * block;
  scans = 0;
  for (unsigned n = 2000; n < 2100; ++n)
    check(save(n) && find(n) == Lookup::Hit);
  check(!scans);
  return 0;
}

// Nothing but this program's records counts or goes, and no link is followed.
GTI_UNIT_TEST(procedural_store_bound_foreign) {
  const Space space;
  check(save(0) && save(1, Record::Producer));
  // A second namespace keeps a record far older than any here.
  const auto &elsewhere = space.elsewhere;
  check(fs::create_directory(elsewhere));
  fs::permissions(elsewhere, fs::perms::owner_all);
  const auto outside = elsewhere / "outside";
  fs::create_directory(outside);
  const std::string content(3 * block, 'f');
  const auto put = [&](const fs::path &file) {
    std::ofstream(file) << content;
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    used(file, 1000000);
    return file;
  };
  const auto library = space.stores[1], proofs = space.stores[0];
  std::vector<fs::path> foreign{
      put(elsewhere / id(1)),
      put(outside / "target"),
      put(library / "notes"),
      put(library / id(1).substr(1)),
      put(library / (id(1) + "0")),
      put(library / ("A" + id(1).substr(1))),
      put(library / ("project-" + id(1))),
      put(proofs / ("project-" + id(1).substr(1))),
      put(proofs / ("." + id(1))),
      put(library / (".pending-" + id(1).substr(0, 32) + "0"))};
  fs::create_symlink(outside / "target", library / id(50));
  used(library / id(50), 1000000);
  fs::create_directory(library / id(51));
  foreign.push_back(put(library / id(51) / id(52)));
  check(!mkfifo((library / id(53)).c_str(), 0600));
  // Records under a name of ours do go, whoever wrote them.
  const auto project = put(proofs / ("project-" + id(2)));
  const auto old = put(proofs / id(3));

  saved::byteLimit = 4 * block;
  for (unsigned n = 60; n < 80; ++n)
    check(save(n) && find(n) == Lookup::Hit);
  check(!fs::exists(project) && !fs::exists(old));
  for (const auto &file : foreign)
    check(fs::is_regular_file(file) && fs::file_size(file) == content.size());
  check(fs::is_symlink(library / id(50)) && fs::is_fifo(library / id(53)));

  // A store that became a link is not entered.
  fs::rename(library, outside / "library");
  fs::create_directory_symlink(outside / "library", library);
  const auto before = std::distance(fs::directory_iterator(outside / "library"),
                                    fs::directory_iterator{});
  for (unsigned n = 80; n < 100; ++n)
    save(n, Record::Producer);
  check(before == std::distance(fs::directory_iterator(outside / "library"),
                                fs::directory_iterator{}));
  fs::remove(library);
  return 0;
}

// The total is a hint. Without a usable one the records are listed again.
GTI_UNIT_TEST(procedural_store_bound_usage) {
  const Space space;
  check(fs::create_directory(space.elsewhere));
  const auto outside = space.elsewhere / "usage";
  saved::byteLimit = 4 * block;
  saved::storeStep = counting;
  const auto file = space.usage();
  const auto write = [&](const fs::path &to, const std::string &text) {
    std::ofstream(to) << text;
    fs::permissions(to, fs::perms::owner_read | fs::perms::owner_write);
  };
  const auto line = [](unsigned long long bytes, long long scanned) {
    char text[64];
    std::snprintf(text, sizeof text, "%020llu %020lld\n", bytes, scanned);
    return std::string(text);
  };
  const auto now = static_cast<long long>(time(nullptr));
  const std::vector<std::function<void()>> damage{
      [&] { fs::remove(file); }, [&] { fs::resize_file(file, 0); },
      [&] { fs::resize_file(file, 20); },
      [&] { write(file, std::string(42, '\0')); },
      [&] { write(file, std::string(42, '9')); },
      [&] { write(file, "-" + line(0, now).substr(1)); },
      [&] { write(file, line(0, now) + "more"); },
      // The last scan is a day old, or from a clock that was set back.
      [&] { write(file, line(0, now - 2 * 24 * 60 * 60)); },
      [&] { write(file, line(0, now + 1000)); },
      [&] { write(file, line(~0ull, now)); },
      [&] { fs::permissions(file, fs::perms::all); },
      [&] {
        write(outside, line(0, now));
        fs::remove(file);
        fs::create_symlink(outside, file);
      },
      [&] {
        fs::remove(file);
        fs::create_hard_link(outside, file);
      },
      [&] {
        fs::remove(file);
        check(!mkfifo(file.c_str(), 0600));
      }};
  unsigned next = 0;
  for (const auto &harm : damage) {
    saved::byteLimit = 0;
    while (space.taken() < 6 * block)
      check(save(next++));
    saved::byteLimit = 4 * block;
    harm();
    scans = 0;
    check(save(next++) && scans == 1);
    check(space.taken() <= 4 * block && space.total() == space.taken());
    check(fs::is_regular_file(fs::symlink_status(file)));
    check(!fs::exists(outside) || fs::file_size(outside) == 42);
    scans = 0;
    const bool full = space.taken() == 4 * block;
    check(save(next++) && scans == unsigned(full));
  }
  // A directory cannot be replaced: every publication lists the records.
  fs::remove(file);
  fs::create_directory(file);
  for (scans = 0; scans < 10;) {
    const auto was = scans;
    check(save(next++) && scans == was + 1 && space.taken() <= 4 * block);
  }
  check(fs::is_directory(file));
  return 0;
}

// Neither a clock that was set back nor records from the future pin a record
// or empty the store.
GTI_UNIT_TEST(procedural_store_bound_clock) {
  const Space space;
  saved::byteLimit = 8 * block;
  for (unsigned n = 0; n < 8; ++n) {
    check(save(n));
    used(path(space, Record::Library, n),
         n < 4 ? -1000000 - long(n) : 1000 - long(n));
  }
  // Those from the future go first, the nearest of them before the others.
  check(save(8) && space.taken() == 7 * block);
  check(find(0) == Lookup::Miss && find(1) == Lookup::Miss);
  for (unsigned n = 2; n < 9; ++n)
    check(find(n) == Lookup::Hit);
  // A hit gives such a record the present time.
  check(save(9) && save(10) && space.taken() == 7 * block);
  check(find(2) == Lookup::Miss && find(10) == Lookup::Hit);
  // All from the future: still no more than the excess goes.
  for (const auto &one : fs::directory_iterator(space.stores[1]))
    used(one.path(), -5000);
  check(save(11) && save(12) && space.taken() == 7 * block);
  check(find(12) == Lookup::Hit);
  return 0;
}

// Whoever is killed between two steps leaves a total that is not too low,
// records that are whole, and a store that the next publication brings back
// within its bound.
GTI_UNIT_TEST(procedural_store_bound_killed) {
  const Space space;
  static std::string stop;
  static unsigned after;
  unsigned next = 0;
  for (const auto &[step, count] :
       std::initializer_list<std::pair<const char *, unsigned>>{
           {"written", 0},
           {"raised", 0},
           {"renamed", 0},
           {"scanned", 0},
           {"unlinked", 0},
           {"unlinked", 1},
           {"unlinked", 2},
           {"lowering", 0}}) {
    saved::byteLimit = 16 * block;
    for (unsigned n = 0; n < 40 && space.taken() < 16 * block; ++n)
      check(save(next++));
    check(space.taken() == 16 * block && space.total() == 16 * block);
    const auto fresh = next++;
    stop = step;
    after = count;
    const auto child = fork();
    check(child >= 0);
    if (!child) {
      saved::storeStep = [](const char *at) {
        if (stop == at && !after--)
          kill(getpid(), SIGKILL);
      };
      save(fresh);
      _exit(0);
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGKILL);
    check(space.total() >= space.taken());
    for (unsigned n = 0; n < next; ++n)
      check(find(n) != Lookup::Invalid);
    const bool renamed = stop != "written" && stop != "raised";
    check((find(fresh) == Lookup::Hit) == renamed);
    // No lock outlives its holder.
    check(save(next++) && space.taken() <= 16 * block &&
          space.total() >= space.taken());
  }
  return 0;
}

// Compilers of this and of the earlier kind publish, read and evict at once.
// A reader finds a whole record or none.
GTI_UNIT_TEST(procedural_store_bound_concurrent) {
  const Space space;
  saved::byteLimit = 6 * block;
  const std::string binding(64, 'b');
  // One name that every process writes, with contents of its own.
  const auto slot = [&](unsigned writer) {
    return Store(id(7), Record::Project, binding)
        .publish("slot " + std::string(5000, char('a' + writer)), {});
  };
  const auto whole = [&] {
    std::string bytes;
    const auto found =
        Store(id(7), Record::Project, binding).read(1u << 20, bytes);
    check(found != Lookup::Invalid);
    check(found != Lookup::Hit ||
          (bytes.size() == 5005 &&
           bytes == "slot " + std::string(5000, bytes.back())));
  };
  check(slot(0));
  const auto project = space.stores[0] / ("project-" + id(7));
  std::string authentic;
  {
    std::ifstream file(project);
    authentic.assign(std::istreambuf_iterator<char>(file), {});
  }
  // An open descriptor keeps its bytes when the record goes.
  const auto held = saved::openFile(
      open(space.stores[0].c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC),
      project.filename().c_str());
  used(project, 5000);
  for (unsigned n = 0; n < 7; ++n)
    check(save(n));
  check(!fs::exists(project));
  std::string kept(authentic.size(), 0);
  check(pread(held.fd, kept.data(), kept.size(), 0) ==
            static_cast<ssize_t>(kept.size()) &&
        kept == authentic);

  std::vector<pid_t> children;
  for (unsigned writer = 0; writer < 6; ++writer) {
    const auto child = fork();
    check(child >= 0);
    if (child) {
      children.push_back(child);
      continue;
    }
    const auto work = [&](unsigned seed) {
      for (unsigned n = 0; n < 150; ++n) {
        if (writer == 5) {
          // A compiler that keeps no total and locks its own store only.
          const saved::File dir(open(space.stores[0].c_str(),
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC));
          saved::Temporary tmp(dir.fd);
          check(tmp.writeBytes({}, authentic, true));
          saved::Lock lock(dir.fd);
          check(bool(lock) && tmp.publish(project.filename().c_str()));
        } else {
          check(save(seed + n % 12, kinds[n % 3]));
          check(slot(writer));
        }
        whole();
        check(find((n * 7) % 24, kinds[n % 3]) != Lookup::Invalid);
      }
    };
    {
      std::jthread one(work, 0), two(work, 12);
    }
    _exit(0);
  }
  for (const auto child : children) {
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          !WEXITSTATUS(status));
  }
  // Once all are done the total is not too low, but for one compiler's
  // uncounted records, and the next publication restores the bound.
  check(save(100));
  check(space.taken() <= saved::byteLimit + 2 * block);
  for (const auto &store : space.stores)
    for (const auto &one : fs::directory_iterator(store))
      check(!one.path().filename().string().starts_with(".pending-"));
  return 0;
}

// An eviction that starts while another process has raised the total and not
// yet renamed its record still counts that record.
GTI_UNIT_TEST(procedural_store_bound_overlap) {
  const Space space;
  saved::byteLimit = 8 * block;
  for (unsigned n = 0; n < 8; ++n)
    check(save(n));
  static int ready[2];
  static pid_t child = -1;
  check(!pipe(ready));
  saved::storeStep = [](const char *step) {
    if (std::string_view(step) != "evicting" || child > 0)
      return;
    child = fork();
    check(child >= 0);
    char byte = 0;
    if (child) {
      check(read(ready[0], &byte, 1) == 1);
      return;
    }
    saved::storeStep = [](const char *at) {
      if (std::string_view(at) == "raised") {
        check(write(ready[1], "r", 1) == 1);
        usleep(200000);
      }
    };
    saved::byteLimit = 0;
    _exit(!save(20));
  };
  check(save(8));
  int status = 0;
  check(child > 0 && waitpid(child, &status, 0) == child && !status);
  check(find(20) == Lookup::Hit && space.taken() <= 8 * block &&
        space.total() >= space.taken());
  return 0;
}

// An eviction that cannot do its work leaves the records and the build alone.
GTI_UNIT_TEST(procedural_store_bound_failures) {
  const Space space;
  saved::byteLimit = 4 * block;
  for (unsigned n = 0; n < 4; ++n)
    check(save(n, Record::Producer));
  // A store it may not write is not used.
  if (geteuid()) {
    fs::permissions(space.stores[0],
                    fs::perms::owner_read | fs::perms::owner_exec);
    check(!save(4) && find(0, Record::Producer) != Lookup::Hit);
    fs::permissions(space.stores[0], fs::perms::owner_all);
    check(find(0, Record::Producer) == Lookup::Hit);
  }
#ifdef __APPLE__
  // A record it cannot remove: the next one goes instead.
  const auto fixed = path(space, Record::Producer, 0);
  used(fixed, 5000);
  check(!chflags(fixed.c_str(), UF_IMMUTABLE));
  check(save(4, Record::Producer) && space.taken() <= 4 * block &&
        space.total() == space.taken() && fs::exists(fixed));
  check(!chflags(fixed.c_str(), 0));
#endif
  // The read-only probe above runs only for non-root users. Create the
  // library namespace independently before testing its mode on every host.
  check(Store(id(5), Record::Library).available());
  // A store it cannot see: the total must stay as it is, not drop.
  fs::permissions(space.stores[1],
                  fs::perms::owner_all | fs::perms::group_read);
  check(!Store(id(5), Record::Library).available());
  const auto was = space.total();
  check(save(5, Record::Producer) && space.total() == was + block);
  fs::permissions(space.stores[1], fs::perms::owner_all);
  check(save(6, Record::Producer) && space.taken() <= 4 * block &&
        space.total() == space.taken());
  // A cancelled request still saved its record. The next one evicts.
  while (space.taken() < 4 * block)
    check(save(10 + unsigned(space.taken() / block)));
  static bool stop = false;
  saved::storeStep = [](const char *step) {
    stop |= std::string_view(step) == "scanned";
  };
  check(Store(id(30), Record::Library).publish("record " + id(30), [] {
    return stop;
  }));
  saved::storeStep = nullptr;
  check(find(30) == Lookup::Hit && space.taken() == 5 * block &&
        space.total() >= space.taken());
  check(save(31) && space.taken() <= 4 * block);
  // Another process that evicts, or hangs while it does, holds up nobody.
  const saved::File role(
      open(space.stores[2].c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  check(!flock(role.fd, LOCK_EX));
  for (unsigned n = 40; n < 46; ++n)
    check(save(n) && find(n) == Lookup::Hit);
  check(space.taken() > 4 * block && !flock(role.fd, LOCK_UN));
  check(save(46) && space.taken() <= 4 * block);
  return 0;
}
#endif
