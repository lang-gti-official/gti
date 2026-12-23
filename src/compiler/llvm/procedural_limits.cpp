// The native limits of a procedural macro that are decided before code
// generation: the size of one object, and the bytes its frames use.
#include "../verified_macro_unit.h"
#include "layout.h"
#include "procedural.h"
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>

namespace lang::native_llvm {
using namespace macro_abi;
namespace {
constexpr llvm::StringLiteral reserveName = "gti.frame";
constexpr std::uint64_t gateFrame = std::uint64_t{1} << 20;

std::string bodyName(const ProceduralLowering &plan, MirBodyAddress id) {
  switch (id.kind) {
  case MirBodyKind::Function:
    return "'" + std::string(plan.unit().functionName(id.owner)) + "'";
  case MirBodyKind::Constructor:
    return "a constructor";
  case MirBodyKind::Destructor:
    return "a destructor";
  default:
    return "a function";
  }
}

// Whether code generation may have to keep a value in memory: it is used in
// another block, or after a call in its own. The frames of a macro's bodies
// are emitted without LLVM optimization, where each such value takes a slot
// of its own.
bool maySpill(const llvm::Instruction &value) {
  const llvm::Instruction *last = nullptr;
  for (const auto *user : value.users()) {
    const auto *use = llvm::cast<llvm::Instruction>(user);
    if (use->getParent() != value.getParent() || llvm::isa<llvm::PHINode>(use))
      return true;
    if (!last || last->comesBefore(use))
      last = use;
  }
  if (last)
    for (const auto *op = value.getNextNode(); op != last;
         op = op->getNextNode())
      if (llvm::isa<llvm::CallBase>(op))
        return true;
  return false;
}
// The bytes of a body's frame: its stack slots, twice the values code
// generation may keep in memory, the arguments of its largest call, and a
// constant for saved registers and the values one block has too many
// registers' worth of. Counted from the module before code generation, so
// it is the same on every host; at least the machine frame, which code
// generation checks (boundProceduralFrames).
std::uint64_t frameBytes(const llvm::Function &function,
                         const llvm::DataLayout &layout) {
  std::uint64_t slots = 0, values = 0, arguments = 0;
  const auto rounded = [&](llvm::Type *type) -> std::uint64_t {
    return llvm::alignTo(layout.getTypeAllocSize(type).getFixedValue(), 8);
  };
  for (const auto &op : llvm::instructions(function)) {
    if (const auto *slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) {
      const auto size = slot->getAllocationSize(layout);
      if (!size || !slot->isStaticAlloca())
        throw std::logic_error("procedural frame has no fixed size");
      slots +=
          llvm::alignTo(size->getFixedValue(),
                        std::max<std::uint64_t>(8, slot->getAlign().value()));
      continue;
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&op);
        call && !llvm::isa<llvm::IntrinsicInst>(op)) {
      std::uint64_t passed = 0;
      for (const auto &argument : call->args())
        passed += rounded(argument->getType());
      arguments = std::max(arguments, passed);
    }
    if (op.getType()->isSized() && maySpill(op))
      values += rounded(op.getType());
  }
  for (const auto &argument : function.args())
    values += rounded(argument.getType());
  return 1024 + slots + 2 * values + arguments;
}

// Every function of a macro's module but its entry and the two leaf helpers
// of its accounting, which run on the stack the host adds to the limit.
// Only a gate counts: its own frame, then whatever it reaches before the next
// gate, the body and the generated helpers the body calls (the moves of a
// type's parts, the services, the copies).
class Frames {
  const llvm::DataLayout &layout;
  std::map<const llvm::Function *, std::optional<std::uint64_t>> helpers;

  static const llvm::Function *helper(const llvm::Instruction &op) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&op);
    const auto *callee = call ? call->getCalledFunction() : nullptr;
    return callee && !callee->isDeclaration() && !accounting(*callee) &&
                   !reservation(*callee)
               ? callee
               : nullptr;
  }

