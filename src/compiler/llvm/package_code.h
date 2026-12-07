#pragma once

#include "gti/llvm_backend.h"
#include "gti/lowered_program.h"
#include <memory>
#include <span>

namespace llvm {
class CallBase;
class Function;
class GlobalVariable;
class Module;
} // namespace llvm
namespace lang::native_llvm {
class Abi;
// Marks a call through a function value the source spells out. Its callee is
// an ordinary argument of the function, so the call is portable.
void markPointerCall(llvm::CallBase &);
// The name a package object and its consumers give one immutable global, so
// that both read the same object. Empty when the global cannot be shared.
std::string sharedConstantSymbol(const LoweredSymbol &,
                                 const MirProgramInitializationStep &,
                                 const llvm::GlobalVariable &);
// The producer owns the returned module. Consumer calls already target
// checked declarations by the time LLVM emission starts.
std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &, const LoweredProgram &,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>,
    LlvmPackageCode &, Abi &);
} // namespace lang::native_llvm
