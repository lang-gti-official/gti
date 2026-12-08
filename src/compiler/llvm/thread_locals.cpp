#include "thread_locals.h"
#include "package_code.h"
#include "runtime_abi.h"

namespace lang::native_llvm {

ThreadLocals::ThreadLocals(Session &session, Failures &failures,
                           Lifetimes &lifetimes, FindBody findBody,
                           BodyAbi bodyAbi)
    : session(session), failures(failures), lifetimes(lifetimes),
      findBody(std::move(findBody)), bodyAbi(std::move(bodyAbi)) {
  auto *pointer = session.layouts().pointer();
  registrationType =
      llvm::StructType::create(session.context(),
                               {pointer, pointer, pointer, pointer,
                                llvm::Type::getInt8Ty(session.context())},
                               "gti_thread_local_cleanup_entry_v1");
}

void ThreadLocals::allocate(
    std::map<SymbolId, llvm::GlobalVariable *> &globals) {
  llvm::IRBuilder<> ir(session.context());
  Scalars scalars(
      session, ir,
      [](llvm::Value *, DefinedFailureOutcome) {
        throw std::logic_error(
            "LLVM passive TLS cannot perform runtime checking");
      },
      globals);
  const auto &shared = session.program().compiledModuleStorage();
  for (const auto &storage : session.program().mir().threadLocalStorage()) {
    const auto name = shared.find(storage.symbol);
    const auto datum = [&](llvm::Type *type, llvm::Constant *initial,
                           const char *part) {
      auto *global = new llvm::GlobalVariable(
          session.module(), type, false, llvm::GlobalValue::InternalLinkage,
          initial, threadLocalSymbol(storage.symbol, part), nullptr,
          llvm::GlobalVariable::GeneralDynamicTLSModel);
      // A package object defines the same storage.
      if (name != shared.end()) {
        global->setName(sharedThreadLocalSymbol(name->second, part));
        global->setLinkage(llvm::GlobalValue::WeakODRLinkage);
        global->setVisibility(llvm::GlobalValue::HiddenVisibility);
      }
      return global;
    };
    auto *type = session.layouts().get(storage.type).storage;
    Slot slot;
    llvm::Constant *initial = llvm::Constant::getNullValue(type);
    if (storage.dataInitializer) {
      initial = llvm::cast<llvm::Constant>(
          scalars.literal(*storage.dataInitializer, storage.type));
      if (storage.type == SemanticType::Bool)
        initial = llvm::ConstantInt::get(
            type, llvm::cast<llvm::ConstantInt>(initial)->getZExtValue());
    }
    slot.storage = datum(type, initial, "value");
    if (!storage.dataInitializer) {
      slot.state = datum(ir.getInt8Ty(), ir.getInt8(0), "state");
      slot.registration = datum(registrationType,
                                llvm::Constant::getNullValue(registrationType),
                                "registration");
    }
    globals.emplace(storage.symbol, slot.storage);
    slots.emplace(storage.symbol, slot);
  }
}

llvm::Function *ThreadLocals::cleanup(const MirThreadLocalStorage &storage,
                                      Slot &slot) {
  if (slot.cleanup)
    return slot.cleanup;
  auto *pointer = session.layouts().pointer();
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getInt1Ty(session.context()),
                              {pointer, pointer, pointer, pointer}, false),
      llvm::GlobalValue::InternalLinkage,
      "__gti_native_tls_cleanup_" + std::to_string(storage.symbol),
      session.module());
  function->addRetAttr(llvm::Attribute::ZExt);
  markDeferredAdapter(*function);
  slot.cleanup = function;
  llvm::IRBuilder<> ir(
      llvm::BasicBlock::Create(session.context(), "entry", function));
  // Closing is permanent, even for a passive destructor-free dynamic slot.
  ir.CreateStore(ir.getInt8(3), slot.state);
  if (!storage.requiresActiveCleanup) {
    ir.CreateRet(ir.getTrue());
    return function;
  }
  auto *channel = ir.CreateAlloca(session.abi().failureChannel());
  auto *entry = ir.GetInsertBlock();
  auto *inherit =
      llvm::BasicBlock::Create(session.context(), "primary.enter", function);
  auto *invoke =
      llvm::BasicBlock::Create(session.context(), "cleanup", function);
  auto *hasPrimary = ir.CreateIsNotNull(function->getArg(2));
  ir.CreateCondBr(hasPrimary, inherit, invoke);
  ir.SetInsertPoint(inherit);
  // The registry owns this borrowed record and its possibly distinct artifact.
  // An existing outer cleanup context remains authoritative.
  auto *token =
      failures.enterCleanupRecord(ir, function->getArg(2), function->getArg(3));
  auto *entered = ir.GetInsertBlock();
  ir.CreateBr(invoke);
  ir.SetInsertPoint(invoke);
  auto *cleanupToken = ir.CreatePHI(pointer, 2);
  cleanupToken->addIncoming(llvm::ConstantPointerNull::get(pointer), entry);
  cleanupToken->addIncoming(token, entered);
  auto *status = ir.CreateCall(lifetimes.cleanup(storage.cleanup),
                               {function->getArg(0), channel, hasPrimary});
  if (failures.workerContainment()) {
    // A managed-worker emergency was already published to the worker sink,
    // which now owns the terminal envelope; the drain stops on that state.
    auto *abandon =
        llvm::BasicBlock::Create(session.context(), "worker.abandon", function);
    auto *resume = llvm::BasicBlock::Create(session.context(),
                                            "worker.continue", function);
    ir.CreateCondBr(failures.abandoning(ir), abandon, resume);
    ir.SetInsertPoint(abandon);
    failures.clearAbandoning(ir);
    ir.CreateRet(ir.getTrue());
    ir.SetInsertPoint(resume);
  }
  failures.leaveCleanup(ir, cleanupToken);
  auto *success =
      llvm::BasicBlock::Create(session.context(), "success", function);
  auto *failed =
      llvm::BasicBlock::Create(session.context(), "failed", function);
  ir.CreateCondBr(status, success, failed);
  ir.SetInsertPoint(failed);
  ir.CreateStore(ir.CreateLoad(session.abi().failureRecord(),
                               failures.record(ir, channel)),
                 function->getArg(1));
  // The destructor may be in another object than this registration.
  ir.CreateStore(failures.origin(ir, channel),
                 ir.CreateStructGEP(registrationType, slot.registration, 3));
  ir.CreateRet(ir.getFalse());
  ir.SetInsertPoint(success);
  ir.CreateRet(ir.getTrue());
  return function;
}

