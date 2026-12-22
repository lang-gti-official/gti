// What a native macro image may ask of the dynamic loader, checked on
// hand-built images so both formats run on every host.
#include "../../src/driver/procedural_protocol.h"
#include "unit_test.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

namespace {
template <class T> void put(std::string &bytes, std::size_t offset, T value) {
  std::memcpy(bytes.data() + offset, &value, sizeof(T));
}
// Header and program headers at 0, the string and symbol tables at 0x100
// and the relocation table at 0x200 (read-only segment), text at 0x1000, and at
// 0x2000 a writable segment holding the dynamic table (nine entries) followed
// by data at 0x20a0.
struct Elf {
  std::string bytes = std::string(0x2100, '\0');
  explicit Elf(std::uint16_t machine, std::uint32_t relative) {
    bytes.replace(0, 4,
                  "\x7f"
                  "ELF");
    bytes[4] = 2; // 64-bit
    bytes[5] = 1; // little-endian
    bytes[6] = 1;
    put<std::uint16_t>(bytes, 16, 3); // ET_DYN
    put<std::uint16_t>(bytes, 18, machine);
    put<std::uint32_t>(bytes, 20, 1);
    put<std::uint64_t>(bytes, 32, 64);        // e_phoff
    put<std::uint16_t>(bytes, 52, 64);        // e_ehsize
    put<std::uint16_t>(bytes, 54, 56);        // e_phentsize
    put<std::uint16_t>(bytes, 56, 6);         // e_phnum
    segment(0, 1, 4, 0, 0x1000);              // R
    segment(1, 1, 5, 0x1000, 0x10);           // R E
    segment(2, 1, 6, 0x2000, 0x100);          // RW
    segment(3, 2, 6, 0x2000, 0x90);           // PT_DYNAMIC
    segment(4, 0x6474e552, 4, 0x2000, 0x100); // PT_GNU_RELRO
    segment(5, 0x6474e551, 6, 0, 0);          // PT_GNU_STACK
    const std::uint64_t tags[][2] = {{5, 0x100}, {6, 0x110},      {10, 1},
                                     {11, 24},   {7, 0x200},      {8, 24},
                                     {9, 24},    {0x6ffffff9, 1}, {0, 0}};
    for (std::size_t i = 0; i < 9; ++i)
      tag(i, tags[i][0], tags[i][1]);
    relocation(0, 0x20a0, relative, 0x1000);
  }
  void segment(int index, std::uint32_t type, std::uint32_t flags,
               std::uint64_t at, std::uint64_t size) {
    const std::size_t p = 64 + index * 56;
    put(bytes, p, type);
    put(bytes, p + 4, flags);
    put(bytes, p + 8, at);  // p_offset
    put(bytes, p + 16, at); // p_vaddr
    put(bytes, p + 24, at); // p_paddr
    put(bytes, p + 32, size);
    put(bytes, p + 40, size);
    put<std::uint64_t>(bytes, p + 48, 0x1000);
  }
  void tag(std::size_t index, std::uint64_t name, std::uint64_t value) {
    put(bytes, 0x2000 + index * 16, name);
    put(bytes, 0x2000 + index * 16 + 8, value);
  }
  void relocation(std::size_t index, std::uint64_t offset, std::uint64_t info,
                  std::int64_t addend) {
    put(bytes, 0x200 + index * 24, offset);
    put(bytes, 0x200 + index * 24 + 8, info);
    put(bytes, 0x200 + index * 24 + 16, addend);
  }
};
bool accepted(const std::string &bytes, std::uint16_t machine) {
  try {
    lang::driver::worker::verifyElfLoad(bytes, machine);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}
bool fixupsAccepted(const std::string &blob) {
  try {
    lang::driver::worker::verifyChainedFixups(blob);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}
} // namespace

GTI_UNIT_TEST(procedural_image_elf) {
  int failures = 0;
  const auto expect = [&](bool ok, const char *what) {
    if (!ok) {
      std::fprintf(stderr, "procedural_image_elf: %s\n", what);
      ++failures;
    }
  };
  struct Host {
    std::uint16_t machine;
    std::uint32_t relative, indirect;
  };
  for (const Host host : {Host{62, 8, 37}, Host{183, 1027, 1032}}) {
    const auto refused = [&](const char *what,
                             const std::function<void(Elf &)> &change) {
      Elf image(host.machine, host.relative);
      change(image);
      expect(!accepted(image.bytes, host.machine), what);
    };
    const Elf good(host.machine, host.relative);
    expect(accepted(good.bytes, host.machine), "relative image refused");
    {
      Elf plain(host.machine, host.relative);
      plain.tag(4, 0, 0); // no relocation tags at all
      expect(accepted(plain.bytes, host.machine), "plain image refused");
    }
    expect(!accepted(good.bytes, host.machine == 62 ? 183 : 62),
           "other machine accepted");
    refused("indirect relocation accepted",
            [&](Elf &e) { e.relocation(0, 0x20a0, host.indirect, 0x1000); });
    refused("relocation with a symbol accepted", [&](Elf &e) {
      e.relocation(0, 0x20a0, (std::uint64_t(1) << 32) | host.relative, 0x1000);
    });
    refused("text relocation accepted",
            [&](Elf &e) { e.relocation(0, 0x1000, host.relative, 0x1000); });
    refused("relocation past the segment end accepted",
            [&](Elf &e) { e.relocation(0, 0x20fc, host.relative, 0x1000); });
    refused("relocation into the dynamic table accepted",
            [&](Elf &e) { e.relocation(0, 0x2008, host.relative, 0x1000); });
    refused("value outside the image accepted",
            [&](Elf &e) { e.relocation(0, 0x20a0, host.relative, 0x2101); });
    refused("negative value accepted",
            [&](Elf &e) { e.relocation(0, 0x20a0, host.relative, -8); });
    refused("wrong relocation count accepted",
            [](Elf &e) { e.tag(7, 0x6ffffff9, 0); });
    refused("wrong entry size accepted", [](Elf &e) { e.tag(6, 9, 16); });
    refused("partial table accepted", [](Elf &e) { e.tag(5, 8, 25); });
    refused("table outside the image accepted",
            [](Elf &e) { e.tag(4, 7, 0x5000); });
    refused("table without a count accepted", [](Elf &e) { e.tag(7, 10, 1); });
    refused("repeated table accepted", [](Elf &e) { e.tag(3, 7, 0x200); });
    refused("writable code accepted",
            [](Elf &e) { e.segment(2, 1, 7, 0x2000, 0x100); });
    // The loader's view of the segments, and what dlsym reads.
    refused("overlapping pages accepted",
            [](Elf &e) { e.segment(1, 1, 5, 0x1000, 0x1100); });
    refused("descending segments accepted", [](Elf &e) {
      e.segment(1, 1, 6, 0x2000, 0x100);
      e.segment(2, 1, 5, 0x1000, 0x10);
    });
    refused("symbol table in writable data accepted",
            [](Elf &e) { e.tag(1, 6, 0x20f0); });
    refused("string table in writable data accepted",
            [](Elf &e) { e.tag(0, 5, 0x20f0); });
    refused("string table past its segment accepted",
            [](Elf &e) { e.tag(2, 10, 0x1000); });
    refused("hash table in writable data accepted",
            [](Elf &e) { e.tag(3, 0x6ffffef5, 0x20f0); });
    refused("missing string table accepted", [](Elf &e) { e.tag(0, 11, 24); });
    {
      Elf hashed(host.machine, host.relative);
      hashed.tag(3, 0x6ffffef5, 0x120);
      expect(accepted(hashed.bytes, host.machine), "read-only hash refused");
    }
    refused("executable stack accepted",
            [](Elf &e) { e.segment(5, 0x6474e551, 7, 0, 0); });
    refused("missing stack header accepted",
            [](Elf &e) { put<std::uint16_t>(e.bytes, 56, 5); });
    refused("second stack header accepted",
            [](Elf &e) { e.segment(4, 0x6474e551, 6, 0, 0); });
    for (const std::uint32_t type : {3u, 4u, 6u, 7u, 0x6474e550u, 0x6474e553u})
      refused("unexpected program header accepted",
              [&](Elf &e) { e.segment(4, type, 4, 0, 0); });
    for (const std::uint64_t name :
         {std::uint64_t(1), std::uint64_t(3), std::uint64_t(12),
          std::uint64_t(15), std::uint64_t(16), std::uint64_t(17),
          std::uint64_t(22), std::uint64_t(23), std::uint64_t(25),
          std::uint64_t(29), std::uint64_t(30), std::uint64_t(35),
          std::uint64_t(36), std::uint64_t(0x6ffffffb)})
      refused("unexpected dynamic tag accepted",
              [&](Elf &e) { e.tag(3, name, 0); });
  }

  std::string fixups(28, '\0');
  fixups[4] = 32; // starts_offset
  expect(fixupsAccepted(fixups), "fixups without imports refused");
  std::string imports = fixups;
  imports[16] = 1; // imports_count
  expect(!fixupsAccepted(imports), "fixups with an import accepted");
  std::string version = fixups;
  version[0] = 1;
  expect(!fixupsAccepted(version), "unknown fixups version accepted");
  expect(!fixupsAccepted(fixups.substr(0, 20)), "short fixups accepted");
  return failures == 0 ? 0 : 1;
}
