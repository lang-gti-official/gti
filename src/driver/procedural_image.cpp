#include "procedural_protocol.h"
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>

namespace lang::driver::worker {
namespace {
template <class T> T checked(llvm::Expected<T> result) {
  if (!result)
    throw std::runtime_error("invalid procedural library: " +
                             llvm::toString(result.takeError()));
  return std::move(*result);
}
} // namespace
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
    case LC_SEGMENT_64:
    case LC_DYLD_CHAINED_FIXUPS:
    case LC_DYLD_EXPORTS_TRIE:
    case LC_SYMTAB:
    case LC_DYSYMTAB:
    case LC_UUID:
    case LC_BUILD_VERSION:
    case LC_SOURCE_VERSION:
    case LC_FUNCTION_STARTS:
    case LC_DATA_IN_CODE:
    case LC_CODE_SIGNATURE:
    case LC_DYLD_INFO_ONLY:
      break;
    default:
      throw std::runtime_error("unexpected procedural load command");
    }
  }
  require(identity && system);
  for (auto s : mach->symbols())
    check(s);
#elif defined(__linux__)
  using namespace llvm::ELF;
  auto *elf = llvm::dyn_cast<ELF64LEObjectFile>(file.get());
  require(elf && elf->getELFFile().getHeader().e_type == ET_DYN);
  for (auto &d : checked(elf->getELFFile().dynamicEntries()))
    switch (d.getTag()) {
    case DT_NEEDED:
    case DT_RPATH:
    case DT_RUNPATH:
    case DT_INIT:
    case DT_FINI:
    case DT_INIT_ARRAY:
    case DT_FINI_ARRAY:
    case DT_PREINIT_ARRAY:
    case DT_AUDIT:
    case DT_DEPAUDIT:
    case DT_FILTER:
    case DT_AUXILIARY:
      require(false);
    }
  for (auto s : elf->getDynamicSymbolIterators())
    check(s);
#else
  (void)check;
#endif
  require(found);
}
} // namespace lang::driver::worker
