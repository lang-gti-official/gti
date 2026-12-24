#pragma once

#include "gti/llvm_backend.h"
#include "gti/semantic_model.h"

#include <map>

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
