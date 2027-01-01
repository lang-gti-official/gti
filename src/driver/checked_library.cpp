#include "checked_library.h"

#include "compiled_module_archive.h"
#include "compiled_scalar_support.h"
#include "gti/build_inputs.h"
#include "gti/driver/artifact.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/driver/project_records.h"
#include "gti/region_check.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <iterator>

namespace lang::driver::detail {
namespace {

constexpr std::string_view format = "gti-checked-library-2";

std::string_view takeLine(std::string_view &text) {
  const auto end = std::min(text.find('\n'), text.size());
  const auto line = text.substr(0, end);
  text.remove_prefix(std::min(end + 1, text.size()));
  return line;
}

} // namespace

CheckedLibrary::CheckedLibrary(const ExecutableBuildRequest &request)
    : artifact_(request.output()) {
  const auto &compilation = request.compilation();
  const auto &library = *request.compiledLibrary();
  std::string key;
  const auto add = [&](std::string_view text) {
    compiled_module::field(key, text);
  };
  const auto addAll = [&](const auto &texts) {
    add(std::to_string(texts.size()));
    for (const auto &text : texts)
      add(text);
  };
  const auto addNumber = [&](auto value) {
    add(std::to_string(static_cast<unsigned>(value)));
  };
  add(request.cache()->compilerIdentity);
  add(request.cache()->projectModelIdentity);
  if (compilation.borrowCheck().needsProof()) {
    add("region-check.required");
    add(regionRulesVersion);
  }
  if (compilation.borrowCheck().enforce) {
    add("region-check.native-caller-store");
    add(regionRulesVersion);
  }
  add(compilation.entry().string());
  add(compilation.standardLibrary().root.string());
  add(request.toolchain().runtimeLibrary.string());
  add(library.package);
  add(library.target);
  addAll(library.functions);
  addNumber(library.packageCode);
  addNumber(library.automatic);
  add(compilation.target().build.key());
  addNumber(compilation.optimization());
  addNumber(compilation.debugInfo());
  addNumber(compilation.target().executionProfile);
  addNumber(compilation.llvmInstrumentation());
  addAll(compilation.configurationFlags());
  addAll(compilation.declaredConfigurationFlags());
  for (const auto &import : request.compiledImports()) {
    add(import.package);
    add(import.target);
    add(import.artifact.string());
    add(import.moduleName);
    addNumber(import.automatic);
    addNumber(import.packageCode);
    addNumber(import.interfaceRequired);
    addNumber(import.directDependency);
  }
  key_ = compiled_module::hash(key);
  file_ = request.cache()->root / "checked-v1" /
          compiled_module::hash(artifact_.string());
}

std::optional<ProjectLibrarySnapshot> CheckedLibrary::find() const {
  try {
    std::ifstream file(file_, std::ios::binary);
    if (!file)
      return std::nullopt;
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    if (text.empty())
      return std::nullopt;
    ProjectRecords::read(text);
    std::string_view rest = text;
    if (takeLine(rest) != format || takeLine(rest) != key_)
      return std::nullopt;
    const auto digest = takeLine(rest);
    ProjectLibrarySnapshot result;
    for (;;) {
      const auto line = takeLine(rest);
      if (line.empty())
        break;
      result.sourceFiles.emplace_back(line);
    }
    if (!BuildInputs::unchanged(rest))
      return std::nullopt;
    if (!digest.empty() &&
        !(result.packageProof = findLocalCompiledPackage(digest)))
      return std::nullopt;
    result.bytes =
        std::make_shared<const std::string>(readCompiledLibraryFile(artifact_));
    return result;
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

void CheckedLibrary::save(const ProjectLibrarySnapshot &library) const {
  const auto inputs = BuildInputs::describe();
  if (inputs.empty())
    return;
  std::string text;
  const auto line = [&](std::string_view value) {
    text.append(value).push_back('\n');
  };
  line(format);
  line(key_);
  line(library.packageProof ? compiled_module::hash(*library.bytes) : "");
  for (const auto &file : library.sourceFiles)
    line(file.string());
  line("");
  text += inputs;
  std::error_code error;
  std::filesystem::create_directories(file_.parent_path(), error);
  const auto staged = stagedArtifactPath(file_);
  if (writeArtifact(staged, text) == ArtifactWriteStatus::Success) {
    ProjectRecords::wrote(text);
    static_cast<void>(publishArtifact(staged, file_));
  }
}

} // namespace lang::driver::detail
