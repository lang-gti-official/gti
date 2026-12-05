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
// The producer owns the returned module. The consumer redirects matching
// direct calls in its existing module and retains distinct function addresses.
std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &, const LoweredProgram &,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>,
    LlvmPackageCode &);
} // namespace lang::native_llvm
