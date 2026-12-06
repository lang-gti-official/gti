#pragma once

#include "gti/driver/compiled_library.h"
#include <filesystem>
#include <optional>
#include <string>

namespace lang::driver {
LocalPackageProof findLocalCompiledPackage(std::string_view digest);
LocalPackageProof recordLocalCompiledPackage(std::string_view digest);
bool compiledPackageMatches(const LocalPackageProof &, std::string_view digest);
struct NativeInputs;
struct CompilationResult;
struct CheckResult;
// Shared by artifact builds and read-only project checking.
std::string readCompiledLibraryFile(const std::filesystem::path &path);
std::optional<std::string>
compiledScalarProducerInputDiagnostic(const NativeInputs &inputs);
CheckResult compiledScalarCheckResult(CompilationResult result);
} // namespace lang::driver
