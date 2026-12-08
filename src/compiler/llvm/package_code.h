#pragma once

#include "gti/llvm_backend.h"
#include "gti/lowered_program.h"
#include <llvm/ADT/StringRef.h>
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
// Marks the function a function value names. Function values have no
// comparable address, so a package object may hold its own copy.
void markPointerAdapter(llvm::Function &);
// Marks one that only code outside GTI calls, at a time of its own: a callback
// given to C, or the cleanup of a thread-local variable.
void markDeferredAdapter(llvm::Function &);
// The name a package object and its consumers give one immutable global, so
// that both read the same object. Empty when the global cannot be shared.
std::string sharedConstantSymbol(const LoweredSymbol &,
                                 const MirProgramInitializationStep &,
                                 const llvm::GlobalVariable &);
// The names of one part of a thread-local variable: its value, state or
// registration. A package object and its consumers share the second one.
std::string threadLocalSymbol(SymbolId, llvm::StringRef part);
std::string sharedThreadLocalSymbol(const std::string &name,
                                    llvm::StringRef part);
// The producer owns the returned module. Consumer calls already target
// checked declarations by the time LLVM emission starts.
std::unique_ptr<llvm::Module>
preparePackageCode(llvm::Module &, const LoweredProgram &,
                   std::span<const std::pair<MirBodyAddress, llvm::Function *>>,
                   LlvmPackageCode &, Abi &,
                   // The application's previous build also supplies entries.
                   bool application = false);
} // namespace lang::native_llvm