void ThreadLocals::ensure(llvm::IRBuilder<> &ir, SymbolId symbol,
                          llvm::Value *failure, Scalars::Guard guard,
                          std::function<void()> propagate) {
  const auto &storage = *session.program().mir().findThreadLocalStorage(symbol);
  if (storage.dataInitializer)
    return;
  auto &slot = slots.at(symbol);
  auto *function = ir.GetInsertBlock()->getParent();
  auto *slow =
      llvm::BasicBlock::Create(session.context(), "tls.cold", function);
  auto *done =
      llvm::BasicBlock::Create(session.context(), "tls.ready", function);
  auto *state = ir.CreateLoad(ir.getInt8Ty(), slot.state);
  ir.CreateCondBr(ir.CreateICmpEQ(state, ir.getInt8(2)), done, slow);
  ir.SetInsertPoint(slow);
  const auto check = [&](llvm::Value *condition, DefinedFailureDetail detail) {
    guard(condition,
          {DefinedFailureCode::HostedRuntimeContractFailure, detail});
  };
  check(ir.CreateICmpEQ(state, ir.getInt8(1)),
        DefinedFailureDetail::RecursiveThreadLocalInitialization);
  check(ir.CreateICmpNE(ir.CreateCall(declareRuntimeService(
                            session, RuntimeService::ThreadLocalsClosing)),
                        ir.getInt32(0)),
        DefinedFailureDetail::ThreadLocalInitializationDuringShutdown);
  check(ir.CreateICmpEQ(ir.CreateCall(declareRuntimeService(
                            session, RuntimeService::ThreadLocalsAttached)),
                        ir.getInt32(0)),
        DefinedFailureDetail::ThreadLocalOutsideAttachedLifetime);
  ir.CreateStore(ir.getInt8(1), slot.state);
  const MirBodyAddress address{MirBodyKind::ThreadLocalInitializer, symbol};
  const auto abi = bodyAbi(address);
  std::vector<llvm::Value *> arguments;
  if (abi.resultDestination)
    arguments.push_back(slot.storage);
  if (abi.failureDestination)
    arguments.push_back(failure);
  auto *result = ir.CreateCall(findBody(address), arguments);
  abi.applyTo(*result);
  if (abi.statusResult) {
    auto *success = llvm::BasicBlock::Create(session.context(),
                                             "tls.initialized", function);
    auto *failed =
        llvm::BasicBlock::Create(session.context(), "tls.failed", function);
    ir.CreateCondBr(result, success, failed);
    ir.SetInsertPoint(failed);
    ir.CreateStore(ir.getInt8(0), slot.state);
    // The owning Body routes failure through its exact MIR Invoke edge.
    propagate();
    ir.SetInsertPoint(success);
  }
  if (!abi.resultDestination && !abi.statusResult)
    ir.CreateStore(result, slot.storage);
  ir.CreateStore(ir.getInt8(2), slot.state);
  ir.CreateStore(slot.storage,
                 ir.CreateStructGEP(registrationType, slot.registration, 1));
  ir.CreateStore(cleanup(storage, slot),
                 ir.CreateStructGEP(registrationType, slot.registration, 2));
  ir.CreateStore(failures.artifact(),
                 ir.CreateStructGEP(registrationType, slot.registration, 3));
  ir.CreateCall(
      declareRuntimeService(session, RuntimeService::RegisterThreadLocal),
      {slot.registration});
  ir.CreateBr(done);
  ir.SetInsertPoint(done);
}

} // namespace lang::native_llvm
