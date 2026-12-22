// Authenticate the exact binary payload and reject malformed cache names.
#include "unit_test.h"
#if defined(__APPLE__) || defined(__linux__)
#include "../../src/driver/procedural_store.h"
#include <algorithm>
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
  require(!unlink(project.c_str()) && !rmdir(root.c_str()));
  return 0;
}
#endif
