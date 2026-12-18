#pragma once

#include "gti/mir.h"

#include <memory>
#include <unordered_map>

namespace lang::macro_native {

// Private process-local ABI. Generated code receives an opaque activation.
// It can call only the operations bound by the verified evaluator. No GTI
// pointer, token, text or value is ever represented by a host address.
using Binary = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t *);
using Operation = std::size_t (*)(void *, const void *, Binary) noexcept;
using Body = void (*)(void *);

struct Services {
  Operation (*instruction)(MirInstructionKind);
  Operation (*terminator)(MirTerminatorKind);
};

struct Image {
  virtual ~Image() = default;
  std::unordered_map<const MirBody *, Body> bodies;
};

using Compiler = std::unique_ptr<Image> (*)(const MirProgram &, Services);
struct Options {
  Compiler compile = nullptr;
  bool required = false;
  bool trace = false;
};
// Installed once by the host at startup, before frontend threads start.
void configure(Options);
std::unique_ptr<Image> compile(const MirProgram &, Services);

} // namespace lang::macro_native
