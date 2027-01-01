#pragma once
#include "../compiler/procedural_lowering.h"
#include "gti/build_inputs.h"
#include "gti/mir_constant_evaluator.h"
#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace lang::driver {
// A native host could not run a request: a deadline passed, a spawn or link
// failed, or the worker was lost or killed from outside. Not a result of the
// request, and never a fault of the image (a self-raised signal is one).
struct ProceduralHostUnavailable : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// A new private directory for one link or load, named gti-macro-XXXXXX in the
// temporary directory. Throws ProceduralHostUnavailable, naming the directory.
std::string privateMacroDirectory();
// One controlled load, never a path, manifest, or application link request.
class ProceduralLibrary final {
public:
  struct Inspection {
    std::chrono::nanoseconds link{}, load{};
    std::vector<std::string> command;
    std::string library;
  };
  ProceduralLibrary(const ProceduralObject &,
                    const ProceduralLowering &expected, std::uint64_t version,
                    Inspection *inspection = nullptr);
  ~ProceduralLibrary();
  ProceduralLibrary(const ProceduralLibrary &) = delete;
  ProceduralLibrary &operator=(const ProceduralLibrary &) = delete;
  [[nodiscard]] MirConstantEvaluation
  invoke(std::int32_t input, std::size_t steps = CompileLimits{}.constexprSteps,
         std::size_t depth = 64) const;

private:
  ProceduralLowering plan;
  void *handle = nullptr;
  macro_abi::Entry entry = nullptr;
};
// The host linker with every input it reads apart from the object: the whole
// command up to the operands, and the digest of each file in it. It runs with
// an empty environment, so nothing else of the host can change an image.
struct ProceduralLinker {
  std::vector<std::string> command;
  std::vector<std::filesystem::path> files;
  std::vector<InputStamp> stamps;
  std::string identity;
  // Whether the files are still those the identity was taken from.
  [[nodiscard]] bool current() const;
};
// The files a macOS link reads from a developer directory. A full Xcode keeps
// its toolchain and its SDK apart from each other; the Command Line Tools do
// not.
struct MacLinkerPaths {
  std::filesystem::path linker, tapi, codeDirectory, sdk, system;
  static MacLinkerPaths in(const std::filesystem::path &developer);
};
// Found once for the process. Empty when the host has no linker.
const std::optional<ProceduralLinker> &proceduralLinker();
using LinkedConsumer =
    std::function<void(const std::filesystem::path &, std::string_view)>;
void linkProcedural(const ProceduralObject &, ProceduralLibrary::Inspection *,
                    const LinkedConsumer &);
void validateProceduralCallers(const ProceduralLowering &,
                               std::span<const uint64_t>,
                               MirConstantEvaluation &);
MirConstantEvaluation decodeProceduralFailure(const ProceduralLowering &,
                                              std::span<const uint64_t>);
} // namespace lang::driver
