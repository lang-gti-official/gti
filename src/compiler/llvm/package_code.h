#pragma once

#include "gti/llvm_backend.h"
#include "gti/lowered_program.h"
#include <memory>
#include <span>

namespace llvm {
class Function;
class Module;
} // namespace llvm
namespace lang::native_llvm {
class Abi;
// The producer owns the returned module. Consumer calls already target
// checked declarations by the time LLVM emission starts.
std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &, const LoweredProgram &,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>,
    LlvmPackageCode &, Abi &);
} // namespace lang::native_llvm