public:
  explicit Frames(const llvm::DataLayout &layout) : layout(layout) {}
  static bool accounting(const llvm::Function &function) {
    return function.getName() == reserveName ||
           function.getName() == "gti.budget";
  }
  // The call by which a gate counts, null in any other function.
  static const llvm::CallInst *reservation(const llvm::Function &function) {
    const llvm::CallInst *found = nullptr;
    for (const auto &op : llvm::instructions(function))
      if (const auto *call = llvm::dyn_cast<llvm::CallInst>(&op);
          call && call->getCalledFunction() &&
          call->getCalledFunction()->getName() == reserveName) {
        if (found)
          throw std::logic_error("procedural gate counts twice");
        found = call;
      }
    return found;
  }
  // The function's frame with the deepest helpers below it.
  std::uint64_t bytes(const llvm::Function &function) {
    if (const auto known = helpers.find(&function); known != helpers.end()) {
      if (!known->second)
        throw BackendUnsupportedError("procedural helper is recursive");
      return *known->second;
    }
    helpers.emplace(&function, std::nullopt);
    std::uint64_t below = 0;
    for (const auto &op : llvm::instructions(function))
      if (const auto *callee = helper(op))
        below = std::max(below, bytes(*callee));
    const auto total = frameBytes(function, layout) + below;
    helpers.at(&function) = total;
    return total;
  }
};
} // namespace

void checkProceduralSizes(Session &session) {
  const auto &plan = *session.procedural();
  if (!plan.isMacro())
    return;
  for (const auto id : plan.bodies()) {
    const auto &body = *findMirBody(plan.mir(), id);
    const auto check = [&](const SemanticType &type) {
      switch (type.kind) {
      case SemanticType::Array:
      case SemanticType::Class:
      case SemanticType::Enum:
        break;
      default:
        return;
      }
      std::uint64_t size = 0;
      try {
        size = session.layouts().get(type).size;
      } catch (const std::exception &) {
        // Not a stored type, or one the body's own emission reports.
        return;
      }
      if (size >= objectLimit)
        throw BackendUnsupportedError(
            bodyName(plan, id) + " uses a value of " + std::to_string(size) +
            " bytes; the native engine allows less than " +
            std::to_string(objectLimit));
    };
    // Constants stay in the image and a loan or a receiver names an object
    // held elsewhere: only what this body stores or moves counts.
    for (const auto &place : body.places)
      if (place.projections.empty() &&
          (place.root == MirPlaceRootKind::Binding ||
           place.root == MirPlaceRootKind::Temporary ||
           place.root == MirPlaceRootKind::Value))
        check(place.type);
    for (const auto &value : body.values)
      check(value.info.type);
    // The object an owner allocates, or a constant allocation's element.
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions) {
        if (op.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
            !op.info.type.arguments.empty())
          check(op.info.type.arguments.front());
        if (plan.storageCall(op))
          for (const auto &operand : op.operands)
            if (operand.type.kind == SemanticType::RawPointer &&
                !operand.type.arguments.empty())
              check(operand.type.arguments.front());
      }
  }
}

void ProceduralFrame::reserveFrame() {
  auto *body = ir.GetInsertBlock()->getParent();
  auto *module = body->getParent();
  auto *word = ir.getInt64Ty();
  const auto at = [&](llvm::IRBuilder<> &b, llvm::Value *packet) {
    return b.CreateConstGEP1_64(word, packet, StackBytes);
  };
  auto *fn = module->getFunction(reserveName);
  if (!fn) {
    fn = llvm::Function::Create(
        llvm::FunctionType::get(ir.getInt1Ty(), {ir.getPtrTy(), word}, false),
        llvm::GlobalValue::InternalLinkage, reserveName, module);
    const auto bb = [&](const char *name) {
      return llvm::BasicBlock::Create(ir.getContext(), name, fn);
    };
    llvm::IRBuilder<> b(bb("entry"));
    auto *fits = bb("frame.fits"), *refused = bb("frame.refused");
    // The word never passes stackLimit, and a frame's count is far below
    // 2^62, so the sum does not wrap.
    auto *needed =
        b.CreateAdd(b.CreateLoad(word, at(b, fn->getArg(0))), fn->getArg(1));
    b.CreateCondBr(b.CreateICmpULE(needed, b.getInt64(stackLimit)), fits,
                   refused);
    b.SetInsertPoint(fits);
    b.CreateStore(needed, at(b, fn->getArg(0)));
    b.CreateRet(b.getTrue());
    b.SetInsertPoint(refused);
    b.CreateStore(b.CreateOr(needed, b.getInt64(stackExhausted)),
                  at(b, fn->getArg(0)));
    b.CreateRet(b.getFalse());
  }
  // boundProceduralFrames writes the count once every body is complete.
  auto *reserved = ir.CreateCall(fn, {request, ir.getInt64(0)});
  auto *refused =
      llvm::BasicBlock::Create(ir.getContext(), "frame.refused", body);
  auto *next = llvm::BasicBlock::Create(ir.getContext(), "frame.next", body);
  ir.CreateCondBr(reserved, next, refused);
  ir.SetInsertPoint(refused);
  ir.CreateRet(ir.getFalse());
  ir.SetInsertPoint(next);
}

