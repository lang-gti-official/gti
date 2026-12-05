#pragma once

#include "gti/driver/compilation.h"
#include "gti/driver/compiled_library.h"
#include "gti/driver/library_bundle.h"
#include <map>
#include <set>
#include <span>

namespace lang::driver::compiled_module {
std::string hash(std::string_view bytes);
void field(std::string &out, std::string_view value);
std::string_view takeField(std::string_view &bytes,
                           std::size_t limit = 1024U * 1024U);
void appendEmbeddedInputs(std::string &, std::span<const EmbeddedFile>);
std::string moduleSourceIdentity(std::string_view, const SourceUnit &);

inline constexpr std::string_view packageMagic = "gti.package-code.2\n";
struct PackageArchive {
  std::string module;
  std::string checkedClosure;
  std::map<std::string, std::string> sources;
  std::set<std::string> symbols;
};

std::string encodePackage(const PackageArchive &);
PackageArchive readPackage(const LibraryBundle &);
std::string packageBodyContext(const CompilationRequest &,
                               const CompilationInputs &, SourceUnitId);
PackageArchive snapshotPackage(const CompilationInputs &,
                               const CompiledLibraryTarget &,
                               const std::string &identity, LlvmPackageCode &,
                               std::vector<std::filesystem::path> &files);
} // namespace lang::driver::compiled_module
