// Authenticate the exact binary payload and reject malformed cache names.
#include "unit_test.h"
#if defined(__APPLE__) || defined(__linux__)
#include "../../src/driver/procedural_store.h"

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
  require(!unlinkat(dir.fd, "record", 0) && !rmdir(path));
  return 0;
}
#endif
