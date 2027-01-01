#pragma once

#include "gti/llvm_backend.h"
#include "gti/mir.h"

#include <map>
#include <vector>

namespace llvm {
class GlobalVariable;
}

namespace lang::native_llvm {

class Session;

// Describes every datum in `globals` once their initializers are complete.
[[nodiscard]] std::vector<LlvmStorage>
storageFacts(const Session &,
             const std::map<SymbolId, llvm::GlobalVariable *> &globals);

} // namespace lang::native_llvm
