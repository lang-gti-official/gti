#pragma once
#include "session.h"
#include <functional>
#include <llvm/IR/IRBuilder.h>
#include <map>
#include <optional>
#include <set>

namespace lang::native_llvm {
// Only request accounting and transport. Scalar evaluation, calls and
// checked branches remain in the ordinary body emitter.
class ProceduralFrame final {
public:
  ProceduralFrame(llvm::IRBuilder<> &ir, llvm::Value *request,
                  HirFunctionInstanceId owner)
      : ir(ir), request(request), owner(owner) {}
  llvm::Value *service(MirInstructionId, std::span<llvm::Value *>,
                       llvm::Value *textSize, llvm::Type *textResult,
                       MirBlockId block = 0, MirInstructionId op = 0);
  llvm::Value *storage(macro_abi::Storage, MirBlockId, MirInstructionId,
                       llvm::Value *value = nullptr, uint64_t type = 0,
                       llvm::Value *aux = nullptr);
  void enter(MirBlockId);
  // Counts the frame of the body a gate calls next against
  // macro_abi::stackLimit, or ends the request (procedural_limits.cpp).
  void reserveFrame();
  void observeLayout(size_t);
  void refuseCall(
      MirBlockId, MirInstructionId,
      ConstantEvaluationFailure = ConstantEvaluationFailure::RuntimeOnlyCall);
  void debit(MirBlockId, MirInstructionId, llvm::Value *, macro_abi::Limit);
  void debit(MirBlockId, MirInstructionId, size_t, macro_abi::Limit);
  void charge(MirBlockId, MirInstructionId);
  void push(MirBlockId, MirInstructionId, bool macro, uint64_t tag = 0);
  void beginCleanup(MirBlockId, MirInstructionId, bool macro);
  void pushDestructor(MirBlockId, MirInstructionId, size_t, llvm::Value *);
  // aux: for a payload node, the address of two words naming the enum's
  // address and byte size, so the host can check the variant an address
  // formed below it selects (Storage::Project).
  llvm::Value *project(MirBlockId, MirInstructionId, llvm::Value *, size_t,
                       size_t selector = 0, llvm::Value *aux = nullptr);
  llvm::Value *replacementPath();
  // The path of an object replaced through a pointer: its designator's.
  void setReplacementPath(llvm::Value *path);
  void pop();
  void failure(MirBlockId, const MirInstruction &, DefinedFailureOutcome);
  // The size word a service answered (TextSize).
  llvm::Value *textAnswer();
  // Name the registered root of the next storage service (RootToken).
  ProceduralFrame &root(std::pair<llvm::Value *, llvm::Value *> words) {
    rootWords = words;
    return *this;
  }

private:
  std::pair<llvm::Value *, llvm::Value *> rootWords{};
  llvm::IRBuilder<> &ir;
  llvm::Value *request;
  HirFunctionInstanceId owner;
  llvm::BasicBlock *stop = nullptr;
  llvm::BasicBlock *stopped();
  llvm::BasicBlock *dispatchEnd = nullptr;
  llvm::CallInst *dispatchCall = nullptr;
  void account(MirBlockId, MirInstructionId, llvm::Value *, macro_abi::Limit);
  void stopIf(llvm::Value *, MirBlockId, MirInstructionId, macro_abi::Limit);
  void locate(MirBlockId, MirInstructionId, ConstantEvaluationFailure);
};

class Places;
// RootToken and RootBase for a place rooted at a local or static, or
// {nullptr, nullptr}.
std::pair<llvm::Value *, llvm::Value *>
rootWords(Session &, llvm::IRBuilder<> &, Places &, const MirPlace &);
// An address's root words: a reference root binding is marked borrowed.
std::pair<llvm::Value *, llvm::Value *>
addressRootWords(Session &, llvm::IRBuilder<> &, Places &, const MirPlace &);
struct FunctionAbi;
struct ParameterLane;
// Side information only: a path counts selections, never an address or
// an evaluated GTI value. Calls transport counts in entry-local scratch.
class Places;
class ProceduralWork final {
public:
  ProceduralWork(Session &, llvm::IRBuilder<> &, llvm::Value *, MirBodyAddress,
                 const MirBody &, Places &, llvm::Value *,
                 const std::vector<llvm::Value *> &);
  void admit(const SemanticType *receiver);
  void enter(const FunctionAbi &, std::span<const ParameterLane>,
             const SemanticType *);
  void before(MirBlockId, const MirInstruction &);
  // Right before an assignment through a pointer forms its destination's
  // address: the write's own charges, after its operands, the compound
  // read and the operation (writeThrough).
  void beforeDestination();
  // A payload field borrowed from the enum of this byte size at this
  // address: its path node names the variant, which the host checks
  // wherever an address formed below it is used.
  void borrowPayload(llvm::Value *address, uint64_t size);
  void beforeStore();
  void ownerWrite(llvm::Value *, llvm::Value *, const SemanticType &);
  void after(MirBlockId, const MirInstruction &, llvm::Value *, llvm::Value *);
  void chargeFieldStore(MirBlockId, MirInstructionId);
  void finish(const MirBlock &);
  // Whether this instruction's next raw member access was already resolved
  // and charged, in the evaluator's order (read()). Consumes the mark.
  // An index guard reads the element as a value would.
  bool guardRead = false;
  // The native storage of every constant the plan holds (body.cpp).
  const std::map<SymbolId, llvm::GlobalVariable *> *constants = nullptr;
  // While before() reads a compound write's destination through a pointer:
  // the raw access is a read (Storage::Resolve), not the write.
  bool readsDestination = false;
  // Whether a signed index below the pointer of the raw place this row
  // resolves (an operand or its receiver) is negative: the evaluator then
  // fails while locating, before charging the referent's path.
  llvm::Value *negativeRaw(const MirInstruction &);
  bool resolvedPointer() {
    if (!preResolved)
      return false;
    --preResolved;
    return true;
  }

private:
  size_t preResolved = 0;
  // The referent designators read() resolved for members moved out below
  // a pointer, which after() charges the retire against (movedRetire):
  // resolving them again there would check the member the move vacated.
  std::vector<std::pair<MirPlaceId, llvm::Value *>> retiredReferents;
  // A part of a pointer's referent that path() resolved for a borrow or a
  // loan, and whether its resolve deferred the referent's path.
  std::pair<const MirPlace *, bool> borrowedPart{};
  // Borrowed referents read() already marked: designating one of them in
  // the same instruction adds no second mark.
  std::vector<MirPlaceId> markedReferents;
  // The instruction being charged is a borrow, whose designation charges
  // its referent's own path (after()).
  bool designating = false;
  // The instruction forms the address of a part of a pointer's referent:
  // the pointer resolves without a lifetime check (Storage::Derive).
  bool forming = false;
  Session &session;
  llvm::IRBuilder<> &ir;
  const ProceduralLowering &plan;
  MirBodyAddress address;
  const MirBody &body;
  Places &memory;
  const std::vector<llvm::Value *> &operands;
  ProceduralFrame budget;
  llvm::Value *pendingWrite = nullptr;
  // A constructor frame's count of fields its receiver holds so far.
  llvm::Value *storedFields = nullptr;
  llvm::Value *self, *scratch = nullptr, *receiver = nullptr;
  std::map<MirValueId, llvm::Value *> values;
  std::map<MirLoanId, llvm::Value *> loans;
  std::map<HirBindingId, llvm::Value *> bindings;
  // Locals of this body whose generation can change (trackedLocals).
  std::set<HirBindingId> tracked;
  MirBlockId block = 0;
  MirInstructionId op = 0;
  llvm::Value *slot(size_t);
  // Fill in, once per request, the addresses the constants in `holders`
  // hold (ProceduralLowering::addressHolders), before any read of them.
  void fillAddresses(const std::vector<SymbolId> &holders);

