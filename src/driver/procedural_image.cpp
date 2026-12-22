#include "procedural_protocol.h"
#include <algorithm>
#include <cstring>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <optional>
#include <vector>

namespace lang::driver::worker {
namespace {
template <class T> T checked(llvm::Expected<T> result) {
  if (!result)
    throw std::runtime_error("invalid procedural library: " +
                             llvm::toString(result.takeError()));
  return std::move(*result);
}
template <class T> T at(std::string_view bytes, std::uint64_t offset) {
  T value;
  require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset);
  std::memcpy(&value, bytes.data() + offset, sizeof(T));
  return value;
}
} // namespace
// What the loader applies: dlopen reads the dynamic table and the
// relocation table through the program headers, never the section headers.
// The only relocation allowed writes an address inside the image to data
// that is writable and never executable; nothing binds a name or runs code.
void verifyElfLoad(std::string_view bytes, std::uint16_t machine) {
  using namespace llvm::ELF;
  const auto header = at<Elf64_Ehdr>(bytes, 0);
  require(std::memcmp(header.e_ident, ElfMagic, 4) == 0 &&
          header.e_ident[EI_CLASS] == ELFCLASS64 &&
          header.e_ident[EI_DATA] == ELFDATA2LSB && header.e_type == ET_DYN &&
          header.e_machine == machine &&
          header.e_phentsize == sizeof(Elf64_Phdr));
  const std::uint32_t relative = machine == EM_X86_64    ? R_X86_64_RELATIVE
                                 : machine == EM_AARCH64 ? R_AARCH64_RELATIVE
                                                         : 0;
  require(relative != 0);
  std::vector<Elf64_Phdr> loads;
  std::optional<Elf64_Phdr> dynamic, relro;
  std::uint64_t low = UINT64_MAX, high = 0;
  bool stack = false;
  for (std::uint64_t i = 0; i < header.e_phnum; ++i) {
    const auto p =
        at<Elf64_Phdr>(bytes, header.e_phoff + i * sizeof(Elf64_Phdr));
    require(p.p_vaddr <= UINT64_MAX - p.p_memsz);
    switch (p.p_type) {
    case PT_LOAD: {
      // The loader maps each segment over whole pages, a later one over an
      // earlier one: ascending and apart by page, every byte has one segment.
      const auto align = p.p_align;
      require(p.p_filesz <= p.p_memsz && p.p_offset <= bytes.size() &&
              p.p_filesz <= bytes.size() - p.p_offset && align >= 4096 &&
              (align & (align - 1)) == 0 &&
              p.p_vaddr % align == p.p_offset % align &&
              !((p.p_flags & PF_W) && (p.p_flags & PF_X)));
      if (!loads.empty()) {
        const auto page = std::max(align, loads.back().p_align);
        const auto end = loads.back().p_vaddr + loads.back().p_memsz;
        require(end <= UINT64_MAX - page &&
                p.p_vaddr / page >= (end + page - 1) / page);
      }
      low = std::min(low, p.p_vaddr);
      high = std::max(high, p.p_vaddr + p.p_memsz);
      loads.push_back(p);
      break;
    }
    case PT_DYNAMIC:
      require(!dynamic);
      dynamic = p;
      break;
    case PT_GNU_STACK:
      require(!stack && !(p.p_flags & PF_X));
      stack = true;
      break;
    case PT_GNU_RELRO:
      require(!relro);
      relro = p;
      break;
    default:
      throw std::runtime_error("unexpected procedural program header");
    }
  }
  require(!loads.empty() && dynamic && stack);
  // Nothing a request can write: every writable segment lies within the part
  // the loader makes read-only once it has applied the relocations.
  for (const auto &p : loads)
    if (p.p_flags & PF_W) {
      require(relro.has_value());
      const auto page = std::max<std::uint64_t>(p.p_align, 4096);
      const auto end = relro->p_vaddr + relro->p_memsz;
      require(end <= UINT64_MAX - page && p.p_vaddr >= relro->p_vaddr &&
              p.p_vaddr + p.p_memsz <= (end + page - 1) / page * page);
    }
  // Whether [address, address + size) lies in one segment nothing can write.
  const auto readOnly = [&](std::uint64_t address, std::uint64_t size) {
    return std::ranges::any_of(loads, [&](const auto &p) {
      return !(p.p_flags & PF_W) && address >= p.p_vaddr && size <= p.p_memsz &&
             address - p.p_vaddr <= p.p_memsz - size;
    });
  };
  // The file offset holding [address, address + size) of one loaded segment.
  const auto mapped = [&](std::uint64_t address, std::uint64_t size) {
    for (const auto &p : loads)
      if (address >= p.p_vaddr && size <= p.p_filesz &&
          address - p.p_vaddr <= p.p_filesz - size)
        return p.p_offset + (address - p.p_vaddr);
    throw std::runtime_error("procedural table outside the image");
  };
  const auto table = mapped(dynamic->p_vaddr, dynamic->p_filesz);
  require(table == dynamic->p_offset);
  std::optional<std::uint64_t> rela, size, entry, count, strings, stringSize;
  const auto once = [](std::optional<std::uint64_t> &slot, std::uint64_t v) {
    require(!slot);
    slot = v;
  };
  for (std::uint64_t i = 0;; ++i) {
    require(i < dynamic->p_filesz / sizeof(Elf64_Dyn));
    const auto d = at<Elf64_Dyn>(bytes, table + i * sizeof(Elf64_Dyn));
    if (d.d_tag == DT_NULL)
      break;
    switch (d.d_tag) {
    case DT_HASH:
    case DT_GNU_HASH:
    case DT_SYMTAB:
      // What dlsym reads cannot be changed by a relocation.
      require(readOnly(d.d_un.d_ptr, 1));
      break;
    case DT_STRTAB:
      once(strings, d.d_un.d_ptr);
      break;
    case DT_STRSZ:
      once(stringSize, d.d_un.d_val);
      break;
    case DT_SYMENT:
      break;
    case DT_RELA:
      once(rela, d.d_un.d_ptr);
      break;
    case DT_RELASZ:
      once(size, d.d_un.d_val);
      break;
    case DT_RELAENT:
      once(entry, d.d_un.d_val);
      break;
    case DT_RELACOUNT:
      once(count, d.d_un.d_val);
      break;
    default:
      throw std::runtime_error("unexpected procedural dynamic tag");
    }
  }
  require(strings && stringSize && readOnly(*strings, *stringSize));
  if (!rela && !size && !entry && !count)
    return;
  require(rela && size && entry && count && *entry == sizeof(Elf64_Rela) &&
          *size != 0 && *size % sizeof(Elf64_Rela) == 0 &&
          *count == *size / sizeof(Elf64_Rela));
  const auto first = mapped(*rela, *size);
  const auto apart = [](std::uint64_t a, std::uint64_t n, std::uint64_t b,
                        std::uint64_t m) { return a + n <= b || b + m <= a; };
  for (std::uint64_t i = 0; i < *count; ++i) {
    const auto r = at<Elf64_Rela>(bytes, first + i * sizeof(Elf64_Rela));
    require(std::uint32_t(r.r_info) == relative && (r.r_info >> 32) == 0);
    const auto target = r.r_offset;
    require(target <= UINT64_MAX - 8 &&
            std::any_of(loads.begin(), loads.end(), [&](const auto &p) {
              return target >= p.p_vaddr && target - p.p_vaddr <= p.p_memsz &&
                     8 <= p.p_memsz - (target - p.p_vaddr) &&
                     (p.p_flags & PF_W) && !(p.p_flags & PF_X);
            }));
    require(apart(target, 8, dynamic->p_vaddr, dynamic->p_memsz) &&
            apart(target, 8, *rela, *size));
    require(r.r_addend >= 0 && std::uint64_t(r.r_addend) >= low &&
            std::uint64_t(r.r_addend) <= high);
  }
}
// The fixups bind no name: dyld's import table is empty.
void verifyChainedFixups(std::string_view blob) {
  const auto header = at<llvm::MachO::dyld_chained_fixups_header>(blob, 0);
  require(header.fixups_version == 0 && header.imports_count == 0);
}
// Validate the actual link product. The serialized digest binds these
// checks to the same file description the worker will load.
void verifyImage(std::string_view bytes, std::string_view symbol) {
  using namespace llvm::object;
  auto file = checked(ObjectFile::createObjectFile(
      llvm::MemoryBufferRef(llvm::StringRef(bytes), "procedural image")));
  require(!file->isRelocatableObject() && file->getBytesInAddress() == 8);
  bool found = false;
  const auto check = [&](const SymbolRef &sym) {
    auto flags = checked(sym.getFlags());
    auto name = checked(sym.getName());
    if (name.empty())
      return;
    require(!(flags & SymbolRef::SF_Undefined));
    if (!(flags & SymbolRef::SF_Global))
      return;
    auto section = checked(sym.getSection());
    require(section != file->section_end() && (*section).isText() &&
            !(flags & SymbolRef::SF_Weak));
    if (file->isMachO())
      require(name.consume_front("_"));
    require(!found && name == llvm::StringRef(symbol));
    found = true;
  };
  for (auto section : file->sections()) {
    auto n = checked(section.getName());
    require(n != "__mod_init_func" && n != "__mod_term_func" &&
            n != "__init_offsets" && n != ".init_array" && n != ".fini_array" &&
            n != ".init" && n != ".fini");
  }
#if defined(__APPLE__)
  require(file->isMachO());
#elif defined(__linux__)
  require(file->isELF());
#else
  throw std::runtime_error("unsupported worker image format");
#endif
  if (file->isMachO()) {
    using namespace llvm::MachO;
    auto *mach = llvm::dyn_cast<MachOObjectFile>(file.get());
    require(mach && mach->getHeader64().filetype == MH_DYLIB);
    bool system = false, identity = false;
    for (auto &cmd : mach->load_commands()) {
      switch (cmd.C.cmd) {
      case LC_ID_DYLIB:
      case LC_LOAD_DYLIB: {
        const auto offset = mach->getDylibIDLoadCommand(cmd).dylib.name;
        require(offset < cmd.C.cmdsize);
        std::string_view name(cmd.Ptr + offset, cmd.C.cmdsize - offset);
        auto end = name.find('\0');
        require(end != name.npos);
        name = name.substr(0, end);
        if (cmd.C.cmd == LC_ID_DYLIB) {
          require(!identity &&
                  name == "@rpath/" + std::string(symbol) + ".dylib");
          identity = true;
        } else {
          require(!system && name == "/usr/lib/libSystem.B.dylib");
          system = true;
        }
        break;
      }
      case LC_DYLD_CHAINED_FIXUPS: {
        const auto data = mach->getLinkeditDataLoadCommand(cmd);
        require(data.dataoff <= bytes.size() &&
                data.datasize <= bytes.size() - data.dataoff);
        verifyChainedFixups(bytes.substr(data.dataoff, data.datasize));
        break;
      }
      case LC_SEGMENT_64: {
        // Nothing a request can write is executable or holds code: a
        // writable segment is one the loader makes read-only after its
        // fixups (SG_READ_ONLY), so a resident image's constants and code
        // are the same for every request.
        const auto segment = mach->getSegment64LoadCommand(cmd);
        const bool writable = segment.initprot & VM_PROT_WRITE;
        require(!(writable && (segment.initprot & VM_PROT_EXECUTE)) &&
                !(writable && !(segment.flags & SG_READ_ONLY)));
        break;
      }
      case LC_DYLD_EXPORTS_TRIE:
      case LC_SYMTAB:
      case LC_DYSYMTAB:
      case LC_UUID:
      case LC_BUILD_VERSION:
      case LC_SOURCE_VERSION:
      case LC_FUNCTION_STARTS:
      case LC_DATA_IN_CODE:
      case LC_CODE_SIGNATURE:
        break;
      default:
        throw std::runtime_error("unexpected procedural load command");
      }
    }
    require(identity && system);
    for (auto s : mach->symbols())
      check(s);
  } else {
    using namespace llvm::ELF;
    auto *elf = llvm::dyn_cast<ELF64LEObjectFile>(file.get());
    require(elf && elf->getELFFile().getHeader().e_type == ET_DYN);
#if defined(__aarch64__)
    verifyElfLoad(bytes, EM_AARCH64);
#else
    verifyElfLoad(bytes, EM_X86_64);
#endif
    for (auto s : elf->getDynamicSymbolIterators())
      check(s);
  }
  require(found);
}
// A loaded image is the verified one by content, never by name: every
// segment the loader maps without write permission must hold exactly the
// verified file's bytes at its place relative to the image's base (the Mach-O
// header, or the ELF object's first mapped page). Writable segments only take
// the fixups verifyImage allowed. `base` is dladdr's dli_fbase for the entry.
void verifyMapped(const void *base, std::string_view bytes) {
  require(base != nullptr);
  const auto *loaded = static_cast<const char *>(base);
  const auto same = [&](std::uint64_t offset, std::uint64_t address,
                        std::uint64_t size) {
    require(offset <= bytes.size() && size <= bytes.size() - offset &&
            std::memcmp(loaded + address, bytes.data() + offset, size) == 0);
  };
  bool compared = false;
#if defined(__APPLE__)
  const auto header = at<llvm::MachO::mach_header_64>(bytes, 0);
  require(header.magic == llvm::MachO::MH_MAGIC_64);
  std::optional<std::uint64_t> text;
  std::vector<llvm::MachO::segment_command_64> segments;
  std::uint64_t at_ = sizeof(header);
  for (std::uint32_t i = 0; i < header.ncmds; ++i) {
    const auto command = at<llvm::MachO::load_command>(bytes, at_);
    require(command.cmdsize >= sizeof(command) &&
            command.cmdsize <= bytes.size() - at_);
    if (command.cmd == llvm::MachO::LC_SEGMENT_64) {
      const auto segment = at<llvm::MachO::segment_command_64>(bytes, at_);
      if (segment.fileoff == 0 && segment.filesize) {
        require(!text);
        text = segment.vmaddr;
      }
      segments.push_back(segment);
    }
    at_ += command.cmdsize;
  }
  require(text.has_value());
  for (const auto &segment : segments) {
    if (!segment.filesize || (segment.initprot & llvm::MachO::VM_PROT_WRITE))
      continue;
    require(segment.vmaddr >= *text);
    same(segment.fileoff, segment.vmaddr - *text, segment.filesize);
    compared = true;
  }
#elif defined(__linux__)
  using namespace llvm::ELF;
  const auto header = at<Elf64_Ehdr>(bytes, 0);
  require(std::memcmp(header.e_ident, ElfMagic, 4) == 0 &&
          header.e_phentsize == sizeof(Elf64_Phdr));
  std::vector<Elf64_Phdr> loads;
  for (std::uint64_t i = 0; i < header.e_phnum; ++i) {
    const auto p =
        at<Elf64_Phdr>(bytes, header.e_phoff + i * sizeof(Elf64_Phdr));
    if (p.p_type == PT_LOAD)
      loads.push_back(p);
  }
  require(!loads.empty());
  // dli_fbase is the first segment's mapping, which starts at its page.
  const auto first = loads.front().p_vaddr & ~(loads.front().p_align - 1);
  for (const auto &p : loads) {
    if (!p.p_filesz || (p.p_flags & PF_W))
      continue;
    require(p.p_vaddr >= first);
    same(p.p_offset, p.p_vaddr - first, p.p_filesz);
    compared = true;
  }
#endif
  require(compared);
}
} // namespace lang::driver::worker
