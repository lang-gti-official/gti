// Authenticate the exact binary payload and reject malformed cache names.
#include "unit_test.h"
#if defined(__APPLE__) || defined(__linux__)
#include "../../src/compiler/verified_macro_unit.h"
#include "../../src/driver/procedural_store.h"
#include "../../src/driver/procedural_worker.h"
#include "gti/driver/project_records.h"
#include <algorithm>
#include <filesystem>
#include <iostream>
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
  require(ProjectRecords::ownOnly(), "a clean build counted one as read");
  ProjectRecords::read("another build's record");
  require(access->read("query", "macro") == "proof",
          "a build with earlier records does not read it");
  std::filesystem::remove_all(cache.parent_path());
  std::filesystem::remove_all(std::string(getpwuid(geteuid())->pw_dir) +
                              "/.gti-macro-producers-v1/" + space);
  return 0;
}
#endif