void boundProceduralFrames(Session &session) {
  const auto &plan = *session.procedural();
  if (!plan.isMacro())
    return;
  for (auto &function : session.module()) {
    if (function.isDeclaration())
      continue;
    // A body inlined into its gate would have its frame before the check.
    function.removeFnAttr(llvm::Attribute::AlwaysInline);
    function.addFnAttr(llvm::Attribute::NoInline);
    // A slot outside the entry block moves the stack pointer each time it is
    // reached. In the entry block it is part of the one frame.
    std::vector<llvm::AllocaInst *> later;
    for (auto &op : llvm::instructions(function))
      if (auto *slot = llvm::dyn_cast<llvm::AllocaInst>(&op);
          slot && slot->getParent() != &function.getEntryBlock() &&
          llvm::isa<llvm::ConstantInt>(slot->getArraySize()))
        later.push_back(slot);
    for (auto *slot : later)
      slot->moveBefore(function.getEntryBlock().getFirstInsertionPt());
  }
  // Every count comes from the module as it was emitted, before any changes.
  struct Counted {
    llvm::CallInst *reserved;
    std::uint64_t bytes;
  };
  std::vector<Counted> bodies;
  Frames frames(session.dataLayout());
  for (auto &function : session.module()) {
    if (function.isDeclaration())
      continue;
    // The count is a bound by construction; code generation still checks it,
    // and a larger machine frame ends the emission (Session's diagnostics).
    const auto own = frameBytes(function, session.dataLayout());
    function.addFnAttr("warn-stack-size", std::to_string(own));
    if (const auto *reserved = Frames::reservation(function)) {
      // A gate runs before its count, on the stack the host adds to the limit.
      if (own > gateFrame)
        throw BackendUnsupportedError("procedural receiver check needs " +
                                      std::to_string(own) + " bytes of stack");
      bodies.push_back(
          {const_cast<llvm::CallInst *>(reserved), frames.bytes(function)});
    }
  }
  if (bodies.size() != plan.bodies().size())
    throw std::logic_error("procedural body has no gate");
  for (const auto &[reserved, bytes] : bodies) {
    auto *packet = reserved->getArgOperand(0);
    reserved->setArgOperand(
        1,
        llvm::ConstantInt::get(reserved->getArgOperand(1)->getType(), bytes));
    // A completed call gives its frame back. A failed one ends the request.
    std::vector<llvm::ReturnInst *> returns;
    for (auto &op : llvm::instructions(*reserved->getFunction()))
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&op))
        returns.push_back(ret);
    for (auto *ret : returns) {
      auto *result = ret->getReturnValue();
      auto *constant = llvm::dyn_cast<llvm::ConstantInt>(result);
      if (constant && constant->isZero())
        continue;
      llvm::IRBuilder<> ir(ret);
      auto *word = ir.CreateConstGEP1_64(ir.getInt64Ty(), packet, StackBytes);
      auto *used = ir.CreateLoad(ir.getInt64Ty(), word);
      llvm::Value *left = ir.CreateSub(used, ir.getInt64(bytes));
      if (!constant)
        left = ir.CreateSelect(result, left, used);
      ir.CreateStore(left, word);
    }
  }
}
} // namespace lang::native_llvm