  // A holder's read table (macro_abi::holderHeader), made once.
  llvm::GlobalVariable *holderTable(SymbolId holder);
  std::map<SymbolId, llvm::GlobalVariable *> holderTables;

public:
  // Where this request holds a constant: its own copy for a constant whose
  // value holds addresses (until the fill, the read-only image, which holds
  // zero at every address), else the image's read-only storage.
  llvm::Value *constantStorage(SymbolId symbol);
  // A value read from `address`: inside the request's copy of a constant
  // whose value holds addresses, the read charges what the evaluator's
  // import does (Storage::ChargeRead). `place` is what is read.
  void chargeRead(const MirPlace &place, llvm::Value *address,
                  const SemanticType &type);
  // A read at an address that may lie in a constant's copy, whatever the
  // place (a referent, read through a reference).
  void chargeIndirectRead(llvm::Value *address, const SemanticType &type);
  // Whether a read of this type can be inside a constant's copy.
  bool chargesReads(const SemanticType &type) const {
    return plan.isMacro() && !plan.addressHoldingConstants().empty() &&
           plan.costKey(type);
  }
  // Whether chargeRead charges a read of `place`, before its address is
  // formed (forming one again resolves its pointers again).
  bool chargesRead(const MirPlace &place, const SemanticType &type) const;
  // The type of a place's first `length` projections, if the body names it.
  const SemanticType *prefixType(const MirPlace &place, size_t length) const;

private:
  llvm::Value *exact(const SemanticType &, llvm::Value *, bool heap = false);
  // Whether exact counts nodes as the evaluator measures an allocation's
  // contents (mir_constant_evaluator.cpp measureValue, called only from
  // allocate and storeAllocation). measureValue walks every aggregate's
  // elements, so a raw pointer, whose node holds its offset as an element,
  // is two nodes there; every other node charge counts it as one value.
  bool measuring = false;
  // The path of a reference, borrow or address being formed (see the
  // definition). Only it records captures and array shapes.
  llvm::Value *designate(const MirOperand &);
  // `capture`, set only by designate: a local that may change generation is
  // recorded on the path so later uses re-check it.
  llvm::Value *path(const MirOperand &, bool, bool retain = false,
                    llvm::Value **selected = nullptr, bool capture = false);
  llvm::Value *captureLocal(const MirPlace &, llvm::Value *base,
                            bool reference);
  void recordShape(const MirPlace &, size_t prefix, const SemanticType &array,
                   llvm::Value *path, llvm::Value *referent = nullptr);
  llvm::Value *projectionCost(const MirOperand &, llvm::Value *);
  // Whether a place's first projection reads a raw pointer (*p or p[i]).
  static bool rawFront(const MirPlace &);
  // Whether a signed index below a raw place's pointer is negative.
  llvm::Value *negativeBelow(const MirPlace &);
  // The pointer a raw place's first projection reads (Storage::Advance for
  // p[i]). members: the projections below the referent, already charged,
  // which a failing index refunds; with charges, not yet charged, and a
  // dead local's pointer charges them before it fails, after the whole
  // locate.
  llvm::Value *referentPointer(const MirPlace &, uint64_t members = 0,
                               bool charges = false,
                               llvm::Value *located = nullptr);
  // The fixed arrays a place indexes in the local itself (or a reference
  // parameter's referent), each with whether its index is past the end.
  std::vector<std::pair<llvm::Value *, const MirPlace *>>
  pastArrays(const MirPlace &, bool belowPointer = false);
  // Runs `beyond` for the first array whose index is past its end, else
  // `inside`, so a check never forms a missing element's address.
  void
  branchPast(const std::vector<std::pair<llvm::Value *, const MirPlace *>> &,
             const std::function<void(const MirPlace &)> &beyond,
             const std::function<void()> &inside);
  void unpublished(llvm::Value *word);
  void storeFieldPath(MirBlockId, MirInstructionId, SymbolId field,
                      llvm::Value *selected);
  void read(const MirOperand &);
  // The address a reference's designator names, for the variant check of an
  // access through a reference (ProceduralLowering::checksVariants), or
  // null when the unit needs none or the place is not reached through one.
  llvm::Value *variantAddress(const MirPlace *place, bool indexed = false);
  std::optional<llvm::Value *> variantWithin(const MirPlace *place);
  void checkVariant(llvm::Value *selected, const MirPlace *named,
                    llvm::Value *fallback = nullptr);
  // An assignment whose destination is reached through a raw pointer:
  // before() reads a compound destination, beforeDestination() writes.
  const MirInstruction *through = nullptr;
  // A payload borrow's row and enum designator, until borrowPayload.
  const MirInstruction *payloadBorrow = nullptr;
  llvm::Value *payloadHeld = nullptr;
  // The parts a write below a pointer's referent locates (path()).
  llvm::Value *designatorMembers = nullptr;
  // Whether a write's member index below the referent is negative.
  llvm::Value *designatorNegative = nullptr;
  void readThrough(const MirInstruction &);
  void writeThrough(const MirInstruction &);
};
// A macro's body is two functions. The gate has the body's symbol and
// signature: it makes the checks the evaluator makes before it enters the
// body, counts the body's frame and calls `inner`, which holds the body. So
// a frame is counted, or refused, before it exists: a function's own code runs
// only after its prologue has moved the stack pointer over its whole frame.
void emitProceduralGate(Session &, llvm::Function &gate, llvm::Function &inner,
                        MirBodyAddress, const MirBody &, const FunctionAbi &,
                        const SemanticType *receiver);
// The native limits decided before code generation (procedural_limits.cpp).
// Refuses a unit with a value, local or owned object of
// macro_abi::objectLimit bytes or more, before any of it is emitted.
void checkProceduralSizes(Session &);
// Once every body is emitted: gives each gate the byte count of the frames
// below it, and has code generation check that no machine frame is larger.
void boundProceduralFrames(Session &);
} // namespace lang::native_llvm
