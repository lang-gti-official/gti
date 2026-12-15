#include "procedural.h"
#include "abi.h"
#include "body.h"
#include "failure.h"

namespace lang::native_llvm {
using namespace macro_abi;
namespace {
struct Request {
  llvm::IRBuilder<> &ir;
  llvm::Value *base;
  llvm::Value *at(unsigned word) {
    return ir.CreateConstGEP1_64(ir.getInt64Ty(), base, word);
  }
  llvm::Value *read(unsigned word) {
    return ir.CreateLoad(ir.getInt64Ty(), at(word));
  }
  void write(unsigned word, llvm::Value *value) {
    ir.CreateStore(value, at(word));
  }
  void set(unsigned word, uint64_t value) { write(word, ir.getInt64(value)); }
};
} // namespace
void ProceduralFrame::locate(MirBlockId block, MirInstructionId op,
                             ConstantEvaluationFailure failure) {
  Request req{ir, request};
  req.set(Owner, owner);
  req.set(Block, block);
  req.set(Instruction, op);
  req.set(Failure, static_cast<unsigned>(failure));
}
void ProceduralFrame::failure(MirBlockId block, const MirInstruction &op,
                              DefinedFailureOutcome outcome) {
  locate(block, op.id, proceduralFailure(outcome.code));
  Request req{ir, request};
  req.set(Site, Failures::originSite(op, outcome));
  req.set(Detail, static_cast<unsigned>(outcome.detail));
}
void ProceduralFrame::stopIf(llvm::Value *condition, MirBlockId block,
                             MirInstructionId op, Limit limit) {
  auto *function = ir.GetInsertBlock()->getParent();
  auto *failed =
      llvm::BasicBlock::Create(ir.getContext(), "budget.exhausted", function);
  auto *next = llvm::BasicBlock::Create(ir.getContext(), "budget.ok", function);
  ir.CreateCondBr(condition, failed, next);
  ir.SetInsertPoint(failed);
  locate(block, op, ConstantEvaluationFailure::ResourceLimit);
  Request{ir, request}.set(Detail, limit);
  ir.CreateRet(ir.getFalse());
  ir.SetInsertPoint(next);
}
void ProceduralFrame::debit(MirBlockId block, MirInstructionId op, size_t work,
                            Limit limit) {
  if (!work)
    return;
  Request req{ir, request};
  auto *steps = req.read(Steps);
  auto *ceiling = req.read(StepLimit);
  auto *insufficient =
      ir.CreateICmpULT(ir.CreateSub(ceiling, steps), ir.getInt64(work));
  // Consecutive exactValue/project checks spend one step at a time. A
  // refused bulk field copy consumes none of its requested work.
  auto *refused = limit == FieldBudget ? steps : ceiling;
  req.write(Steps, ir.CreateSelect(insufficient, refused,
                                   ir.CreateAdd(steps, ir.getInt64(work))));
  stopIf(insufficient, block, op, limit);
}
void ProceduralFrame::enter(MirBlockId entry, size_t parameters,
                            size_t receiver) {
  Request req{ir, request};
  debit(0, 0, receiver, ReceiverBudget);
  stopIf(ir.CreateICmpUGE(req.read(Depth), req.read(DepthLimit)), entry, 0,
         DepthBudget);
  debit(entry, 0, parameters, ArgumentBudget);
}
void ProceduralFrame::charge(MirBlockId block, MirInstructionId op) {
  Request req{ir, request};
  auto *steps = req.read(Steps);
  req.write(Steps, ir.CreateAdd(steps, ir.getInt64(1)));
  stopIf(ir.CreateICmpUGE(steps, req.read(StepLimit)), block, op,
         DispatchBudget);
}
// Admission bounds the longest acyclic path to maxFrames. Successful
// returns pop. On failure the retained path describes only live callers.
void ProceduralFrame::push(MirBlockId block, MirInstructionId op) {
  Request req{ir, request};
  auto *depth = req.read(Depth);
  Request caller{ir, ir.CreateGEP(ir.getInt64Ty(), req.at(Trace),
                                  ir.CreateMul(depth, ir.getInt64(3)))};
  caller.set(0, owner);
  caller.set(1, block);
  caller.set(2, op);
  req.write(Depth, ir.CreateAdd(depth, ir.getInt64(1)));
}
void ProceduralFrame::pop() {
  Request req{ir, request};
  req.write(Depth, ir.CreateSub(req.read(Depth), ir.getInt64(1)));
}

llvm::Value *ProceduralFrame::service(MirInstructionId site,
                                      std::span<llvm::Value *> args,
                                      llvm::Value *textSize,
                                      llvm::Type *textResult) {
  Request req{ir, request};
  req.set(ServiceSite, site);
  req.write(TextSize, textSize ? textSize : ir.getInt64(0));
  for (unsigned i = 0; i < 3; i++)
    req.write(First + i, i < args.size() ? args[i] : ir.getInt64(0));
  auto *type = llvm::FunctionType::get(ir.getInt32Ty(),
                                       {ir.getPtrTy(), ir.getInt64Ty()}, false);
  auto *status =
      ir.CreateCall(type, ir.CreateIntToPtr(req.read(Callback), ir.getPtrTy()),
                    {request, ir.getInt64(SyntaxWords)});
  auto *fn = ir.GetInsertBlock()->getParent();
  auto *ok = llvm::BasicBlock::Create(ir.getContext(), "syntax.ok", fn);
  auto *fail = llvm::BasicBlock::Create(ir.getContext(), "syntax.failed", fn);
  ir.CreateCondBr(ir.CreateICmpEQ(status, ir.getInt32(Success)), ok, fail);
  ir.SetInsertPoint(fail);
  ir.CreateRet(ir.getFalse());
  ir.SetInsertPoint(ok);
  auto *answer = req.read(Answer);
  if (textResult) {
    auto *view =
        ir.CreateInsertValue(llvm::PoisonValue::get(textResult),
                             ir.CreateIntToPtr(answer, ir.getPtrTy()), 0);
    return ir.CreateInsertValue(view, req.read(TextSize), 1);
  }
  return answer;
}

void emitEntry(Session &session) {
  const auto &plan = *session.procedural();
  auto *helper = session.abi().declareFunction(plan.root());
  llvm::IRBuilder<> ir(session.context());
  auto *type = llvm::FunctionType::get(ir.getInt32Ty(),
                                       {ir.getPtrTy(), ir.getInt64Ty()}, false);
  auto *entry = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                                       plan.symbol(), session.module());
  auto block = [&](const char *name) {
    return llvm::BasicBlock::Create(ir.getContext(), name, entry);
  };
  ir.SetInsertPoint(block("entry"));
  auto *header = block("header");
  auto *invalid = block("invalid");
  auto *invoke = block("invoke");
  auto *success = block("success");
  auto *failed = block("failed");
  Request req{ir, entry->getArg(0)};
  ir.CreateCondBr(
      ir.CreateAnd(
          ir.CreateIsNotNull(req.base),
          ir.CreateICmpEQ(entry->getArg(1),
                          ir.getInt64(plan.isMacro() ? unsigned(SyntaxWords)
                                                     : unsigned(Words)))),
      header, invalid);
  ir.SetInsertPoint(header);
  auto *input = req.read(Input);
  auto *arg = ir.CreateTrunc(input, ir.getInt32Ty());
  auto *canonical = ir.CreateICmpEQ(input, ir.CreateSExt(arg, ir.getInt64Ty()));
  if (plan.isMacro()) {
    canonical = ir.CreateAnd(ir.CreateIsNotNull(input),
                             ir.CreateIsNotNull(req.read(Callback)));
    for (auto word : {RequestIdentity, Generation})
      canonical = ir.CreateAnd(canonical, ir.CreateIsNotNull(req.read(word)));
    arg = req.at(Input);
  }
  ir.CreateCondBr(
      ir.CreateAnd(canonical,
                   ir.CreateICmpEQ(
                       req.read(Version),
                       ir.getInt64(plan.isMacro() ? syntaxVersion : version))),
      invoke, invalid);
  ir.SetInsertPoint(invalid);
  ir.CreateRet(ir.getInt32(Invalid));
  ir.SetInsertPoint(invoke);
  for (unsigned word = Steps; word < Trace; ++word)
    req.set(word, 0);
  if (plan.isMacro())
    req.write(Invocations, ir.CreateAdd(req.read(Invocations), ir.getInt64(1)));
  auto *storage = plan.isMacro() ? ir.getInt64Ty() : ir.getInt32Ty();
  auto *result = ir.CreateAlloca(storage);
  auto *call = ir.CreateCall(helper, {result, req.base, arg});
  const auto &fn = *plan.mir().findFunctionInstance(plan.root());
  session.abi().gti(fn.returnType, fn.parameterTypes, true).applyTo(*call);
  ir.CreateCondBr(call, success, failed);
  ir.SetInsertPoint(success);
  req.write(Result,
            ir.CreateSExt(ir.CreateLoad(storage, result), ir.getInt64Ty()));
  ir.CreateRet(ir.getInt32(Success));
  ir.SetInsertPoint(failed);
  ir.CreateRet(ir.getInt32(Failed));
}
} // namespace lang::native_llvm

namespace lang {
ProceduralObject ProceduralObject::emit(const ProceduralLowering &plan,
                                        std::string *ir) {
  native_llvm::Session session(plan);
  native_llvm::lowerProceduralProgram(session);
  native_llvm::emitEntry(session);
  for (const auto &global : session.module().globals())
    if (!plan.isMacro() || !global.isConstant() ||
        !global.hasPrivateLinkage() || !global.hasInitializer() ||
        !global.getName().starts_with("gti.text") ||
        !global.getValueType()->isArrayTy() ||
        !global.getValueType()->getArrayElementType()->isIntegerTy(8))
      throw BackendUnsupportedError("unexpected procedural module data");
  if (!session.module().alias_empty())
    throw BackendUnsupportedError("unexpected procedural module storage");
  auto artifact = session.emitObject(ir);
  if (artifact.objects.size() != 1)
    throw std::logic_error("expected one procedural host object");
  auto &bytes = artifact.objects.front();
  verifyCompiledScalarObject(bytes, plan.host(), {plan.symbol()}, {});
  return ProceduralObject(plan, std::move(bytes));
}
} // namespace lang
