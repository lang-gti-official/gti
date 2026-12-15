#pragma once
#include "session.h"
#include <llvm/IR/IRBuilder.h>

namespace lang::native_llvm {
// Only request accounting and transport. Scalar evaluation, calls and
// checked branches remain in the ordinary body emitter.
class ProceduralFrame final {
public:
  ProceduralFrame(llvm::IRBuilder<> &ir, llvm::Value *request,
                  HirFunctionInstanceId owner)
      : ir(ir), request(request), owner(owner) {}
  llvm::Value *service(MirInstructionId, std::span<llvm::Value *>,
                       llvm::Value *textSize, llvm::Type *textResult);
  void enter(MirBlockId, size_t, size_t);
  void debit(MirBlockId, MirInstructionId, size_t, macro_abi::Limit);
  void charge(MirBlockId, MirInstructionId);
  void push(MirBlockId, MirInstructionId);
  void pop();
  void failure(MirBlockId, const MirInstruction &, DefinedFailureOutcome);

private:
  llvm::IRBuilder<> &ir;
  llvm::Value *request;
  HirFunctionInstanceId owner;
  void stopIf(llvm::Value *, MirBlockId, MirInstructionId, macro_abi::Limit);
  void locate(MirBlockId, MirInstructionId, ConstantEvaluationFailure);
};
} // namespace lang::native_llvm
