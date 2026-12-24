#include "body.h"
#include "../mir_verification_queries.h"
#include "../procedural_mir_queries.h"
#include "atomics.h"
#include "callables.h"
#include "closure_environment.h"
#include "compiled_mir.h"
#include "constructor_field_publication.h"
#include "debug_info.h"
#include "dispatch.h"
#include "embedding.h"
#include "failure.h"
#include "gti/work_census.h"
#include "hosted.h"
#include "lifetimes.h"
#include "memory.h"
#include "mutexes.h"
#include "native_c_abi.h"
#include "native_c_contract.h"
#include "package_code.h"
#include "parameter_packs.h"
#include "payloads.h"
#include "placement.h"
#include "places.h"
#include "polymorphic_storage.h"
#include "procedural.h"
#include "reachability.h"
#include "runtime_abi.h"
#include "scalar.h"
#include "simd.h"
#include "text.h"
#include "thread_lifecycle.h"
#include "thread_locals.h"
#include "threads.h"

#include <algorithm>
#include <array>
#include <llvm/ADT/SCCIterator.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Transforms/Utils/Local.h>
#include <map>
#include <set>
#include <tuple>

namespace lang::native_llvm {
namespace {

struct BodyParameterPlan final {
  ConcreteParameterPlan concrete;
  std::span<const HirBindingId> sourceBindings;
};

// Source-terminal helpers return through the private failure-status ABI: they
// are not LLVM noreturn functions. Keep their diagnostic/cleanup work out of
// hot callers before LLVM's inliner makes a small checked caller too large.
// This is only a cost policy for an acyclic, failure-only native body. An
// ordinary fallible function or a non-returning event loop does not qualify.
bool coldTerminalFailureBody(const MirFunctionInstance &source,
                             const FunctionAbi &abi, llvm::Function &function) {
  if (!source.neverReturns || !source.mayRaiseDefinedFailure ||
      !abi.statusResult || source.returnType != SemanticType::Void ||
      !function.getReturnType()->isIntegerTy(1) ||
      function.hasFnAttribute(llvm::Attribute::InlineHint) ||
      function.hasFnAttribute(llvm::Attribute::AlwaysInline))
    return false;
  bool propagates = false;
  for (auto scc = llvm::scc_begin(&function); !scc.isAtEnd(); ++scc) {
    if (scc.hasCycle())
      return false;
    for (auto *block : *scc) {
      if (auto *returned =
              llvm::dyn_cast<llvm::ReturnInst>(block->getTerminator())) {
        const auto *status = llvm::dyn_cast_or_null<llvm::ConstantInt>(
            returned->getReturnValue());
        if (!status || !status->isZero())
          return false;
        propagates = true;
      }
      for (const auto &instruction : *block)
        if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            call && call->getCalledFunction() == &function)
          return false;
    }
  }
  return propagates;
}

BodyParameterPlan parameterPlan(const MirProgram &program,
                                MirBodyAddress address, const MirBody &body) {
  const std::vector<HirBindingId> *bindings = nullptr;
  const std::vector<SemanticType> *types = nullptr;
  if (address.kind == MirBodyKind::Function) {
    const auto *owner = program.findFunctionInstance(address.owner);
    if (owner && &owner->body == &body) {
      bindings = &owner->parameterBindings;
      types = &owner->parameterTypes;
    }
  } else if (address.kind == MirBodyKind::Constructor) {
    const auto *owner = program.findConstructorInstance(address.owner);
    if (owner && &owner->body == &body) {
      bindings = &owner->parameterBindings;
      types = &owner->parameterTypes;
    }
  } else if (address.kind == MirBodyKind::Lambda) {
    const auto *owner = program.findLambda(address.owner);
    if (owner && &owner->body == &body) {
      bindings = &owner->parameterBindings;
      types = &owner->parameterTypes;
    }
  } else {
    static const std::vector<HirBindingId> emptyBindings;
    static const std::vector<SemanticType> emptyTypes;
    bindings = &emptyBindings;
    types = &emptyTypes;
  }
  if (!bindings || !types)
    throw std::logic_error("LLVM body lost its exact parameter facts");
  auto result = planConcreteParameters(*types, *bindings, body);
  if (!result)
    throw BackendUnsupportedError(
        "LLVM concrete parameters lost their exact verified ABI mapping");
  return {std::move(*result), *bindings};
}

// Draft RFC 0015: what a ramp needs from a lowered resume body.
struct AsyncFrameEmission {
  AsyncFrameLayout layout;
  // The frame offset of each parameter lane's storage, by lane index.
  std::vector<std::uint64_t> parameterOffsets;
  // The frame offset of an async member's receiver address, if any.
  std::optional<std::uint64_t> receiverOffset;
};

// Stands for the program's await descriptions until every body is emitted.
constexpr const char *asyncReportPlaceholder = "__gti_async_report_pending";

// The entry of an async function that builds its frame in storage its
// caller supplies (MIR inline placement): the ramp's ABI with that storage as
// one more, last, argument. Internal, and defined only for a function some
// verified frame places inline.
// An async body's identity: a function or a lambda.
using AsyncBodyKey = std::pair<MirBodyKind, std::size_t>;

[[nodiscard]] std::string asyncSymbolSuffix(MirBodyAddress address) {
  return (address.kind == MirBodyKind::Lambda ? "lambda_" : "") +
         std::to_string(address.owner);
}

[[nodiscard]] llvm::Function *asyncInlineRamp(Session &session,
                                              MirBodyAddress address,
                                              llvm::FunctionType *ramp) {
  const auto name = "__gti_native_v1_inline_" + asyncSymbolSuffix(address);
  std::vector<llvm::Type *> parameters(ramp->param_begin(), ramp->param_end());
  parameters.push_back(session.layouts().pointer());
  auto *type =
      llvm::FunctionType::get(ramp->getReturnType(), parameters, false);
  if (auto *existing = session.module().getFunction(name)) {
    if (existing->getFunctionType() != type)
      throw std::logic_error("LLVM inline async ramp changed its ABI");
    return existing;
  }
  if (session.module().getNamedValue(name))
    throw std::logic_error("LLVM inline async ramp symbol collision");
  return llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, name,
                                session.module());
}

class Bodies final {
public:
  template <class Admission>
  Bodies(Session &session, const Admission &admission)
      : session(session), failures(session), dispatch(session, admission),
        lifetimes(session, failures, dispatch,
                  [&](MirBodyAddress address) { return function(address); }),
        threadLocals(
            session, failures, lifetimes,
            [&](MirBodyAddress address) { return function(address); },
            [&](MirBodyAddress address) { return signature(address); }),
        callables(
            session, [&](MirBodyAddress address) { return function(address); },
            [&](MirBodyAddress address) { return signature(address); }),
        threads(
            session, failures, lifetimes,
            [&](MirBodyAddress address) { return function(address); },
            [&](MirBodyAddress address) { return signature(address); }) {
    dispatch.bindCompleteCleanup([this](HirClassInstanceId activeClass) {
      return lifetimes.completeCleanup(activeClass);
    });
  }
  void lower(const LlvmAdmissionPlan &admission);
  void lowerHelpers(std::span<const MirBodyAddress> bodies) {
    // Only immutable constants reached through the verified unit. No
    // startup path, module initialization or application symbol linkage.
    llvm::IRBuilder<> constants(session.context());
    Scalars scalars(
        session, constants,
        [](llvm::Value *, DefinedFailureOutcome) {
          throw std::logic_error("procedural static datum requires a check");
        },
        globals);
    // A macro's image holds zero where a constant holds an address; the
    // request fills its own copy in (ProceduralWork::fillAddresses). Other
    // procedural units refuse such constants (procedural_lowering.cpp).
    scalars.zeroAddresses = session.procedural()->isMacro();
    const auto &mir = session.mir();
    auto declare = [&](SymbolId symbol) {
      if (globals.contains(symbol))
        return;
      auto *storage = findMirConstantStorage(mir, symbol);
      auto *step = mir.programInitializationPlan().findStepForSymbol(symbol);
      if (!storage || !step || !step->dataConstant)
        throw std::logic_error("missing verified procedural constant");
      auto layout = session.layouts().get(storage->type);
      auto *value = scalars.constant(*step->dataConstant, storage->type);
      if (session.dataLayout().getTypeAllocSize(value->getType()) !=
          layout.size)
        throw std::logic_error("invalid procedural storage extent");
      // A constant whose value holds addresses is copied and filled in by
      // the request that first uses it (ProceduralWork::fillAddresses): the
      // copy's pointer positions hold the request's designators. The image
      // holds zero there (Scalars::zeroAddresses), so no address of any kind
      // is in the image or in a copy before its fill.
      auto *global =
          new llvm::GlobalVariable(session.module(), value->getType(), true,
                                   llvm::GlobalValue::PrivateLinkage, value,
                                   "gti.constant." + std::to_string(symbol));
      global->setAlignment(llvm::Align(layout.alignment));
      globals.emplace(symbol, global);
    };
    if (auto *plan = session.procedural()) {
      // Each constant after the constants its value addresses.
      for (const auto &[symbol, slot] : plan->constantStorage()) {
        for (auto addressed : procedural::addressedConstants(mir, symbol))
          declare(addressed);
        declare(symbol);
      }
    }
    for (auto address : bodies)
      for (auto &place : findMirBody(mir, address)->places)
        if (place.root == MirPlaceRootKind::Symbol)
          declare(place.symbol);
    for (auto address : bodies)
      (void)function(address);
    for (auto address : bodies)
      body(address);
  }
#if defined(GTI_LLVM_C04_MIR_EVALUATION)
  void lowerEvaluation(std::span<const MirBodyAddress> bodies,
                       bool fixedCallBoundaries);
#endif

private:
  Session &session;
  Failures failures;
  Dispatch dispatch;
  Lifetimes lifetimes;
  ThreadLocals threadLocals;
  Callables callables;
  ThreadTasks threads;
  std::map<SymbolId, llvm::GlobalVariable *> globals;
  std::map<std::pair<MirBodyKind, std::size_t>, llvm::Function *> functions;
  [[nodiscard]] llvm::Function *function(MirBodyAddress address);
  void body(MirBodyAddress address);
  void asyncBody(MirBodyAddress address);
  void emitAsyncReport();
  void emitAsyncRamp(llvm::Function &ramp, const FunctionAbi &plan,
                     std::span<const ParameterLane> lanes,
                     const AsyncFrameEmission &frame, llvm::Function &resume,
                     bool inlineStorage);
  // Async frame layouts by function, for callers that place a callee's
  // frame inline; a callee is laid out before any such caller.
  std::map<AsyncBodyKey, AsyncFrameLayout> asyncLayouts;
  std::set<AsyncBodyKey> asyncInProgress;
  // Functions some frame places inline: they also get an inline ramp.
  std::set<AsyncBodyKey> inlineCallees;
  [[nodiscard]] FunctionAbi signature(MirBodyAddress address);
  [[nodiscard]] const MirClassInstance *owner(MirBodyAddress address);
};

class Body final {
public:
  Body(Session &session, Failures &failures, Dispatch &dispatch,
       Lifetimes &lifetimes, ThreadLocals &threadLocals,
       llvm::Function &function, MirBodyAddress address, const MirBody &body,
       FunctionAbi abi, std::span<const ParameterLane> parameters,
       std::span<const ConcretePackParameter> packs,
       std::span<const HirBindingId> sourceBindings,
       const std::map<SymbolId, llvm::GlobalVariable *> &globals,
       Callables &callables, ThreadTasks &threads,
       std::function<llvm::Function *(MirBodyAddress)> findFunction,
       std::function<FunctionAbi(MirBodyAddress)> bodyAbi,
       const MirClassInstance *owner, const MirConstructorInstance *constructor,
       const MirLambdaInstance *lambda,
       std::optional<SemanticType> receiverType,
       const MirAsyncFunction *asyncFrame = nullptr,
       const std::map<AsyncBodyKey, AsyncFrameLayout> *childLayouts = nullptr)
      : session(session), failures(failures), dispatch(dispatch),
        function(function), address(address), input(body), abi(std::move(abi)),
        globals(globals), ir(session.context()), lifetimes(lifetimes),
        threadLocals(threadLocals), bodyAbi(std::move(bodyAbi)), owner(owner),
        constructor(constructor), receiverType(std::move(receiverType)),
        callables(callables), threads(threads),
        scalars(
            session, ir,
            [&](llvm::Value *condition, DefinedFailureOutcome outcome) {
              guard(condition, outcome);
            },
            globals),
        atomics(session, ir), findFunction(std::move(findFunction)),
        values(body.values.size() + 1),
        memory(
            session, ir, body, values,
            [&](llvm::Value *condition, DefinedFailureOutcome outcome) {
              guard(condition, outcome);
            },
            lambda, packs),
        objectMemory(
            session, ir,
            [this](const MirDropType &recipe) {
              return this->lifetimes.cleanup(recipe);
            },
            [this](llvm::Value *destination, llvm::Value *source,
                   const SemanticType &type) {
              ir.CreateCall(this->lifetimes.generatedRelocation(type),
                            {destination, source});
            },
            [&](llvm::Value *condition, DefinedFailureOutcome outcome) {
              guard(condition, outcome);
            }),
        polymorphicStorage(session, lifetimes, dispatch),
        channels(body.failureRecords.size() + 1),
        blocks(body.blocks.size() + 1), live(body.dropObligations.size() + 1),
        placement(session.mir(), body),
        parameterBindings(sourceBindings.begin(), sourceBindings.end()),
        asyncFrame(asyncFrame), childLayouts(childLayouts) {
    if (asyncFrame && (!body.asyncResume ||
                       (address.kind != MirBodyKind::Function &&
                        address.kind != MirBodyKind::Lambda) ||
                       function.arg_size() != 1 || !packs.empty()))
      throw std::logic_error(
          "LLVM async resume body lost its exact frame function");
    if (parameterBindings.contains(0))
      throw std::logic_error("LLVM source parameter has no binding identity");
    std::set<HirBindingId> transportedBindings;
    for (const auto &lane : parameters) {
      if (!lane.binding || !parameterBindings.contains(lane.binding))
        throw std::logic_error("LLVM parameter lane lost its source binding");
      transportedBindings.insert(lane.binding);
    }
    for (const auto &pack : packs) {
      if (!pack.binding || !parameterBindings.contains(pack.binding))
        throw std::logic_error("LLVM parameter pack lost its source binding");
      transportedBindings.insert(pack.binding);
    }
    if (transportedBindings != parameterBindings)
      throw std::logic_error("LLVM parameter plan omitted a source formal");
    emit(parameters);
    if (asyncFrame)
      finishAsyncFrame(parameters);
  }

  [[nodiscard]] const AsyncFrameEmission &asyncEmission() const {
    return asyncResult;
  }

private:
  Session &session;
  Failures &failures;
  Dispatch &dispatch;
  llvm::Function &function;
  MirBodyAddress address;
  const MirBody &input;
  FunctionAbi abi;
  const std::map<SymbolId, llvm::GlobalVariable *> &globals;
  llvm::IRBuilder<> ir;
  Lifetimes &lifetimes;
  ThreadLocals &threadLocals;
  std::function<FunctionAbi(MirBodyAddress)> bodyAbi;
  const MirClassInstance *owner;
  const MirConstructorInstance *constructor;
  std::optional<SemanticType> receiverType;
  Callables &callables;
  ThreadTasks &threads;
  Scalars scalars;
  Atomics atomics;
  std::function<llvm::Function *(MirBodyAddress)> findFunction;
  std::vector<llvm::Value *> values;
  // The procedural work of the instruction being lowered, for an intrinsic
  // that writes a place as an assignment does.
  ProceduralWork *currentWork = nullptr;
  // The body's procedural work, for every operand it reads (chargeRead).
  ProceduralWork *bodyWork = nullptr;
  // Values that designate a place (the evaluator's valueReferences), with
  // the type each use reads there.
  std::map<MirValueId, SemanticType> referenceValues;
  void chargeReferenceValue(const MirOperand &operand) {
    if (!bodyWork || operand.kind != MirOperandKind::Value || !operand.value)
      return;
    if (auto found = referenceValues.find(operand.value);
        found != referenceValues.end())
      if (auto *value = values.at(operand.value))
        bodyWork->chargeIndirectRead(value, found->second);
  }
  Places memory;
  Memory objectMemory;
  PolymorphicStorage polymorphicStorage;
  std::vector<llvm::Value *> channels;
  // One write-only channel per function for failures nothing observes: an
  // unchecked cleanup's channel and a terminal allocation abort's record.
  llvm::Value *scratch = nullptr;
  llvm::Value *scratchChannel() {
    if (scratch == nullptr) {
      llvm::IRBuilder<> entry(&function.getEntryBlock(),
                              function.getEntryBlock().begin());
      scratch = entry.CreateAlloca(session.abi().failureChannel());
      failureChannelStorage.push_back(scratch);
    }
    return scratch;
  }
  // Every failure channel this body allocates: one per channel slot of its
  // failure records, and the write-only scratch channel. A channel holds a
  // failure only along that failure's cleanup chain.
  std::vector<llvm::Value *> failureChannelStorage;
  std::vector<llvm::BasicBlock *> blocks;
  std::vector<llvm::Value *> live;
  llvm::Value *thisAddress = nullptr;
  Placement placement;
  std::set<HirBindingId> parameterBindings;
  std::map<MirValueId, llvm::Value *> temporaries;
  // Draft RFC 0015. When set, this body is an async function's resume body:
  // `function` is `void(ptr frame)`. It is first emitted over the virtual CFG
  // its MIR presents (the dispatch continues to state 0, a suspension to its
  // resume block), then finishAsyncFrame installs the real control flow and
  // moves the storage that must survive a suspension into the frame.
  const MirAsyncFunction *asyncFrame = nullptr;
  // Callee frame layouts, for this frame's child-frame slots.
  const std::map<AsyncBodyKey, AsyncFrameLayout> *childLayouts = nullptr;
  // The storage of each child-frame slot this body's calls have used, by
  // slot index; finishAsyncFrame places it in the frame.
  std::map<std::uint32_t, llvm::AllocaInst *> childFrames;
  llvm::Value *frameAddress = nullptr;
  llvm::BasicBlock *asyncStart = nullptr;
  llvm::Instruction *asyncDispatch = nullptr;
  llvm::Value *asyncState = nullptr;
  std::vector<std::pair<std::uint32_t, llvm::Instruction *>> asyncSuspensions;
  std::vector<llvm::AllocaInst *> asyncParameters;
  // An async member's receiver address: the ramp stores it in the frame and
  // every resumption reloads it in `entry`.
  llvm::AllocaInst *asyncReceiver = nullptr;
  AsyncFrameEmission asyncResult;
  llvm::Value *returnDestination = nullptr, *failureDestination = nullptr;
  llvm::Value *callerSite = nullptr, *callerArtifact = nullptr;
  llvm::Value *nativeArgumentCount = nullptr, *nativeArguments = nullptr;
  std::set<HirBindingId> addressTaken;
  // Each producer of a fresh value that ends up in a tracked local, keyed by
  // instruction: the outermost value placed in the local. An aggregate's
  // elements are built in the local's storage before the aggregate itself,
  // so the local's new lifetime begins at the first of them emitted.
  std::map<MirInstructionId, MirValueId> lifetimeStart;
  std::set<MirValueId> lifetimeBegun;
  // A field moved out of a local stays retired, as in the evaluator, until a
  // write to it or to an enclosing place: cleanup of the local skips it.
  using FieldPath = std::pair<HirBindingId, std::vector<SymbolId>>;
  std::map<FieldPath, llvm::AllocaInst *> movedFields;
  std::optional<FieldPath> fieldPath(MirPlaceId id) const {
    const auto *place = input.findPlace(id);
    if (!place || place->root != MirPlaceRootKind::Binding)
      return std::nullopt;
    FieldPath path{place->binding, {}};
    for (const auto &part : place->projections) {
      if (part.kind != MirProjectionKind::Field)
        return std::nullopt;
      path.second.push_back(part.field);
    }
    return path;
  }
  // The evaluator retires each moved place after the instruction: the whole
  // registered local ends its lifetime, a field is recorded as moved.
  // A drop retires its destination as the evaluator does: a whole
  // registered local ends its lifetime, a field is recorded as moved.
  void retireDestination(const MirInstruction &row) {
    if (!row.destination || addressTaken.empty() || !session.procedural() ||
        !session.procedural()->isMacro())
      return;
    vacatePlace(row, *input.findPlace(*row.destination));
  }
  // Vacate's type word: the place's byte size, marked when the place is a
  // field, which stays a part even where it spans its whole record. The
  // value an assignment replaces is vacated as a part too: the evaluator
  // keeps the object's generation (CleanupBeforeAssign preserves the
  // shell), so addresses formed before the assignment designate the new
  // value, and the assignment restores it (Storage::ResetValue). An
  // address into a payload variant checks the variant it selects
  // (Storage::Project).
  uint64_t vacated(const MirPlace &place, const MirInstruction &row) {
    return session.layouts().get(place.type).size |
           (place.projections.empty() &&
                    row.kind != MirInstructionKind::CleanupBeforeAssign
                ? 0
                : macro_abi::vacatedPart);
  }
  void vacatePlace(const MirInstruction &row, const MirPlace &place) {
    if (place.root != MirPlaceRootKind::Binding ||
        !addressTaken.contains(place.binding) ||
        !std::ranges::all_of(place.projections, [](const auto &part) {
          return part.kind == MirProjectionKind::Field;
        }))
      return;
    ProceduralFrame(ir, failureDestination,
                    session.procedural()->frame(address))
        .root(rootWords(session, ir, memory, place))
        .storage(macro_abi::Storage::Vacate, current->id, row.id,
                 memory.address(place.id), vacated(place, row));
  }
  void vacateMoved(const MirInstruction &row) {
    if (!session.procedural() || !session.procedural()->isMacro())
      return;
    for (const auto &operand : row.operands) {
      if (operand.kind != MirOperandKind::Move)
        continue;
      const auto *place = input.findPlace(operand.place);
      // A member moved out of a unique owner's object: any pointer into the
      // object may reach it, so the host records it in the object's root,
      // which it finds by address (no token).
      if (place && procedural::heapMember(input, *place)) {
        ProceduralFrame(ir, failureDestination,
                        session.procedural()->frame(address))
            .storage(macro_abi::Storage::Vacate, current->id, row.id,
                     memory.address(place->id),
                     session.layouts().get(place->type).size |
                         macro_abi::vacatedPart);
        continue;
      }
      if (addressTaken.empty())
        continue;
      // A field of the local, or a member of one of its fixed arrays'
      // elements (t[i].u): the evaluator retires that part of the local,
      // so a pointer into the element finds it moved.
      if (!place || place->root != MirPlaceRootKind::Binding ||
          !addressTaken.contains(place->binding) ||
          !std::ranges::all_of(place->projections,
                               [](const auto &part) {
                                 return part.kind == MirProjectionKind::Field ||
                                        part.kind == MirProjectionKind::Index;
                               }) ||
          (!place->projections.empty() &&
           place->projections.back().kind != MirProjectionKind::Field))
        continue;
      ProceduralFrame(ir, failureDestination,
                      session.procedural()->frame(address))
          .root(rootWords(session, ir, memory, *place))
          .storage(macro_abi::Storage::Vacate, current->id, row.id,
                   memory.address(place->id), vacated(*place, row));
    }
  }
  void trackMovedFields(const MirInstruction &row) {
    if (movedFields.empty())
      return;
    for (const auto &operand : row.operands)
      if (operand.kind == MirOperandKind::Move)
        if (auto path = fieldPath(operand.place))
          if (auto it = movedFields.find(*path); it != movedFields.end())
            ir.CreateStore(ir.getTrue(), it->second);
    if (row.destination && (row.kind == MirInstructionKind::Initialize ||
                            row.kind == MirInstructionKind::Assign))
      if (auto path = fieldPath(*row.destination))
        for (auto &[moved, flag] : movedFields)
          if (moved.first == path->first &&
              moved.second.size() >= path->second.size() &&
              std::equal(path->second.begin(), path->second.end(),
                         moved.second.begin()))
            ir.CreateStore(ir.getFalse(), flag);
  }
  // A frame that forms any address may register storage cells, which its
  // return must release (Storage::Leave) before a later frame reuses them.
  bool formsAddress = false;
  const MirBlock *current = nullptr;
  const MirInstruction *stage = nullptr;
  // Set while a block's terminator is emitted, when `stage` still names the
  // block's last instruction (or an earlier block's), not the terminator.
  bool terminating = false;
  llvm::Value *cleanupToken = nullptr;
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
  llvm::AllocaInst *unwindState = nullptr;

  llvm::StructType *unwindType() {
    return llvm::StructType::get(
        session.context(), {session.layouts().pointer(), ir.getInt32Ty()});
  }

  llvm::AllocaInst *unwindSlot() {
    if (!unwindState) {
      auto personality = session.module().getOrInsertFunction(
          "__gxx_personality_v0",
          llvm::FunctionType::get(ir.getInt32Ty(), true));
      function.setPersonalityFn(
          llvm::cast<llvm::Constant>(personality.getCallee()));
      llvm::IRBuilder<> entry(&function.getEntryBlock(),
                              function.getEntryBlock().begin());
      unwindState = entry.CreateAlloca(unwindType(), nullptr, "c04.unwind");
      entry.CreateStore(llvm::Constant::getNullValue(unwindType()),
                        unwindState);
    }
    return unwindState;
  }

  llvm::CallBase *evaluationCall(llvm::FunctionType *type, llvm::Value *callee,
                                 llvm::ArrayRef<llvm::Value *> arguments) {
    const auto &term = current->terminator;
    if (term.kind != MirTerminatorKind::Invoke ||
        term.invokeInstruction != stage->id)
      return ir.CreateCall(type, callee, arguments);
    auto *normal =
        llvm::BasicBlock::Create(session.context(), "c04.success", &function);
    auto *failed =
        llvm::BasicBlock::Create(session.context(), "c04.unwind", &function);
    auto *result = ir.CreateInvoke(type, callee, normal, failed, arguments);
    ir.SetInsertPoint(failed);
    auto *landing = ir.CreateLandingPad(unwindType(), 0);
    landing->setCleanup(true);
    ir.CreateStore(landing, unwindSlot());
    auto transfer = session.module().getOrInsertFunction(
        "__gti_c04_evaluate_current",
        llvm::FunctionType::get(
            ir.getVoidTy(),
            {session.layouts().pointer(), session.layouts().pointer()}, false));
    auto *copy = ir.CreateCall(transfer, {channels.at(term.failureRecord),
                                          ir.CreateExtractValue(landing, 0)});
    copy->setDoesNotThrow();
    failedOperation();
    ir.SetInsertPoint(normal);
    return result;
  }
#endif

  [[nodiscard]] StoredFieldPublicationPlan
  fieldPublication(const MirLoan &loan) const {
    if (address.kind != MirBodyKind::Constructor)
      return {};
    auto plan =
        storedFieldPublication(session.mir(), input, address.owner, loan);
    if (plan.matched() && !plan.exact)
      throw BackendUnsupportedError(
          "LLVM stored field publication lost its exact constructor facts");
    return plan;
  }

  void publishStoredField(const MirLoan &loan, llvm::Value *address) {
    const auto plan = fieldPublication(loan);
    if (!plan.matched() ||
        plan.kind == StoredFieldPublicationKind::ProvenanceOnly)
      return;
    if (plan.kind != StoredFieldPublicationKind::ReferenceAddress ||
        !plan.field || !owner || !thisAddress)
      throw std::logic_error(
          "LLVM stored field publication lost its constructor");
    ir.CreateStore(
        address,
        ir.CreateStructGEP(
            session.layouts().get(owner->type).storage, thisAddress,
            session.layouts().fieldIndex(owner->type, plan.field->symbol)));
  }

  [[nodiscard]] llvm::Value *destination(MirValueId value) {
    const auto *selected = input.findValue(value);
    if (!selected || selected->id != value)
      throw std::logic_error("LLVM destination lost its exact verified value");
    const auto &valueType = selected->info.type;
    const bool hierarchy = addressValue(session.mir(), valueType) &&
                           needsHierarchyTransfer(session.mir(), valueType);
    if (stage && stage->result && *stage->result == value)
      if (const auto publication = recordPublication(*stage);
          publication.matched()) {
        if (hierarchy)
          throw BackendUnsupportedError(
              "LLVM constructor field publication requires its nested "
              "hierarchy destination support");
        if (publication.transport ==
            UnstagedConstructorFieldPublicationTransport::ExactValue)
          return publicationAddress(*publication.initializer);
        if (publication.transport ==
            UnstagedConstructorFieldPublicationTransport::NullPointer)
          throw std::logic_error(
              "LLVM null pointer publication requested source placement");
      }
    if (const auto *target = placement.target(value)) {
      if (target->place) {
        if (hierarchy) {
          bool exactProducer =
              stage &&
              (freshConstructionDestination(session.mir(), address, input,
                                            placement,
                                            *stage) == target->place ||
               (stage->result == value &&
                freshObjectStorage(session.mir(), address, input, placement,
                                   *stage) == FreshObjectStorage::Argument));
          if (stage && isFreshHierarchyTransferProducer(*stage)) {
            const auto transfer =
                planFreshHierarchyTransfer(session.mir(), input, *stage);
            exactProducer = transfer.destination == target->place &&
                            transfer.publication &&
                            transfer.publication->destination == target->place;
          }
          if (!stage || !exactProducer || stage->result != value)
            throw BackendUnsupportedError("LLVM hierarchy construction lost "
                                          "its exact fresh publication");
        }
        return memory.address(target->place);
      }
      if (target->returned) {
        if (hierarchy &&
            (!stage || stage->result != value ||
             freshObjectStorage(session.mir(), address, input, placement,
                                *stage) != FreshObjectStorage::Returned))
          throw BackendUnsupportedError(
              "LLVM hierarchy return storage requires its exact fresh "
              "producer");
        if (!returnDestination)
          throw std::logic_error("LLVM object return lost its ABI destination");
        return returnDestination;
      }
      const auto &type = input.findValue(target->aggregate)->info.type;
      if (hierarchy) {
        // A fresh element of a fresh hierarchy aggregate is constructed in
        // its slot of the aggregate's own storage: an array element or one
        // field of a payload alternative.
        if (!stage || stage->result != value ||
            freshObjectStorage(session.mir(), address, input, placement,
                               *stage) != FreshObjectStorage::Element)
          throw BackendUnsupportedError(
              "LLVM nested hierarchy destination is not admitted");
      }
      if (hierarchy || needsHierarchyTransfer(session.mir(), type)) {
        // The aggregate's own storage is its producer's destination.
        const MirInstruction *outer = nullptr;
        for (const auto &block : input.blocks)
          for (const auto &candidate : block.instructions)
            if (!candidate.tombstone && candidate.result == target->aggregate)
              outer = &candidate;
        if (!outer)
          throw std::logic_error("LLVM hierarchy element lost its aggregate");
        const auto *element = stage;
        stage = outer;
        auto *storage = destination(target->aggregate);
        stage = element;
        return aggregateSlot(type, storage, *target);
      }
      return aggregateSlot(type, destination(target->aggregate), *target);
    }
    if (const auto found = temporaries.find(value); found != temporaries.end())
      return found->second;
    if (hierarchy &&
        (!stage || stage->result != value ||
         freshObjectStorage(session.mir(), address, input, placement, *stage) !=
             FreshObjectStorage::Temporary))
      throw BackendUnsupportedError(
          "LLVM hierarchy construction requires its final local destination");
    auto [entry, inserted] = temporaries.try_emplace(value, nullptr);
    if (inserted)
      entry->second = memory.temporary(input.findValue(value)->info.type);
    return entry->second;
  }

  // The hidden temporary a Move or Load of that same temporary materializes,
  // when the moved type lives in memory.
  [[nodiscard]] const MirPlace *
  materializedTemporary(const MirInstruction &instruction) const {
    if (!instruction.result || instruction.operands.size() != 1 ||
        !addressValue(session.mir(), instruction.info.type))
      return nullptr;
    const auto *slot = input.findPlace(instruction.operands.front().place);
    if (!slot || slot->root != MirPlaceRootKind::Temporary ||
        !slot->projections.empty())
      return nullptr;
    const auto materialization =
        findMirTemporaryMaterialization(input, *slot, slot->sourceValue);
    return materialization && materialization.producer == &instruction
               ? slot
               : nullptr;
  }
  // A by-value call input formed from a place observation. The parameter is
  // the callee's own object, which it may move from or mutate, so the input
  // needs its own copy rather than the observed place's address.
  [[nodiscard]] bool
  observedParameter(const MirInstruction &instruction) const {
    if (instruction.kind != MirInstructionKind::CallInput ||
        instruction.destination || instruction.operands.size() != 1 ||
        instruction.info.category != ValueCategory::Value ||
        !addressValue(session.mir(), instruction.info.type))
      return false;
    const auto &source = instruction.operands.front();
    const auto *observed = source.kind == MirOperandKind::Value && source.value
                               ? input.findValue(source.value)
                               : nullptr;
    return observed && observed->info.category == ValueCategory::Place;
  }
  // An array element initialized from a differently typed scalar applies the
  // implicit initialization conversion MIR leaves to element formation, as an
  // Initialize of the element's place would.
  [[nodiscard]] llvm::Value *aggregateElement(const MirOperand &source,
                                              const SemanticType &element) {
    auto *value = operand(source);
    if (source.type != element &&
        isImplicitScalarInitializationConversion(element, source.type))
      value = scalars.convert(value, source.type, element, false);
    return value;
  }
  [[nodiscard]] llvm::Value *load(llvm::Value *address,
                                  const SemanticType &type) {
    return memory.load(address, type);
  }
  // The replacement is already prepared by its own instructions. The old
  // object relocates into the result's storage, then the replacement
  // relocates into the vacated place, so the place stays initialized and the
  // result owns the old value. Both transfers use the one typed relocation
  // rule and no failure point lies between them.
  [[nodiscard]] llvm::Value *
  restoringExchange(const MirInstruction &instruction) {
    if (!instruction.result || instruction.operands.size() != 2)
      throw std::logic_error(
          "LLVM restoring exchange lost its exact place and replacement");
    const auto &type = instruction.info.type;
    auto *place = operand(instruction.operands[0]);
    auto *replacement = operand(instruction.operands[1]);
    if (addressValue(session.mir(), type)) {
      auto *result = destination(*instruction.result);
      objectMemory.transfer(result, place, type);
      objectMemory.transfer(place, replacement, type);
      return result;
    }
    auto *old = objectMemory.held(type);
    objectMemory.transfer(old, place, type);
    store(replacement, place, type);
    return load(old, type);
  }
  // A counted text view is a body value, not an object with identity. A place
  // or loan receiver names storage holding one, so its view is loaded from
  // that address; an already evaluated receiver is the view itself and has no
  // address to load from. The MIR operand decides which, never the emitted
  // representation.
  [[nodiscard]] llvm::Value *countedTextValue(const MirOperand &receiver) {
    if (!receiver.place && !receiver.loan && receiver.value) {
      auto *evaluated = values.at(receiver.value);
      if (!evaluated)
        throw std::logic_error(
            "LLVM counted text receiver lost its dominating value");
      return evaluated;
    }
    return load(memory.selected(receiver), SemanticType::StringView);
  }
  void store(llvm::Value *value, llvm::Value *address,
             const SemanticType &type) {
    if (!lifetimes.transferMutexes(ir, address, value, type))
      memory.store(value, address, type);
  }
  // Whether any place, operand or receiver of this body reads the runtime
  // address published for a loan. Ending or retiring a loan reads nothing.
  [[nodiscard]] bool loanAddressRead(MirLoanId id) const {
    if (std::any_of(input.places.begin(), input.places.end(),
                    [&](const MirPlace &place) {
                      return place.root == MirPlaceRootKind::Loan &&
                             place.loan == id;
                    }))
      return true;
    const auto reads = [&](const MirOperand &operand) {
      return operand.loan == id;
    };
    const auto anyReads = [&](const std::vector<MirOperand> &operands) {
      return std::any_of(operands.begin(), operands.end(), reads);
    };
    for (const auto &block : input.blocks) {
      for (const auto &stage : block.instructions)
        if (!stage.tombstone && (anyReads(stage.operands) ||
                                 (stage.receiver && reads(*stage.receiver))))
          return true;
      const auto &term = block.terminator;
      // A reference return reads its loan through the returned operand; the
      // terminator's return loan itself records provenance only.
      if ((term.value && reads(*term.value)) ||
          anyReads(term.targetArguments) || anyReads(term.elseArguments))
        return true;
      for (const auto &target : term.switchTargets)
        if (anyReads(target.arguments))
          return true;
    }
    return false;
  }
  [[nodiscard]] UnstagedConstructorFieldPublicationPlan
  recordPublication(const MirInstruction &instruction) const {
    if (address.kind != MirBodyKind::Constructor || !owner)
      return {};
    const auto &program = session.mir();
    const auto plan = unstagedConstructorFieldPublication(
        program, input, address.owner, instruction);
    if (!plan.matched())
      return {};
    if (!plan.exact)
      throw BackendUnsupportedError(
          "LLVM constructor record publication has inconsistent sealed "
          "field facts");
    return plan;
  }
  [[nodiscard]] llvm::Value *
  publicationAddress(const MirConstructorInitializer &initializer) {
    if (!thisAddress || !owner)
      throw std::logic_error(
          "LLVM constructor field publication lost its receiver");
    return ir.CreateStructGEP(
        session.layouts().get(owner->type).storage, thisAddress,
        session.layouts().fieldIndex(owner->type, initializer.field));
  }
  // The address of one element slot of a fresh aggregate's storage: an array
  // element, one field of a payload alternative or one closure capture.
  [[nodiscard]] llvm::Value *aggregateSlot(const SemanticType &type,
                                           llvm::Value *storage,
                                           const Placement::Target &target) {
    if (target.variant)
      return payloadFieldAddress(ir, session.layouts().payload(type), storage,
                                 *target.variant, target.element);
    if (type.kind == SemanticType::Lambda)
      return ir.CreateStructGEP(session.layouts().get(type).storage, storage,
                                static_cast<unsigned>(target.element));
    return ir.CreateGEP(session.layouts().get(type).storage, storage,
                        {ir.getInt64(0), ir.getInt64(target.element)});
  }
  [[nodiscard]] llvm::Value *freshTransfer(const MirInstruction &instruction) {
    const auto transfer = Lifetimes::preflightFreshTransfer(session, dispatch,
                                                            input, instruction);
    const auto *target = placement.target(*instruction.result);
    if (transfer.publishes == FreshHierarchyPublication::Slot) {
      // The slot construction relocates the inert payload from the moved
      // binding into its own storage; this value names that binding only.
      if (target || transfer.source != instruction.operands.front())
        throw BackendUnsupportedError("LLVM slot transfer lost its exact "
                                      "source/publication placement");
      return memory.selected(transfer.source);
    }
    if (transfer.publishes == FreshHierarchyPublication::Receiver ||
        transfer.publishes == FreshHierarchyPublication::Replacement ||
        transfer.publishes == FreshHierarchyPublication::Task ||
        transfer.publishes == FreshHierarchyPublication::ObjectConstruction ||
        transfer.publishes == FreshHierarchyPublication::Exchange) {
      // The moved object lives in this value's own storage, which the
      // consuming call receives, the replacing assignment relocates, the
      // spawn relocates into its task box, object construction relocates
      // into its designated address, or the restoring exchange
      // relocates into the place it vacates, and the value obligation
      // otherwise drops.
      if (target || transfer.source != instruction.operands.front())
        throw BackendUnsupportedError("LLVM consumed receiver lost its exact "
                                      "source/publication placement");
      auto *address = instruction.destination
                          ? memory.address(*instruction.destination)
                          : memory.temporary(instruction.info.type);
      lifetimes.freshTransfer(ir, address, memory.selected(transfer.source),
                              input, instruction);
      return address;
    }
    if (transfer.publishes == FreshHierarchyPublication::Element) {
      // The moved object is relocated into its slot of the fresh aggregate's
      // own storage, which that aggregate's planned publication selects.
      if (!target || !target->aggregate ||
          target->aggregate != *transfer.publication->result ||
          target->element != transfer.element ||
          transfer.source != instruction.operands.front())
        throw BackendUnsupportedError("LLVM element transfer lost its exact "
                                      "source/publication placement");
      const auto &type = input.findValue(target->aggregate)->info.type;
      const auto *element = stage;
      stage = transfer.publication;
      auto *storage = destination(target->aggregate);
      stage = element;
      auto *address = aggregateSlot(type, storage, *target);
      lifetimes.freshTransfer(ir, address, memory.selected(transfer.source),
                              input, instruction);
      return address;
    }
    const bool returned =
        transfer.publishes == FreshHierarchyPublication::Returned;
    if (!target || target->aggregate || target->returned != returned ||
        (!returned && target->place != transfer.destination) ||
        transfer.source != instruction.operands.front())
      throw BackendUnsupportedError("LLVM hierarchy transfer lost its exact "
                                    "source/publication placement");
    auto *address =
        returned ? returnDestination : destination(*instruction.result);
    if (!address)
      throw std::logic_error("LLVM returned transfer lost its ABI destination");
    // Selecting the sealed source view does not materialize an object snapshot
    // or suppress its cleanup. The typed transfer commits source state last.
    // A field moved out of a payload alternative starts at that field.
    auto *source = transfer.sourceVariant
                       ? payloadFieldAddress(
                             ir,
                             session.layouts().payload(
                                 input.findPlace(transfer.source.place)->type),
                             memory.address(transfer.source.place),
                             *transfer.sourceVariant, transfer.sourceField)
                       : memory.selected(transfer.source);
    lifetimes.freshTransfer(ir, address, source, input, instruction);
    return address;
  }
  [[nodiscard]] llvm::Value *operand(const MirOperand &operand,
                                     llvm::Value *target = nullptr) {

    if ((operand.kind == MirOperandKind::Copy ||
         operand.kind == MirOperandKind::Move) &&
        addressValue(session.mir(), operand.type) &&
        needsHierarchyTransfer(session.mir(), operand.type))
      throw BackendUnsupportedError(
          "LLVM hierarchy object copy/move transport is not admitted");
    if (operand.literal)
      return scalars.literal(*operand.literal, operand.type);
    if (operand.kind == MirOperandKind::Address ||
        operand.kind == MirOperandKind::BorrowRead ||
        operand.kind == MirOperandKind::BorrowWrite ||
        operand.kind == MirOperandKind::Loan) {
      auto *selected = memory.selected(operand);
      // The evaluator reads a borrowed or loaned place whole (operand()).
      if (bodyWork && operand.place && operand.kind != MirOperandKind::Address)
        bodyWork->chargeRead(*input.findPlace(operand.place), selected,
                             input.findPlace(operand.place)->type);
      else if (bodyWork && operand.kind == MirOperandKind::Loan)
        bodyWork->chargeIndirectRead(
            selected, operand.type.kind == SemanticType::Reference &&
                              operand.type.arguments.size() == 1
                          ? operand.type.arguments.front()
                          : operand.type);
      if (auto *plan = session.procedural();
          plan && plan->isMacro() && stage && operand.place &&
          (operand.kind == MirOperandKind::BorrowRead ||
           operand.kind == MirOperandKind::BorrowWrite)) {
        const auto &actual = operand.type.kind == SemanticType::Reference &&
                                     operand.type.arguments.size() == 1
                                 ? operand.type.arguments.front()
                                 : operand.type;
        const auto *place = input.findPlace(operand.place);
        if (actual.kind == SemanticType::Array &&
            actual.arguments.size() == 1 &&
            plan->elementKey(actual.arguments.front()) && place &&
            place->root == MirPlaceRootKind::Binding &&
            addressTaken.contains(place->binding))
          ProceduralFrame(ir, failureDestination, plan->frame(address))
              .root(rootWords(session, ir, memory, *place))
              .storage(macro_abi::Storage::CheckValue, current->id, stage->id,
                       selected, plan->elementKey(actual.arguments.front()));
      }
      return selected;
    }
    if (operand.value) {
      auto *value = values.at(operand.value);
      if (!value)
        throw std::logic_error("LLVM operand has no dominating value " +
                               std::to_string(operand.value));
      // A value that designates a place is read there at each use.
      chargeReferenceValue(operand);
      return value;
    }
    if (operand.place && (operand.kind == MirOperandKind::Copy ||
                          operand.kind == MirOperandKind::Move)) {
      auto *source = memory.address(operand.place);
      if (auto *plan = session.procedural();
          plan && plan->isMacro() && stage && plan->elementKey(operand.type) &&
          (addressTaken.contains(input.findPlace(operand.place)->binding) ||
           input.findPlace(operand.place)->root == MirPlaceRootKind::Loan ||
           input.findPlace(operand.place)->root == MirPlaceRootKind::Value ||
           !input.findPlace(operand.place)->projections.empty()))
        ProceduralFrame(ir, failureDestination, plan->frame(address))
            .root(
                rootWords(session, ir, memory, *input.findPlace(operand.place)))
            .storage(macro_abi::Storage::CheckValue, current->id, stage->id,
                     source, plan->elementKey(operand.type));
      if (bodyWork)
        bodyWork->chargeRead(*input.findPlace(operand.place), source,
                             operand.type);
      auto *value = load(source, operand.type);
      if (operand.kind == MirOperandKind::Move)
        if (auto *debug = session.debugInfo())
          debug->endLocal(ir, *input.findPlace(operand.place));
      if (addressValue(session.mir(), operand.type)) {
        if (!target)
          target = memory.temporary(operand.type);
        store(value, target, operand.type);
        if (operand.kind == MirOperandKind::Move) {
          lifetimes.moved(ir, source, operand.type);
          retireWhole(operand, source);
        }
        return target;
      }
      if (operand.kind == MirOperandKind::Move &&
          (operand.type.kind == SemanticType::Array ||
           operand.type.kind == SemanticType::UniqueOwner)) {
        lifetimes.moved(ir, source, operand.type);
        retireWhole(operand, source);
      }
      return value;
    }
    throw BackendUnsupportedError(
        "LLVM scalar operand requires a value or a local copy");
  }
  llvm::BasicBlock *edge(MirBlockId target,
                         std::span<const MirOperand> arguments) {
    const auto *destination = input.findBlock(target);
    if (!destination || destination->parameters.size() != arguments.size())
      throw std::logic_error("LLVM edge lost verified MIR parameters");
    if (arguments.empty())
      return blocks.at(target);
    // MIR arguments belong to edges, not predecessors. Distinct branch/switch
    // edges may share both endpoints but pass different values; LLVM PHIs need
    // distinct predecessor blocks in that case. Copy operands execute only on
    // the selected edge, preserving the MIR schedule as well.
    const auto insertion = ir.saveIP();
    auto *transfer =
        llvm::BasicBlock::Create(session.context(), "edge", &function);
    ir.SetInsertPoint(transfer);
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      auto *value = operand(arguments[index]);
      llvm::cast<llvm::PHINode>(values.at(destination->parameters[index].value))
          ->addIncoming(value, ir.GetInsertBlock());
    }
    ir.CreateBr(blocks.at(target));
    ir.restoreIP(insertion);
    return transfer;
  }
  void jump(MirBlockId target, std::span<const MirOperand> arguments) {
    ir.CreateBr(edge(target, arguments));
  }
  // A published managed-worker emergency abandons every generated frame up
  // to the task boundary: no further cleanup runs and the frame reports
  // failure status. Only native managed workers can request this.
  void abandonFrame() {
    if (abi.statusResult) {
      ir.CreateRet(ir.getFalse());
      return;
    }
    ir.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type *>{},
                       {});
    ir.CreateUnreachable();
  }
  void abandonIfRequested() {
    if (!failures.workerContainment())
      return;
    auto *abandon = llvm::BasicBlock::Create(session.context(),
                                             "worker.abandon", &function);
    auto *resume = llvm::BasicBlock::Create(session.context(),
                                            "worker.continue", &function);
    ir.CreateCondBr(failures.abandoning(ir), abandon, resume);
    ir.SetInsertPoint(abandon);
    abandonFrame();
    ir.SetInsertPoint(resume);
  }
  void failedOperation() {
    const auto &term = current->terminator;
    if (term.kind != MirTerminatorKind::Invoke || !term.failureRecord ||
        stage == nullptr || term.invokeInstruction != stage->id)
      throw std::logic_error(
          "LLVM failed operation lost its Invoke record in '" +
          function.getName().str() + "', block " + std::to_string(current->id) +
          ", instruction " + std::to_string(stage ? stage->id : 0));
    // An abandoned callee wrote no record; never read its channel.
    abandonIfRequested();
    // A compiled-library propagation-only body has no observable failure
    // cleanup and writes directly into its caller's channel. Its GTI importer
    // checks inherited cleanup before taking any cleanup action; intermediate
    // propagation must not require the library to own that runtime context.
    // Retain the check whenever this frame can observe cleanup or contain a
    // worker emergency. The strict object gate still rejects such runtime
    // dependencies in the self-contained compiled-library profile.
    if (!session.procedural() &&
        !(session.program().compiledNativeProducer() && failureDestination &&
          !cleanupToken && !failures.workerContainment()))
      failures.checkIncomingCleanup(ir, channels.at(term.failureRecord));
    abandonIfRequested();
    if (cleanupToken)
      ir.CreateStore(failures.enterCleanup(ir, channels.at(term.failureRecord)),
                     cleanupToken);
    jump(term.elseTarget, term.elseArguments);
  }
  void leaveFailureCleanup() {
    if (cleanupToken)
      failures.leaveCleanup(
          ir, ir.CreateLoad(session.layouts().pointer(), cleanupToken));
  }
  // Whether the current instruction's verified MIR records `outcome` live
  // (authorized) or proves it false (discharged).
  [[nodiscard]] std::pair<bool, bool>
  recordedOutcome(DefinedFailureOutcome outcome) const {
    bool authorized = false;
    bool discharged = false;
    for (std::size_t index = 0;
         index < stage->definedFailure.localOrigins.size(); ++index) {
      const auto &origin = stage->definedFailure.localOrigins[index];
      if (std::find(origin.outcomes.begin(), origin.outcomes.end(), outcome) !=
          origin.outcomes.end()) {
        const bool proved =
            isMirFailureOutcomeDischarged(*stage, index, outcome);
        discharged |= proved;
        authorized |= !proved;
      }
    }
    return {authorized, discharged};
  }
  // The procedural index invariant (Places::proceduralIndex, places.h).
  // A borrow forming a loan collects the out-of-range paths here; each
  // stores the loan's null marker instead of an address.
  struct FormingLoan {
    std::vector<llvm::BasicBlock *> outside;
    // Formed from its provenance alone (carrierBorrowSource): the evaluator
    // takes the provenance's location without locating the source, so even
    // an index MIR records at the borrow fails only where the loan is used.
    bool carrier = false;
  };
  FormingLoan *formingLoan = nullptr;
  void divertOutside(llvm::Value *condition) {
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition);
        constant && constant->isZero())
      return;
    auto *outside =
        llvm::BasicBlock::Create(session.context(), "loan.outside", &function);
    auto *inside =
        llvm::BasicBlock::Create(session.context(), "loan.inside", &function);
    ir.CreateCondBr(condition, outside, inside);
    formingLoan->outside.push_back(outside);
    ir.SetInsertPoint(inside);
  }
  // Fail InvalidOperands where the code stands: the current row, or a
  // terminator's own position (row 0).
  void failOutside(llvm::Value *condition) {
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition);
        constant && constant->isZero())
      return;
    auto *outside =
        llvm::BasicBlock::Create(session.context(), "index.outside", &function);
    auto *inside =
        llvm::BasicBlock::Create(session.context(), "index.inside", &function);
    ir.CreateCondBr(condition, outside, inside);
    ir.SetInsertPoint(outside);
    ProceduralFrame(ir, failureDestination,
                    session.procedural()->frame(address))
        .refuseCall(current->id, stage && !terminating ? stage->id : 0,
                    ConstantEvaluationFailure::InvalidOperands);
    ir.SetInsertPoint(inside);
  }
  void proceduralIndex(llvm::Value *outside, DefinedFailureOutcome outcome) {
    if (formingLoan && formingLoan->carrier) {
      divertOutside(outside);
      return;
    }
    // MIR records the failure at this instruction (a direct root's borrow
    // or read locates the element): the checked operation fails there, or
    // a verified proof discharges it.
    if (stage && !terminating) {
      const auto [authorized, discharged] = recordedOutcome(outcome);
      if (authorized || discharged) {
        guard(outside, outcome);
        return;
      }
    }
    // A loan formed from provenance whose source the evaluator does not
    // locate: the address is not formed, and the first use fails.
    if (formingLoan) {
      divertOutside(outside);
      return;
    }
    failOutside(outside);
  }
  void markedLoan(llvm::Value *marked) {
    if (formingLoan)
      divertOutside(marked);
    else
      failOutside(marked);
  }
  void guard(llvm::Value *condition, DefinedFailureOutcome outcome) {
    const auto [authorized, discharged] = recordedOutcome(outcome);
    // An absent outcome is either statically infallible or discharged by
    // verified MIR proof. It does not authorize originating a different record.
    // A live outcome of the same code under another detail means the lowering
    // lost the recorded outcome; dropping the check would remove a live one.
    if (!authorized) {
      for (std::size_t index = 0;
           index < stage->definedFailure.localOrigins.size(); ++index)
        for (const auto &recorded :
             stage->definedFailure.localOrigins[index].outcomes)
          if (recorded.code == outcome.code &&
              recorded.detail != outcome.detail &&
              !isMirFailureOutcomeDischarged(*stage, index, recorded))
            throw std::logic_error(
                "LLVM checked operation lost its recorded failure detail");
      // The procedural index invariant (places.h) holds for every bound
      // test, not only Places::index: in a procedural unit an absent origin
      // never removes one. The test stays and fails InvalidOperands.
      if (!discharged && session.procedural() &&
          outcome.code == DefinedFailureCode::IndexOutOfBounds) {
        failOutside(condition);
        return;
      }
      // A verified MIR discharge proves this exact detector false. Keep the
      // fact available to LLVM after removing the runtime branch: otherwise,
      // for example, checked arithmetic becomes wrapping arithmetic and loses
      // the information needed by range and loop optimizations. An absent
      // origin alone is not a proof and must not introduce an assumption.
      if (discharged) {
        if (const auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(condition)) {
          if (!constant->isZero())
            throw std::logic_error(
                "LLVM detector contradicts its verified MIR discharge");
        } else {
          ir.CreateAssumption(ir.CreateNot(condition));
        }
      }
      return;
    }
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition);
        constant && constant->isZero())
      return;
    const auto &term = current->terminator;
    const bool terminalAllocation =
        outcome.code == DefinedFailureCode::AllocationFailure;
    if (!terminalAllocation && (term.kind != MirTerminatorKind::Invoke ||
                                term.invokeInstruction != stage->id))
      throw std::logic_error(
          "LLVM checked operation lost its Invoke in body " +
          std::to_string(static_cast<unsigned>(address.kind)) + "/" +
          std::to_string(address.owner) + " block " +
          std::to_string(current->id) + " instruction " +
          std::to_string(stage->id));
    auto *failed =
        llvm::BasicBlock::Create(session.context(), "check.failed", &function);
    auto *normal =
        llvm::BasicBlock::Create(session.context(), "check.success", &function);
    // Direct detectors expose a cold originator in the failed successor.
    // Leave their likelihood to LLVM rather than overriding that inference.
    ir.CreateCondBr(condition, failed, normal);
    ir.SetInsertPoint(failed);
    if (session.procedural()) {
      ProceduralFrame(ir, failureDestination,
                      session.procedural()->frame(address))
          .failure(current->id, *stage, outcome);
      if (terminalAllocation)
        ir.CreateRet(ir.getFalse());
      else
        failedOperation();
    } else if (terminalAllocation) {
      auto *channel = scratchChannel();
      failures.originate(ir, channel, *stage, outcome, callerSite,
                         callerArtifact);
      ir.CreateCall(
          declareRuntimeService(session, RuntimeService::AbortAllocation),
          {failures.record(ir, channel), failures.origin(ir, channel)});
      ir.CreateUnreachable();
    } else {
      failures.originate(ir, channels.at(term.failureRecord), *stage, outcome,
                         callerSite, callerArtifact);
      failedOperation();
    }
    ir.SetInsertPoint(normal);
  }
  // Draft RFC 0015 task and waker operations. A task and a waker both hold
  // one frame header address (AsyncFrameLayout); a waker may be null.
  [[nodiscard]] llvm::Value *asyncOperation(const MirInstruction &instruction) {
    auto *pointer = session.layouts().pointer();
    auto *header = session.layouts().asyncFrame(SemanticType::Void).header;
    const auto frame = [&](std::size_t index) {
      return ir.CreateLoad(pointer, operand(instruction.operands.at(index)));
    };
    const auto field = [&](llvm::Value *address, unsigned index) {
      return ir.CreateStructGEP(header, address, index);
    };
    const auto handleResult = [&](llvm::Value *address) {
      if (!instruction.result)
        throw std::logic_error("LLVM waker operation lost its result value");
      auto *storage = destination(*instruction.result);
      ir.CreateStore(address, storage);
      return storage;
    };
    const auto expect = [&](std::size_t operands) {
      if (instruction.operands.size() != operands)
        throw std::logic_error("LLVM frame operation lost an operand");
    };
    switch (instruction.intrinsic) {
    case IntrinsicKind::AsyncTaskReady:
      expect(1);
      return ir.CreateICmpNE(
          ir.CreateLoad(ir.getInt8Ty(),
                        field(frame(0), AsyncFrameLayout::doneIndex)),
          ir.getInt8(0));
    case IntrinsicKind::AsyncTaskFrame:
      // The task and its frame handle are the same address.
      expect(1);
      return handleResult(frame(0));
    case IntrinsicKind::AsyncTaskTake: {
      // Moves the finished result out and releases the frame. The frame's
      // own locals were destroyed by its body before it completed.
      expect(1);
      auto *task = frame(0);
      // A reference result is the address of its referent.
      const auto &type = instruction.operands.front().type.arguments.front();
      llvm::Value *result = nullptr;
      if (type != SemanticType::Void) {
        auto *source = ir.CreateConstInBoundsGEP1_64(
            ir.getInt8Ty(), task,
            session.layouts().asyncFrame(type).resultOffset);
        if (addressValue(session.mir(), type)) {
          if (!instruction.result)
            throw std::logic_error("LLVM task result lost its value");
          result = destination(*instruction.result);
          objectMemory.transfer(result, source, type);
        } else {
          result = load(source, type);
        }
      }
      // A frame in its caller's frame (MIR inline placement) is storage of
      // that frame, reused once the take returns; only a heap frame is
      // released.
      auto *heap = llvm::BasicBlock::Create(session.context(),
                                            "async.take.release", &function);
      auto *taken = llvm::BasicBlock::Create(session.context(),
                                             "async.take.done", &function);
      ir.CreateCondBr(
          ir.CreateICmpEQ(
              ir.CreateLoad(ir.getInt8Ty(),
                            field(task, AsyncFrameLayout::storageIndex)),
              ir.getInt8(0)),
          heap, taken);
      ir.SetInsertPoint(heap);
      objectMemory.releaseBytes(task);
      ir.CreateBr(taken);
      ir.SetInsertPoint(taken);
      return result;
    }
    // A released task is its frame's handle: the frame keeps running and
    // nothing is freed. Adopting re-wraps the same address.
    case IntrinsicKind::AsyncTaskRelease:
    case IntrinsicKind::AsyncTaskAdopt:
      expect(1);
      return handleResult(frame(0));
    // A group token holds its registry slot in its one pointer-sized word.
    case IntrinsicKind::AsyncGroupMake:
      expect(1);
      return handleResult(
          ir.CreateIntToPtr(operand(instruction.operands.at(0)), pointer));
    case IntrinsicKind::AsyncGroupSlot:
    case IntrinsicKind::AsyncGroupRelease:
      expect(1);
      return ir.CreatePtrToInt(frame(0), ir.getInt64Ty());
    case IntrinsicKind::AsyncWakerNone:
      expect(0);
      return handleResult(llvm::ConstantPointerNull::get(pointer));
    case IntrinsicKind::AsyncWakerIsNone:
      expect(1);
      return ir.CreateIsNull(frame(0));
    case IntrinsicKind::AsyncWakerDone:
      expect(1);
      return ir.CreateICmpNE(
          ir.CreateLoad(ir.getInt8Ty(),
                        field(frame(0), AsyncFrameLayout::doneIndex)),
          ir.getInt8(0));
    // Plain header accessors: a handle field is loaded into or stored from
    // waker storage, a scalar field as its integer.
    case IntrinsicKind::AsyncWakerNext:
    case IntrinsicKind::AsyncWakerWaiter:
    case IntrinsicKind::AsyncWakerWait:
    case IntrinsicKind::AsyncWakerSibling:
      expect(1);
      return handleResult(ir.CreateLoad(
          pointer, field(frame(0), headerField(instruction.intrinsic))));
    case IntrinsicKind::AsyncWakerSetNext:
    case IntrinsicKind::AsyncWakerSetWaiter:
    case IntrinsicKind::AsyncWakerSetWait:
    case IntrinsicKind::AsyncWakerSetSibling:
      expect(2);
      ir.CreateStore(frame(1),
                     field(frame(0), headerField(instruction.intrinsic)));
      return nullptr;
    case IntrinsicKind::AsyncWakerFlags:
    case IntrinsicKind::AsyncWakerPark:
      expect(1);
      return ir.CreateLoad(ir.getInt8Ty(),
                           field(frame(0), headerField(instruction.intrinsic)));
    case IntrinsicKind::AsyncWakerWaitToken:
    case IntrinsicKind::AsyncWakerGroup:
      expect(1);
      return ir.CreateLoad(ir.getInt64Ty(),
                           field(frame(0), headerField(instruction.intrinsic)));
    case IntrinsicKind::AsyncWakerSetFlags:
    case IntrinsicKind::AsyncWakerSetPark:
    case IntrinsicKind::AsyncWakerSetWaitToken:
    case IntrinsicKind::AsyncWakerSetGroup:
      expect(2);
      ir.CreateStore(operand(instruction.operands.at(1)),
                     field(frame(0), headerField(instruction.intrinsic)));
      return nullptr;
    case IntrinsicKind::AsyncWakerResume: {
      // The contract of every frame: run it until it next suspends or
      // completes by calling its resume entry exactly once per wake.
      expect(1);
      auto *woken = frame(0);
      auto *resume =
          ir.CreateLoad(pointer, field(woken, AsyncFrameLayout::resumeIndex));
      ir.CreateCall(llvm::FunctionType::get(ir.getVoidTy(), {pointer}, false),
                    resume, {woken});
      return nullptr;
    }
    case IntrinsicKind::AsyncReportBegin:
      // Bodies::emitAsyncReport defines the description once every async
      // body is known.
      expect(0);
      ir.CreateCall(
          declareRuntimeService(session, RuntimeService::AsyncReportBegin),
          {session.module().getOrInsertGlobal(asyncReportPlaceholder,
                                              ir.getInt8Ty())});
      return nullptr;
    case IntrinsicKind::AsyncWakerReport: {
      expect(1);
      auto *reported = frame(0);
      ir.CreateCall(
          declareRuntimeService(session, RuntimeService::AsyncReportFrame),
          {ir.CreateLoad(pointer,
                         field(reported, AsyncFrameLayout::resumeIndex)),
           ir.CreateLoad(ir.getInt32Ty(),
                         field(reported, AsyncFrameLayout::stateIndex))});
      return nullptr;
    }
    case IntrinsicKind::AsyncFailureCleanupActive:
      expect(0);
      return failures.cleanupActive(ir);
    default:
      throw std::logic_error("LLVM frame operation is not a frame intrinsic");
    }
  }

  // The header field a plain accessor reads or writes.
  [[nodiscard]] static unsigned headerField(IntrinsicKind intrinsic) {
    switch (intrinsic) {
    case IntrinsicKind::AsyncWakerNext:
    case IntrinsicKind::AsyncWakerSetNext:
      return AsyncFrameLayout::nextIndex;
    case IntrinsicKind::AsyncWakerWaiter:
    case IntrinsicKind::AsyncWakerSetWaiter:
      return AsyncFrameLayout::waiterIndex;
    case IntrinsicKind::AsyncWakerWait:
    case IntrinsicKind::AsyncWakerSetWait:
      return AsyncFrameLayout::waitIndex;
    case IntrinsicKind::AsyncWakerSibling:
    case IntrinsicKind::AsyncWakerSetSibling:
      return AsyncFrameLayout::siblingIndex;
    case IntrinsicKind::AsyncWakerFlags:
    case IntrinsicKind::AsyncWakerSetFlags:
      return AsyncFrameLayout::flagsIndex;
    case IntrinsicKind::AsyncWakerPark:
    case IntrinsicKind::AsyncWakerSetPark:
      return AsyncFrameLayout::parkIndex;
    case IntrinsicKind::AsyncWakerWaitToken:
    case IntrinsicKind::AsyncWakerSetWaitToken:
      return AsyncFrameLayout::waitTokenIndex;
    case IntrinsicKind::AsyncWakerGroup:
    case IntrinsicKind::AsyncWakerSetGroup:
      return AsyncFrameLayout::groupIndex;
    default:
      throw std::logic_error("LLVM frame accessor names no header field");
    }
  }
  [[nodiscard]] llvm::Value *
  formFunctionPointer(const MirInstruction &instruction) {
    if (!instruction.result)
      throw std::logic_error(
          "LLVM function-pointer formation has no result storage");
    auto *wrapper = destination(*instruction.result);
    auto *target = callables.pointerAdapter(instruction);
    ir.CreateStore(
        target,
        ir.CreateStructGEP(session.layouts().get(instruction.info.type).storage,
                           wrapper, 0));
    return wrapper;
  }
  [[nodiscard]] llvm::Value *
  invokeFunctionPointer(const MirInstruction &instruction) {
    if (instruction.operands.empty() || instruction.parameterTypes.empty())
      throw std::logic_error(
          "LLVM function-pointer invocation lost its receiver");
    const auto &receiver = instruction.parameterTypes.front();
    if (receiver.kind != SemanticType::Reference ||
        receiver.arguments.size() != 1)
      throw std::logic_error(
          "LLVM function-pointer invocation lost its capability type");
    const auto &pointerType = receiver.arguments.front();
    const auto callable = callables.pointerSignature(pointerType);
    const auto signature = callables.pointerAbi(pointerType);
    auto *wrapper = memory.selected(instruction.operands.front());
    auto *callee = ir.CreateLoad(
        session.layouts().pointer(),
        ir.CreateStructGEP(session.layouts().get(pointerType).storage, wrapper,
                           0));

    llvm::Value *resultSlot = nullptr;
    if (signature.resultDestination) {
      llvm::IRBuilder<> entry(&function.getEntryBlock(),
                              function.getEntryBlock().begin());
      resultSlot =
          instruction.result && addressValue(session.mir(), callable.result)
              ? destination(*instruction.result)
              : entry.CreateAlloca(
                    session.layouts().get(callable.result).storage);
    }
    std::vector<llvm::Value *> arguments;
    arguments.reserve(signature.parameters.size());
    for (const auto &parameter : signature.parameters) {
      switch (parameter.channel) {
      case AbiChannel::ResultDestination:
        arguments.push_back(resultSlot);
        break;
      case AbiChannel::FailureDestination:
        arguments.push_back(
            session.procedural()
                ? failureDestination
                : channels.at(current->terminator.failureRecord));
        break;
      case AbiChannel::Argument: {
        const auto index = parameter.sourceIndex + 1;
        auto *value = operand(instruction.operands.at(index));
        if (parameter.indirect &&
            !addressValue(session.mir(), instruction.operands.at(index).type)) {
          llvm::IRBuilder<> entry(&function.getEntryBlock(),
                                  function.getEntryBlock().begin());
          auto *slot = entry.CreateAlloca(value->getType());
          ir.CreateStore(value, slot);
          value = slot;
        }
        arguments.push_back(value);
        break;
      }
      case AbiChannel::Receiver:
      case AbiChannel::CallerSite:
      case AbiChannel::CallerArtifact:
        throw std::logic_error(
            "LLVM function-pointer ABI acquired an invalid channel");
      }
    }
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
    auto *result = evaluationCall(signature.type, callee, arguments);
    signature.applyTo(*result);
    return resultSlot                      ? load(resultSlot, callable.result)
           : result->getType()->isVoidTy() ? nullptr
                                           : result;
#else
    auto *status = ir.CreateCall(signature.type, callee, arguments);
    signature.applyTo(*status);
    if (const auto *package = session.options().packageCode;
        package && package->producer)
      markPointerCall(*status);
    auto *normal =
        llvm::BasicBlock::Create(session.context(), "call.success", &function);
    auto *failed =
        llvm::BasicBlock::Create(session.context(), "call.failed", &function);
    Failures::branchOnSuccess(ir, status, normal, failed);
    ir.SetInsertPoint(failed);
    failedOperation();
    ir.SetInsertPoint(normal);
    return resultSlot ? load(resultSlot, callable.result) : nullptr;
#endif
  }
  // The place-category Load copying a whole closure binding that this value
  // names, if any.
  [[nodiscard]] const MirInstruction *closureCopyLoad(const MirOperand &value) {
    const auto *defined = input.findValue(value.value);
    const auto *block =
        defined ? input.findBlock(defined->definitionBlock) : nullptr;
    if (!block)
      return nullptr;
    for (const auto &producer : block->instructions)
      if (!producer.tombstone && producer.id == defined->definition)
        return producer.kind == MirInstructionKind::Load &&
                       producer.info.category == ValueCategory::Place &&
                       producer.operands.size() == 1 &&
                       producer.operands.front().kind == MirOperandKind::Copy &&
                       producer.operands.front().place
                   ? &producer
                   : nullptr;
    return nullptr;
  }
  // Copies one complete object of hierarchy storage into fresh storage: a
  // class by its generated logical-field copy, a closure capture by capture.
  // Either installs the copy's own dispatch state.
  void copyHierarchy(llvm::Value *destination, llvm::Value *source,
                     const SemanticType &type) {
    if (type.kind == SemanticType::Lambda)
      copyClosure(destination, source, type);
    else
      lifetimes.generatedCopy(ir, destination, source, type);
  }
  // Copies one closure environment into fresh storage capture by capture.
  void copyClosure(llvm::Value *destination, llvm::Value *source,
                   const SemanticType &type) {
    const auto environment = closureEnvironmentLayout(session.mir(), type);
    if (!environment || destination == source)
      throw std::logic_error("LLVM closure copy lost its environment layout");
    auto *storage = session.layouts().get(type).storage;
    for (std::size_t index = 0; index < environment->captureTypes.size();
         ++index) {
      const auto &capture = environment->captureTypes[index];
      auto *from =
          ir.CreateStructGEP(storage, source, static_cast<unsigned>(index));
      auto *to = ir.CreateStructGEP(storage, destination,
                                    static_cast<unsigned>(index));
      if (!isBorrowingCapture(environment->captureModes[index]) &&
          needsHierarchyTransfer(session.mir(), capture)) {
        copyHierarchy(to, from, capture);
        continue;
      }
      auto *slot = storage->getStructElementType(static_cast<unsigned>(index));
      ir.CreateStore(ir.CreateLoad(slot, from), to);
    }
  }
  [[nodiscard]] llvm::Value *
  constructClosure(const MirInstruction &instruction) {
    if (!instruction.result || !instruction.lambdaTarget)
      throw std::logic_error("LLVM closure construction lost its identity");
    const auto &target = callables.lambda(*instruction.lambdaTarget);
    if (target.type != instruction.info.type ||
        target.captureTypes != instruction.closureCaptureTypes ||
        target.captureModes != instruction.closureCaptureModes ||
        target.captureTypes.size() != instruction.operands.size())
      throw std::logic_error(
          "LLVM closure construction disagrees with sealed capture facts");
    auto *environment = destination(*instruction.result);
    auto *storage = session.layouts().get(target.type).storage;
    if (target.captureTypes.empty()) {
      ir.CreateStore(ir.getInt8(0),
                     ir.CreateStructGEP(storage, environment, 0));
      return environment;
    }
    for (std::size_t index = 0; index < target.captureTypes.size(); ++index) {
      // A moved hierarchy capture was relocated into its slot by its own
      // planned transfer; storing its value would copy dispatch state.
      const auto &source = instruction.operands[index];
      if (source.kind == MirOperandKind::Value)
        if (const auto *slot = placement.target(source.value);
            slot && slot->aggregate == *instruction.result && !slot->variant &&
            slot->element == index)
          continue;
      auto *slot = ir.CreateStructGEP(storage, environment,
                                      static_cast<unsigned>(index));
      // A by-copy hierarchy capture is a generated logical-field copy that
      // installs the copy's own dispatch state, never a byte transport.
      if (source.kind == MirOperandKind::Copy && source.place &&
          target.captureModes[index] == LambdaCaptureMode::Copy &&
          needsHierarchyTransfer(session.mir(), target.captureTypes[index])) {
        copyHierarchy(slot, memory.address(source.place),
                      target.captureTypes[index]);
        continue;
      }
      store(operand(source), slot, target.captureTypes[index]);
    }
    return environment;
  }
  [[nodiscard]] llvm::Value *takeObject(const MirInstruction &instruction,
                                        llvm::Value *source) {
    const auto &type = instruction.info.type;
    if (addressValue(session.mir(), type)) {
      auto *result = destination(*instruction.result);
      objectMemory.transfer(result, source, type);
      return result;
    }
    auto *result = objectMemory.held(type);
    objectMemory.transfer(result, source, type);
    return load(result, type);
  }
  // A procedural operation refused when reached: emit only the failing edge,
  // without declaring or referencing an application symbol or an unsupported
  // representation in the host library.
  [[nodiscard]] bool refused(const MirInstruction &instruction) const {
    const auto *plan = session.procedural();
    return plan && plan->refusal(instruction);
  }
  // Keep a detached insertion point so the remaining verified SSA uses retain
  // their types.
  [[nodiscard]] llvm::Value *refusedValue(const MirInstruction &instruction) {
    const auto *plan = session.procedural();
    ProceduralFrame(ir, failureDestination, plan->frame(address))
        .refuseCall(current->id, instruction.id, *plan->refusal(instruction));
    ir.SetInsertPoint(llvm::BasicBlock::Create(
        session.context(), "runtime.unreachable", &function));
    return placeholder(instruction);
  }
  [[nodiscard]] llvm::Value *placeholder(const MirInstruction &instruction) {
    if (!instruction.result)
      return nullptr;
    auto &type = instruction.info.type;
    return llvm::PoisonValue::get(addressValue(session.mir(), type)
                                      ? ir.getPtrTy()
                                      : session.layouts().get(type).value);
  }
  [[nodiscard]] llvm::Value *call(const MirInstruction &instruction,
                                  llvm::Value *constructed = nullptr) {
    llvm::Value *placement = nullptr, *staleConstruct = nullptr;
    llvm::Value *staleArgs[3] = {};
    uint64_t staleSize = 0;
    if (const auto *plan = session.procedural();
        plan && plan->isMacro() && plan->storageCall(instruction) &&
        instruction.constructorTarget) {
      // The host checks the slot is vacant and begins its lifetime, as the
      // evaluator does before running the constructor; the constructor then
      // initializes the answered address natively.
      const auto &element = instruction.operands[0].type.arguments.at(0);
      auto layout = session.layouts().get(element);
      if (layout.alignment > alignof(uint64_t))
        throw BackendUnsupportedError(
            "unsupported procedural record alignment");
      staleArgs[0] = ir.getInt64(
          static_cast<uint64_t>(macro_abi::Storage::ConstructObject));
      staleArgs[1] =
          ir.CreatePtrToInt(operand(instruction.operands[0]), ir.getInt64Ty());
      staleArgs[2] = ir.getInt64(plan->elementKey(element));
      staleSize = layout.size;
      auto *answer =
          ProceduralFrame(ir, failureDestination, plan->frame(address))
              .service(0, staleArgs,
                       ir.getInt64(layout.size | macro_abi::deferStale),
                       nullptr, current->id, instruction.id);
      // A stale designator: construct into scratch storage, then ask again
      // without deferral, which fails as the evaluator's final write does.
      auto *scratch = llvm::IRBuilder<>(&function.getEntryBlock(),
                                        function.getEntryBlock().begin())
                          .CreateAlloca(layout.storage);
      staleConstruct = ir.CreateIsNull(answer);
      placement = ir.CreateSelect(staleConstruct, scratch,
                                  ir.CreateIntToPtr(answer, ir.getPtrTy()));
    } else if (const auto *plan = session.procedural();
               plan && plan->isMacro() && plan->storageCall(instruction)) {
      using enum IntrinsicKind;
      using S = macro_abi::Storage;
      ProceduralFrame frame(ir, failureDestination, plan->frame(address));
      auto word = [&](unsigned index) {
        auto *v = operand(instruction.operands.at(index));
        return v->getType()->isPointerTy()
                   ? ir.CreatePtrToInt(v, ir.getInt64Ty())
                   : ir.CreateZExtOrTrunc(v, ir.getInt64Ty());
      };
      auto invoke = [&](S code, llvm::Value *second,
                        llvm::Value *aux = nullptr) {
        llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(code)),
                               word(0), second};
        return frame.service(0, args, aux, nullptr, current->id,
                             instruction.id);
      };
      if (instruction.intrinsic == ConstantAllocate)
        return ir.CreateIntToPtr(invoke(S::Allocate, word(1)), ir.getPtrTy());
      if (instruction.intrinsic == ConstantRelease)
        invoke(S::Release, ir.getInt64(0));
      else if (instruction.intrinsic == ConstantConstructText) {
        // As in the evaluator, the source interval [first, first + count)
        // is checked before the count is charged or any slot is touched.
        auto *view = operand(instruction.operands.at(1));
        auto *size = ir.CreateExtractValue(view, 1);
        auto *first = word(2), *count = word(3);
        auto *outside =
            ir.CreateOr(ir.CreateICmpUGT(first, size),
                        ir.CreateICmpUGT(count, ir.CreateSub(size, first)));
        auto *bad = llvm::BasicBlock::Create(
            session.context(), "text.construct.invalid", &function);
        auto *ok = llvm::BasicBlock::Create(session.context(), "text.construct",
                                            &function);
        ir.CreateCondBr(outside, bad, ok);
        ir.SetInsertPoint(bad);
        frame.refuseCall(current->id, instruction.id,
                         ConstantEvaluationFailure::InvalidOperands);
        ir.SetInsertPoint(ok);
        auto *data =
            ir.CreatePtrToInt(ir.CreateExtractValue(view, 0), ir.getInt64Ty());
        invoke(S::ConstructText, ir.CreateAdd(data, first), count);
      } else if (instruction.intrinsic == ConstantDestroyChars)
        invoke(S::DestroyChars, word(1));
      else if (instruction.intrinsic == ObjectRelocate)
        invoke(S::Relocate, word(1), ir.getInt64(1));
      else if (instruction.intrinsic == ObjectRelocateOwned)
        invoke(S::Relocate, word(2), ir.getInt64(1));
      else if (instruction.intrinsic == ObjectRelocateRange)
        invoke(S::Relocate, word(1), word(2));
      else {
        const auto &element = instruction.operands[0].type.arguments.at(0);
        auto *type = ir.getInt64(plan->regionKey(element));
        if (instruction.intrinsic == ObjectBorrowOwned ||
            instruction.intrinsic == ObjectBorrowOwnedMut ||
            instruction.intrinsic == RawBorrow ||
            instruction.intrinsic == RawBorrowMut)
          // The borrow reads the whole pointee: its byte size lets the
          // host fail over a moved part, as the evaluator's readLocation.
          return frame.storage(
              S::Read, current->id, instruction.id,
              operand(instruction.operands[0]), plan->elementKey(element),
              ir.getInt64(session.layouts().get(element).size));
        if (instruction.intrinsic == ObjectTake) {
          auto *source =
              ir.CreateIntToPtr(invoke(S::Take, type), ir.getPtrTy());
          auto *result = takeObject(instruction, source);
          invoke(S::Destroy, type);
          return result;
        }
        if (instruction.intrinsic == ObjectConstructOwned ||
            instruction.intrinsic == ObjectInitializeOwned ||
            instruction.intrinsic == ObjectConstruct) {
          size_t source = instruction.intrinsic == ObjectConstruct ? 1 : 2;
          if (source == instruction.operands.size()) {
            invoke(S::ConstructDefault, type);
            return nullptr;
          }
          if (plan->objectBytes(element)) {
            auto layout = session.layouts().get(element);
            if (layout.alignment > alignof(uint64_t))
              throw BackendUnsupportedError(
                  "unsupported procedural record alignment");
            auto *slot = ir.CreateIntToPtr(
                invoke(S::ConstructObject, type, ir.getInt64(layout.size)),
                ir.getPtrTy());
            store(operand(instruction.operands.at(source)), slot, element);
          } else
            invoke(S::Construct, type, word(source));
        } else if (instruction.intrinsic == ObjectDestroy) {
          if (auto *item = plan->cleanup(address, instruction);
              item && item->requiresActiveCleanup) {
            auto *slot =
                ir.CreateIntToPtr(invoke(S::BorrowObject, type), ir.getPtrTy());
            destroyProcedural(instruction, *item, slot, frame.textAnswer());
          }
          invoke(S::Destroy, type);
        } else
          throw std::logic_error("missing procedural storage implementation");
      }
      return nullptr;
    }
    if (refused(instruction))
      return refusedValue(instruction);
    if (const auto location = hostedSourceLiteral(instruction))
      return scalars.literal(*location, instruction.info.type);
    if (const auto *plan = session.procedural();
        plan && (syntaxIntrinsic(instruction.intrinsic) ||
                 intrinsicTerminalFailureOutcome(instruction.intrinsic))) {
      auto &site = plan->serviceSite(plan->frame(address), instruction.id);
      std::vector<llvm::Value *> args;
      llvm::Value *length = nullptr;
      for (const auto &value : instruction.operands) {
        auto *arg = operand(value);
        if (plan->isHandle(value.type))
          arg = ir.CreateLoad(ir.getInt64Ty(), arg);
        if (value.type == SemanticType::StringView) {
          if (length)
            throw std::logic_error("multiple syntax text inputs");
          length = ir.CreateExtractValue(arg, 1);
          arg =
              ir.CreatePtrToInt(ir.CreateExtractValue(arg, 0), ir.getInt64Ty());
        }
        args.push_back(arg);
      }
      auto *answer =
          ProceduralFrame(ir, failureDestination,
                          session.procedural()->frame(address))
              .service(site.id, args, length,
                       instruction.info.type == SemanticType::StringView
                           ? session.abi().textView()
                           : nullptr);
      if (intrinsicTerminalFailureOutcome(instruction.intrinsic)) {
        // The service always fails. Neither a successful terminal reply
        // nor a fall-through continuation may be published.
        failedOperation();
        return nullptr;
      }
      if (instruction.info.type == SemanticType::Bool)
        return ir.CreateTrunc(answer, ir.getInt1Ty());
      if (!plan->isHandle(instruction.info.type))
        return answer;
      auto *slot = destination(*instruction.result);
      ir.CreateStore(answer, slot);
      return slot;
    }
    if (instruction.intrinsic == IntrinsicKind::Panic ||
        instruction.intrinsic == IntrinsicKind::FailEmptyOwner ||
        instruction.intrinsic == IntrinsicKind::FailInactiveValue ||
        instruction.intrinsic == IntrinsicKind::FailInactiveError ||
        instruction.intrinsic == IntrinsicKind::MutexLockFailure) {
      const auto &term = current->terminator;
      if (instruction.definedFailure.localOrigins.size() != 1 ||
          instruction.definedFailure.localOrigins[0].outcomes.size() != 1)
        throw std::logic_error(
            "LLVM terminal intrinsic lost its exact failure outcome");
      failures.originate(ir, channels.at(term.failureRecord), instruction,
                         instruction.definedFailure.localOrigins[0].outcomes[0],
                         callerSite, callerArtifact,
                         instruction.intrinsic == IntrinsicKind::Panic
                             ? operand(instruction.operands.at(0))
                             : nullptr);
      failedOperation();
      return nullptr;
    }
    if (const auto outcome =
            intrinsicBooleanFailureOutcome(instruction.intrinsic)) {
      auto *condition = operand(instruction.operands.at(0));
      if (!condition->getType()->isIntegerTy(1))
        throw std::logic_error(
            "LLVM checked condition lost its sealed Boolean type");
      guard(ir.CreateNot(condition), *outcome);
      return nullptr;
    }
    std::size_t argumentOffset = 0;
    if ((instruction.intrinsic == IntrinsicKind::ObjectConstruct ||
         instruction.intrinsic == IntrinsicKind::ObjectConstructOwned)) {
      if (!nativeObjectConstructionShape(session.mir(), instruction))
        throw BackendUnsupportedError("LLVM object construction requires its "
                                      "exact selected/generated plan");
      constructed = placement ? placement : operand(instruction.operands[0]);
      argumentOffset =
          instruction.intrinsic == IntrinsicKind::ObjectConstructOwned ? 2 : 1;
      if (!instruction.constructorTarget) {
        const auto &type = instruction.parameterTypes[0].arguments[0];
        if (instruction.operands.size() == argumentOffset + 1 &&
            needsHierarchyTransfer(session.mir(), type)) {
          // A moved owned argument relocates with its exact cleanup state; a
          // copy writes logical fields and installs its own dispatch state.
          auto *value = operand(instruction.operands[argumentOffset]);
          if (instruction.constructorKind == ConstructorKind::Move ||
              takesMovedPayload(session.program().mir(), input, instruction))
            ir.CreateCall(lifetimes.generatedRelocation(type),
                          {constructed, value});
          else
            lifetimes.generatedCopy(ir, constructed, value, type);
          return nullptr;
        }
        if (instruction.operands.size() == argumentOffset + 1) {
          auto *value = operand(instruction.operands[argumentOffset]);
          store(value, constructed, type);
          if (instruction.constructorKind == ConstructorKind::Move &&
              addressValue(session.mir(), type))
            lifetimes.moved(ir, value, type);
        } else {
          ir.CreateStore(
              llvm::Constant::getNullValue(session.layouts().get(type).storage),
              constructed);
        }
        lifetimes.active(ir, constructed, type, true);
        return nullptr;
      }
      // Keep the original MIR instruction, stage and ownership events. Only
      // source-argument indexing skips the already evaluated raw destination.
    } else if (instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner) {
      if (!nativeUniqueConstructionShape(session.mir(), instruction))
        throw BackendUnsupportedError("LLVM unique construction requires its "
                                      "exact selected/generated plan");
      const auto &type = instruction.info.type.arguments[0];
      if (type.kind == SemanticType::Class) {
        const auto *allocation =
            input.findDropObligation(instruction.objectAllocation);
        if (!allocation ||
            allocation->kind != MirDropObligationKind::ObjectAllocation ||
            allocation->dropType.type != instruction.info.type)
          throw std::logic_error(
              "LLVM unique construction lost its allocation-only obligation");
        constructed =
            load(memory.address(allocation->place), instruction.info.type);
      } else {
        constructed = allocateOwned(instruction);
      }
      if (!instruction.constructorTarget) {
        if (type.kind == SemanticType::Class &&
            needsHierarchyTransfer(session.mir(), type) &&
            (session.layouts().instance(type).polymorphic ||
             !instruction.operands.empty())) {
          if (instruction.constructorKind == ConstructorKind::Copy)
            // Copies logical fields from the checked source view, then
            // installs the allocation's own dispatch state.
            lifetimes.generatedCopy(ir, constructed,
                                    operand(instruction.operands.at(0)), type);
          else if (instruction.constructorKind == ConstructorKind::Move)
            // Relocates the moved owned argument with its cleanup state.
            ir.CreateCall(lifetimes.generatedRelocation(type),
                          {constructed, operand(instruction.operands.at(0))});
          else
            // Installs the exact active dispatch state and arms cleanup.
            lifetimes.generatedEmpty(ir, constructed, input, instruction);
          return constructed;
        }
        if (instruction.operands.empty()) {
          ir.CreateStore(
              llvm::Constant::getNullValue(session.layouts().get(type).storage),
              constructed);
        } else {
          auto *value = operand(instruction.operands[0]);
          store(value, constructed, type);
          if (instruction.constructorKind == ConstructorKind::Move &&
              addressValue(session.mir(), type))
            lifetimes.moved(ir, value, type);
        }
        lifetimes.active(ir, constructed, type, true);
        return constructed;
      }
    } else if (instruction.intrinsic != IntrinsicKind::None) {
#if defined(GTI_LLVM_C04_MIR_EVALUATION)
      if (instruction.intrinsic == IntrinsicKind::ThreadScope) {
        if (current->terminator.kind != MirTerminatorKind::Invoke ||
            current->terminator.invokeInstruction != instruction.id)
          throw BackendUnsupportedError(
              "C04 worker scope lost its MIR failure edge");
        std::vector<llvm::Value *> inputs;
        for (const auto &value : instruction.operands)
          inputs.push_back(operand(value));
        auto *outcome = emitC04Scope(
            session, ir, address, instruction, inputs,
            channels.at(current->terminator.failureRecord), lifetimes);
        auto *normal = llvm::BasicBlock::Create(session.context(), "c04.joined",
                                                &function);
        auto *failed = llvm::BasicBlock::Create(session.context(),
                                                "c04.worker.failed", &function);
        ir.CreateCondBr(ir.CreateICmpSLT(outcome, ir.getInt32(0)), failed,
                        normal);
        ir.SetInsertPoint(failed);
        failedOperation();
        ir.SetInsertPoint(normal);
        return outcome;
      }
#endif
      if (Atomics::handles(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &source : instruction.operands)
          inputs.push_back(operand(source));
        return atomics.emit(input, instruction, inputs);
      }
      if (Mutexes::handles(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &source : instruction.operands)
          inputs.push_back(operand(source));
        return Mutexes(session, ir).emit(input, instruction, inputs);
      }
      if (ThreadTasks::handles(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &source : instruction.operands)
          inputs.push_back(operand(source));
        const auto &term = current->terminator;
        const bool checked = term.kind == MirTerminatorKind::Invoke &&
                             term.invokeInstruction == instruction.id;
        const ThreadTasks::Stage threadStage{
            .address = address,
            .body = input,
            .instruction = instruction,
            .inputs = inputs,
            .failure = checked ? channels.at(term.failureRecord) : nullptr,
            .failed = checked
                          ? std::function<void()>([this] { failedOperation(); })
                          : std::function<void()>{},
            .destination =
                [&] {
                  if (!instruction.result)
                    throw std::logic_error(
                        "LLVM managed-thread result lost its value");
                  return destination(*instruction.result);
                },
            .store =
                [this](llvm::Value *target, llvm::Value *value,
                       const SemanticType &type) {
                  store(value, target, type);
                },
            .load =
                [this](llvm::Value *source, const SemanticType &type) {
                  return load(source, type);
                }};
        return threads.emit(ir, threadStage);
      }
      if (instruction.intrinsic >= IntrinsicKind::AsyncTaskReady &&
          instruction.intrinsic <= IntrinsicKind::AsyncFailureCleanupActive)
        return asyncOperation(instruction);
      if (instruction.intrinsic == IntrinsicKind::FunctionPointerFromItem)
        return formFunctionPointer(instruction);
      if (instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke)
        return invokeFunctionPointer(instruction);
      if (PolymorphicStorage::handles(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &value : instruction.operands)
          inputs.push_back(operand(value));
        return polymorphicStorage.emit(ir, input, instruction, inputs);
      }
      if (instruction.intrinsic == IntrinsicKind::RestoringExchange)
        return restoringExchange(instruction);
      if (instruction.intrinsic == IntrinsicKind::ObjectRelocateOwned) {
        if (!mir_detail::objectRelocateOwned(session.mir(), instruction))
          throw std::logic_error(
              "LLVM owned relocation lost its storage witnesses");
        const auto &type = instruction.parameterTypes[0].arguments[0];
        auto *target = operand(instruction.operands[0]);
        auto *source = operand(instruction.operands[2]);
        if (needsHierarchyTransfer(session.mir(), type)) {
          ir.CreateCall(lifetimes.generatedRelocation(type), {target, source});
        } else {
          store(load(source, type), target, type);
          lifetimes.moved(ir, source, type);
          lifetimes.active(ir, target, type, true);
        }
        return nullptr;
      }
      if (instruction.intrinsic == IntrinsicKind::ObjectInitializeOwned) {
        if (!mir_detail::objectInitializeOwned(session.mir(), instruction))
          throw std::logic_error(
              "LLVM owned initialization lost its storage witness");
        const auto &type = instruction.parameterTypes[2];
        auto *target = operand(instruction.operands[0]);
        auto *value = operand(instruction.operands[2]);
        // The owner operand is evaluated/staged normally, but carries only
        // checked lifetime authority; it is not an extra runtime allocation.
        if (needsHierarchyTransfer(session.mir(), type)) {
          ir.CreateCall(lifetimes.generatedRelocation(type), {target, value});
        } else {
          store(value, target, type);
          if (addressValue(session.mir(), type))
            lifetimes.moved(ir, value, type);
          lifetimes.active(ir, target, type, true);
        }
        return nullptr;
      }
      if (instruction.intrinsic == IntrinsicKind::ObjectTake) {
        if (!mir_detail::objectTake(session.mir(), instruction))
          throw std::logic_error(
              "LLVM object take lost its verified ownership transfer");
        return takeObject(instruction, operand(instruction.operands.front()));
      }
      if (Memory::handles(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &value : instruction.operands)
          inputs.push_back(operand(value));
        const auto &term = current->terminator;
        const bool checked = term.kind == MirTerminatorKind::Invoke &&
                             term.invokeInstruction == instruction.id;
        const auto emitted = objectMemory.emit(
            instruction, inputs,
            checked ? channels.at(term.failureRecord) : nullptr,
            current->activeFailure != 0);
        if (!emitted.handled)
          throw std::logic_error("LLVM memory dispatch lost its operation");
        if (emitted.status && checked) {
          auto *normal = llvm::BasicBlock::Create(session.context(),
                                                  "memory.success", &function);
          auto *failed = llvm::BasicBlock::Create(session.context(),
                                                  "memory.failed", &function);
          Failures::branchOnSuccess(ir, emitted.status, normal, failed);
          ir.SetInsertPoint(failed);
          failedOperation();
          ir.SetInsertPoint(normal);
        }
        return emitted.value;
      }
      switch (instruction.intrinsic) {
      case IntrinsicKind::StringViewSize:
        return ir.CreateExtractValue(countedTextValue(*instruction.receiver),
                                     1);
      case IntrinsicKind::StringViewEmpty:
        return ir.CreateICmpEQ(
            ir.CreateExtractValue(countedTextValue(*instruction.receiver), 1),
            ir.getInt64(0));
      case IntrinsicKind::ArraySize:
        return ir.getInt64(instruction.receiver->type.arrayLength);
      case IntrinsicKind::ArrayRangeBegin:
        return ir.getInt64(0);
      case IntrinsicKind::EraseReference:
      case IntrinsicKind::EraseReferenceMut:
      case IntrinsicKind::RestoreReference:
      case IntrinsicKind::RestoreReferenceMut:
        return memory.selected(instruction.operands.at(0));
      case IntrinsicKind::RawPointerConversion:
      case IntrinsicKind::ObjectBorrowOwned:
      case IntrinsicKind::ObjectBorrowOwnedMut:
      case IntrinsicKind::RawBorrow:
      case IntrinsicKind::RawBorrowMut:
        return operand(instruction.operands.at(0));
      case IntrinsicKind::TextViewFromAddress: {
        if (auto *plan = session.procedural()) {
          auto &site = plan->serviceSite(plan->frame(address), instruction.id);
          llvm::Value *args[] = {
              ir.CreatePtrToInt(operand(instruction.operands[0]),
                                ir.getInt64Ty()),
              operand(instruction.operands[1])};
          return ProceduralFrame(ir, failureDestination, plan->frame(address))
              .service(site.id, args, nullptr, session.abi().textView(),
                       current->id, instruction.id);
        }
        llvm::Value *view =
            llvm::Constant::getNullValue(session.abi().textView());
        view =
            ir.CreateInsertValue(view, operand(instruction.operands.at(0)), 0);
        return ir.CreateInsertValue(view, operand(instruction.operands.at(1)),
                                    1);
      }
      case IntrinsicKind::CStringFromAddress:
        return operand(instruction.operands.at(0));
      case IntrinsicKind::TextViewNarrow: {
        // Offset zero is valid for the null address of an empty view, and
        // the source precondition keeps every other offset in its extent.
        auto *place = operand(instruction.operands.at(0));
        llvm::Value *view = load(place, SemanticType::StringView);
        if (auto *plan = session.procedural()) {
          // The checked service validates the slice before forming any
          // pointer; like the interpreter, it charges no step per byte. The same derivation lets the parent
          // resolve later syntax arguments without trusting worker addresses.
          auto &site = plan->serviceSite(plan->frame(address), instruction.id);
          std::array<llvm::Value *, 3> args{
              ir.CreatePtrToInt(ir.CreateExtractValue(view, 0),
                                ir.getInt64Ty()),
              operand(instruction.operands.at(1)),
              operand(instruction.operands.at(2))};
          ProceduralFrame(ir, failureDestination, plan->frame(address))
              .service(site.id, args, ir.CreateExtractValue(view, 1), nullptr);
        }
        auto *address =
            ir.CreateInBoundsGEP(ir.getInt8Ty(), ir.CreateExtractValue(view, 0),
                                 operand(instruction.operands.at(1)));
        view = ir.CreateInsertValue(view, address, 0);
        view =
            ir.CreateInsertValue(view, operand(instruction.operands.at(2)), 1);
        // Writing the narrowed view back measures an owned allocation it
        // lies in again, as any assignment to it does.
        if (currentWork)
          currentWork->ownerWrite(place, view, SemanticType::StringView);
        store(view, place, SemanticType::StringView);
        return nullptr;
      }
      default:
        break;
      }
      if (simdIntrinsic(instruction.intrinsic)) {
        const std::array addresses{memory.selected(instruction.operands.at(0)),
                                   memory.selected(instruction.operands.at(1)),
                                   memory.selected(instruction.operands.at(2))};
        const std::array arrays{
            session.layouts().get(
                instruction.parameterTypes.at(0).arguments.at(0)),
            session.layouts().get(
                instruction.parameterTypes.at(1).arguments.at(0)),
            session.layouts().get(
                instruction.parameterTypes.at(2).arguments.at(0))};
        emitSimd(ir, instruction, addresses, arrays);
        return nullptr;
      }
      if (instruction.intrinsic ==
              IntrinsicKind::NumericTypeParameterConversion ||
          instruction.intrinsic == IntrinsicKind::NumericAliasConversion)
        return scalars.convert(operand(instruction.operands.at(0)),
                               instruction.operands[0].type,
                               instruction.info.type);
      if (instruction.intrinsic ==
          IntrinsicKind::DefaultTypeParameterConstruction)
        return llvm::Constant::getNullValue(
            session.layouts().get(instruction.info.type).value);
      if (instruction.intrinsic == IntrinsicKind::Move)
        return operand(instruction.operands.at(0));
      if (instruction.intrinsic == IntrinsicKind::EnumUnderlyingValue) {
        // A sealed integral enum is already represented by its own underlying
        // integer type, so this reads that value in its declared domain.
        // Admission established that the result is exactly that sealed
        // underlying type, so no range check applies.
        return scalars.convert(operand(instruction.operands.at(0)),
                               instruction.operands.at(0).type,
                               instruction.info.type, false);
      }
      if (integerArithmeticIntrinsic(instruction.intrinsic)) {
        std::vector<llvm::Value *> inputs;
        for (const auto &value : instruction.operands)
          inputs.push_back(operand(value));
        return scalars.compute(instruction, inputs);
      }
      throw BackendUnsupportedError("LLVM scalar intrinsic is not implemented");
    }
    const MirFunctionInstance *target =
        instruction.functionTarget
            ? session.mir().findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    const MirLambdaInstance *lambdaTarget =
        instruction.lambdaTarget
            ? session.mir().findLambda(*instruction.lambdaTarget)
            : nullptr;
    const auto constructor = instruction.constructorTarget;
    if (instruction.nativeCalleeType) {
      if (!nativeCIndirectCallContract(
              session.mir(), session.program().target(), input, instruction))
        throw BackendUnsupportedError(
            "LLVM indirect C call requires its exact staged native signature");
      auto *callee = operand(*instruction.receiver);
      std::vector<llvm::Value *> arguments;
      for (const auto &argument : instruction.operands)
        arguments.push_back(operand(argument));
      auto *resultDestination =
          instruction.result &&
                  addressValue(session.mir(), instruction.info.type)
              ? destination(*instruction.result)
              : nullptr;
      return emitNativeCIndirectCall(session, ir, input, instruction, callee,
                                     arguments, resultDestination);
    }
    if (!target && !lambdaTarget && !instruction.bodyTarget && !constructor)
      throw BackendUnsupportedError(
          "LLVM scalar call requires an exact direct target");
    if (target && (target->cThreadOperation == CThreadRuntimeOperation::Begin ||
                   target->cThreadOperation == CThreadRuntimeOperation::End)) {
      if (!nativeCThreadLifecycleCall(session.mir(), input, instruction))
        throw BackendUnsupportedError(
            "LLVM C-thread lifecycle lost its sealed startup operation");
      ir.CreateCall(declareRuntimeService(
          session, target->cThreadOperation == CThreadRuntimeOperation::Begin
                       ? RuntimeService::BeginCThreadRuntime
                       : RuntimeService::EndCThreadRuntime));
      return nullptr;
    }
    if (target &&
        target->processMemoryOperation != ProcessMemoryRuntimeOperation::None) {
      std::vector<llvm::Value *> inputs;
      for (const auto &value : instruction.operands)
        inputs.push_back(operand(value));
      return objectMemory.processCall(*target, inputs);
    }
    if (target && target->linkage == LanguageLinkage::C) {
      const auto &program = session.mir();
      const auto &targetInfo = session.program().target();
      if (!nativeCDirectCallContract(program, targetInfo, input, instruction))
        throw BackendUnsupportedError(
            "LLVM direct C call requires its supported exact import profile");
      std::vector<llvm::Value *> arguments;
      for (const auto &argument : instruction.operands)
        arguments.push_back(operand(argument));
      auto *resultDestination =
          instruction.result && addressValue(program, target->returnType)
              ? destination(*instruction.result)
              : nullptr;
      return emitNativeCDirectCall(session, ir, input, instruction, arguments,
                                   resultDestination);
    }
    FunctionAbi signature;
    llvm::Value *callee = nullptr;
    llvm::Value *receiver = nullptr;
    // The evaluator reads the receiver whole: a value that designates a
    // place there, a place where it is.
    if (instruction.receiver)
      chargeReferenceValue(*instruction.receiver);
    const auto selectedReceiver = [&] {
      auto *selected = memory.selected(*instruction.receiver);
      if (const auto &named = *instruction.receiver; bodyWork && named.place)
        bodyWork->chargeRead(*input.findPlace(named.place), selected,
                             input.findPlace(named.place)->type);
      return selected;
    };
    if (target && instruction.dispatch == CallDispatch::Virtual) {
      const auto plan = dispatch.planCall(instruction);
      const auto selected =
          dispatch.loadCall(ir, instruction, plan, selectedReceiver());
      signature = plan.abi.call;
      callee = selected.callee;
      receiver = selected.receiver;
    } else if (target) {
      signature =
          target->linkage == LanguageLinkage::C
              ? session.abi().nativeC(target->returnType,
                                      target->parameterTypes)
              : session.abi().gti(target->returnType, target->parameterTypes,
                                  target->mayRaiseDefinedFailure,
                                  target->owner && !target->staticMember,
                                  target->tracksCaller);
      callee = session.abi().declareFunction(target->id);
      if (target->owner && !target->staticMember && instruction.receiver)
        receiver = dispatch.directReceiver(ir, instruction, selectedReceiver());
    } else {
      const auto address =
          constructor ? MirBodyAddress{MirBodyKind::Constructor, *constructor}
          : lambdaTarget ? MirBodyAddress{MirBodyKind::Lambda, lambdaTarget->id}
                         : *instruction.bodyTarget;
      signature = bodyAbi(address);
      callee = findFunction(address);
    }
    const auto &resultType = target         ? target->returnType
                             : lambdaTarget ? lambdaTarget->returnType
                                            : instruction.info.type;
    llvm::Value *resultSlot = nullptr;
    if (signature.resultDestination) {
      llvm::IRBuilder<> entry(&function.getEntryBlock(),
                              function.getEntryBlock().begin());
      resultSlot =
          instruction.result && addressValue(session.mir(), resultType)
              ? destination(*instruction.result)
              : entry.CreateAlloca(session.layouts().get(resultType).storage);
    }
    std::vector<llvm::Value *> arguments;
    for (const auto &parameter : signature.parameters) {
      switch (parameter.channel) {
      case AbiChannel::ResultDestination:
        arguments.push_back(resultSlot);
        break;
      case AbiChannel::FailureDestination:
        // Every native macro helper can exhaust the request budget, even
        // when its MIR has no language-level failure continuation.
        arguments.push_back(
            session.procedural()
                ? failureDestination
                : channels.at(current->terminator.failureRecord));
        break;
      case AbiChannel::CallerSite:
        arguments.push_back(instruction.forwardsCallerLocation
                                ? callerSite
                                : ir.getInt32(instruction.callerLocationSite));
        break;
      case AbiChannel::CallerArtifact:
        arguments.push_back(instruction.forwardsCallerLocation
                                ? callerArtifact
                                : failures.artifact());
        break;
      case AbiChannel::Argument: {
        const auto &source =
            instruction.operands.at(parameter.sourceIndex + argumentOffset);
        auto *value = operand(source);
        if (parameter.indirect && !addressValue(session.mir(), source.type)) {
          llvm::IRBuilder<> entry(&function.getEntryBlock(),
                                  function.getEntryBlock().begin());
          auto *slot = entry.CreateAlloca(value->getType());
          ir.CreateStore(value, slot);
          value = slot;
        }
        arguments.push_back(value);
        break;
      }
      case AbiChannel::Receiver:
        arguments.push_back(constructed ? constructed
                            : instruction.receiver
                                ? receiver ? receiver : selectedReceiver()
                                : thisAddress);
        if (!arguments.back())
          throw std::logic_error("LLVM call lost its sealed receiver");
        break;
      }
    }
    if (session.procedural())
      ProceduralFrame(ir, failureDestination,
                      session.procedural()->frame(address))
          .push(current->id, instruction.id, session.procedural()->isMacro());
    llvm::FunctionType *calleeType = signature.type;
    // A call MIR places inline builds the callee's frame in this frame's
    // child-frame storage, through the callee's inline ramp.
    if ((target || lambdaTarget) &&
        instruction.dispatch != CallDispatch::Virtual)
      if (auto *storage = childFrame(instruction)) {
        callee = asyncInlineRamp(
            session,
            target ? MirBodyAddress{MirBodyKind::Function, target->id}
                   : MirBodyAddress{MirBodyKind::Lambda, lambdaTarget->id},
            signature.type);
        calleeType = llvm::cast<llvm::Function>(callee)->getFunctionType();
        signature.type = calleeType;
        arguments.push_back(storage);
      }
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
    auto *result = evaluationCall(calleeType, callee, arguments);
#else
    auto *result = ir.CreateCall(calleeType, callee, arguments);
#endif
    signature.applyTo(*result);
    if (signature.statusResult) {
      auto *normal = llvm::BasicBlock::Create(session.context(), "call.success",
                                              &function);
      auto *failed =
          llvm::BasicBlock::Create(session.context(), "call.failed", &function);
      Failures::branchOnSuccess(ir, result, normal, failed);
      ir.SetInsertPoint(failed);
      // Infallibility of the source call does not discharge a budget
      // failure. Such a call has no MIR failure continuation.
      if (session.procedural() &&
          (current->terminator.kind != MirTerminatorKind::Invoke ||
           current->terminator.invokeInstruction != instruction.id))
        ir.CreateRet(ir.getFalse());
      else
        failedOperation();
      ir.SetInsertPoint(normal);
      if (session.procedural())
        ProceduralFrame(ir, failureDestination,
                        session.procedural()->frame(address))
            .pop();
    }
    if (staleConstruct) {
      auto *fail = llvm::BasicBlock::Create(session.context(),
                                            "construct.stale", &function);
      auto *done = llvm::BasicBlock::Create(session.context(),
                                            "construct.placed", &function);
      ir.CreateCondBr(staleConstruct, fail, done);
      ir.SetInsertPoint(fail);
      ProceduralFrame(ir, failureDestination,
                      session.procedural()->frame(address))
          .service(0, staleArgs, ir.getInt64(staleSize), nullptr, current->id,
                   instruction.id);
      ir.CreateBr(done);
      ir.SetInsertPoint(done);
    }
    return constructed                     ? constructed
           : resultSlot                    ? load(resultSlot, resultType)
           : result->getType()->isVoidTy() ? nullptr
                                           : result;
  }
  void lifecycle(std::span<const MirLifecycleEvent> events) {
    for (const auto &event : events) {
      if (event.source) {
        if (auto *debug = session.debugInfo())
          debug->endLocal(
              ir,
              *input.findPlace(input.findDropObligation(event.source)->place));
        ir.CreateStore(ir.getFalse(), live.at(event.source));
      }
      if (event.target)
        ir.CreateStore(ir.getTrue(), live.at(event.target));
    }
  }
  llvm::Value *allocateOwned(const MirInstruction &instruction) {
    auto *plan = session.procedural();
    if (!plan)
      return objectMemory.allocateObject(instruction);
    auto layout = session.layouts().get(instruction.info.type.arguments.at(0));
    if (layout.alignment > alignof(uint64_t))
      throw BackendUnsupportedError("unsupported procedural owner alignment");
    return ProceduralFrame(ir, failureDestination, plan->frame(address))
        .storage(macro_abi::Storage::AllocateOwner, current->id, instruction.id,
                 nullptr, std::max<uint64_t>(1, layout.size));
  }
  void destroyProcedural(const MirInstruction &instruction,
                         const MirDropType &recipe, llvm::Value *storage,
                         llvm::Value *sourcePath, MirPlaceId place = 0) {
    auto *plan = session.procedural();
    if (plan->cleanup(this->address, instruction) != &recipe)
      throw std::logic_error("unsealed procedural cleanup");
    ProceduralFrame frame(ir, failureDestination, plan->frame(this->address));
    // The place being destroyed, when it is a local or a field of one.
    // Each visited field extends it while the path stays a field path.
    const auto fields = place ? fieldPath(place) : std::optional<FieldPath>{};
    // A registered local's storage: as in the evaluator, cleanup reads each
    // owner inside it only while the local holds a value outside any part
    // moved out of it.
    const MirPlace *held = nullptr;
    if (const auto *target = place ? input.findPlace(place) : nullptr;
        target && target->root == MirPlaceRootKind::Binding &&
        addressTaken.contains(target->binding) &&
        std::ranges::all_of(target->projections, [](const auto &part) {
          return part.kind == MirProjectionKind::Field ||
                 part.kind == MirProjectionKind::Index;
        }))
      held = target;
    // An active cleanup of the object an assignment replaces through a
    // pointer, whose lifetime Storage::ResolveCleanup left to the cleanup.
    const auto *replaced = place ? input.findPlace(place) : nullptr;
    const bool replacedThroughPointer =
        instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
        replaced && !replaced->projections.empty() &&
        (replaced->projections.front().kind ==
             MirProjectionKind::RawDereference ||
         replaced->projections.front().kind == MirProjectionKind::RawIndex);
    const auto present = [&](auto &visit, const MirDropType &item,
                             llvm::Value *storage, size_t level,
                             llvm::Value *path, const FieldPath *at,
                             bool local) -> void {
      if (item.fixedArray || item.type.kind == SemanticType::Enum) {
        const auto *payload = plan->mir().findPayloadEnum(item.type);
        // As in the evaluator, the cleanup reads the tag, which must be
        // alive: in a registered local, or reached through a pointer.
        if (payload && local && (held || replacedThroughPointer)) {
          llvm::Value *check[] = {
              ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::CheckTag)),
              ir.CreatePtrToInt(storage, ir.getInt64Ty()), ir.getInt64(0)};
          ProceduralFrame tag(ir, failureDestination,
                              plan->frame(this->address));
          if (held)
            tag.root(rootWords(session, ir, memory, *held));
          tag.service(0, check, ir.getInt64(0), nullptr, current->id,
                      instruction.id);
        }
        if (payload)
          frame.debit(current->id, instruction.id,
                      ir.CreateAnd(path, ir.getInt64(UINT32_MAX)),
                      macro_abi::PayloadSelectBudget);
        lifetimes.aggregateCleanup(
            ir, item, storage,
            [&](const MirDropType &child, llvm::Value *field) {
              auto *selected = frame.project(
                  current->id, instruction.id, path,
                  *procedural::cleanupNodeWidth(plan->mir(), item, child));
              visit(visit, child, field, level + 1, selected, nullptr, local);
            },
            instruction.kind == MirInstructionKind::CleanupBeforeAssign);
        return;
      }
      if (item.type.kind == SemanticType::UniqueOwner) {
        if (held && local) {
          llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(
                                     macro_abi::Storage::CheckValue)),
                                 ir.CreatePtrToInt(storage, ir.getInt64Ty()),
                                 ir.getInt64(0)};
          frame.root(rootWords(session, ir, memory, *held))
              .service(0, args,
                       ir.getInt64(session.layouts().get(item.type).size),
                       nullptr, current->id, instruction.id);
        } else if (replacedThroughPointer && local) {
          // As in the evaluator, the cleanup reads the owner's value, which
          // fails if the object the pointer names had ended.
          llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(
                                     macro_abi::Storage::CheckValue)),
                                 ir.CreatePtrToInt(storage, ir.getInt64Ty()),
                                 ir.getInt64(0)};
          ProceduralFrame(ir, failureDestination, plan->frame(this->address))
              .service(0, args, ir.getInt64(macro_abi::replacedObject), nullptr,
                       current->id, instruction.id);
        }
        frame.debit(current->id, instruction.id,
                    ir.CreateAnd(path, ir.getInt64(UINT32_MAX)),
                    macro_abi::ValueBudget);
        auto *value = load(storage, item.type);
        auto *run = llvm::BasicBlock::Create(session.context(), "owner.release",
                                             &function);
        auto *done = llvm::BasicBlock::Create(session.context(), "owner.done",
                                              &function);
        ir.CreateCondBr(ir.CreateIsNull(value), done, run);
        ir.SetInsertPoint(run);
        if (!item.aggregate.empty())
          visit(visit, item.aggregate.at(0), value, level + 1, ir.getInt64(0),
                nullptr, false);
        else if (item.destructor) {
          const MirDropType leaf{.type = item.type.arguments.at(0),
                                 .classInstance = item.uniquePointeeClass,
                                 .destructor = item.destructor,
                                 .requiresActiveCleanup = true};
          visit(visit, leaf, value, level + 1, ir.getInt64(0), nullptr, false);
        }
        frame.storage(macro_abi::Storage::DestroyOwner, current->id,
                      instruction.id, value);
        ir.CreateStore(llvm::ConstantPointerNull::get(ir.getPtrTy()), storage);
        ir.CreateBr(done);
        ir.SetInsertPoint(done);
        return;
      }
      // As in the evaluator, destroy() reads a destructor's receiver first:
      // one inside a registered local whose lifetime ended, or that was
      // moved, fails that read (NonConstantReference).
      if (item.destructor && held && local) {
        llvm::Value *check[] = {ir.getInt64(static_cast<uint64_t>(
                                    macro_abi::Storage::CheckReceiver)),
                                ir.CreatePtrToInt(storage, ir.getInt64Ty()),
                                ir.getInt64(0)};
        frame.root(rootWords(session, ir, memory, *held))
            .service(0, check,
                     ir.getInt64(session.layouts().get(item.type).size),
                     nullptr, current->id, instruction.id);
      } else if (item.destructor && replacedThroughPointer && local) {
        // Or the receiver of an object a pointer names that had ended.
        llvm::Value *check[] = {ir.getInt64(static_cast<uint64_t>(
                                    macro_abi::Storage::CheckReceiver)),
                                ir.CreatePtrToInt(storage, ir.getInt64Ty()),
                                ir.getInt64(0)};
        ProceduralFrame(ir, failureDestination, plan->frame(this->address))
            .service(0, check, ir.getInt64(0), nullptr, current->id,
                     instruction.id);
      }
      if (item.destructor)
        lifetimes.sourceDestructor(
            ir, item, item.type, storage, failureDestination,
            [&](llvm::Function *callee, std::vector<llvm::Value *> &args,
                bool) {
              frame.pushDestructor(current->id, instruction.id, level, path);
              return ir.CreateCall(callee, args);
            },
            [&](llvm::Value *status) {
              auto *failed = llvm::BasicBlock::Create(session.context(),
                                                      "drop.failed", &function);
              auto *success = llvm::BasicBlock::Create(
                  session.context(), "drop.success", &function);
              Failures::branchOnSuccess(ir, status, success, failed);
              ir.SetInsertPoint(failed);
              ir.CreateRet(ir.getFalse());
              ir.SetInsertPoint(success);
              frame.pop();
              frame.pop();
            });
      if (!item.aggregate.empty()) {
        auto *child =
            frame.project(current->id, instruction.id, path,
                          *procedural::cleanupNodeWidth(
                              plan->mir(), item, item.aggregate.front()));
        for (auto &field : item.aggregate) {
          std::optional<FieldPath> inner;
          if (at && field.uniqueOwnerField) {
            inner = *at;
            inner->second.push_back(field.uniqueOwnerField);
          }
          visit(visit, field, lifetimes.childAddress(ir, item, field, storage),
                level + 1, child, inner ? &*inner : nullptr, local);
        }
      }
    };
    const auto destroy = [&](auto &visit, const MirDropType &item,
                             llvm::Value *storage, size_t level,
                             llvm::Value *path, const FieldPath *at,
                             bool local) -> void {
      if (!item.requiresActiveCleanup)
        return;
      if (!lifetimes.needsMoveState(item.type))
        throw BackendUnsupportedError(
            "a cleanup without a state that shows its object was moved out");
      frame.beginCleanup(current->id, instruction.id, level);
      // Like the evaluator, a field moved out of the local, or an object
      // moved out whole through its rvalue receiver, is charged and then
      // skipped. The object itself decides: one that still holds something
      // to clean up is live, whatever a flag or a record says of the object
      // its storage held before, and is always cleaned up.
      llvm::BasicBlock *skip = nullptr;
      const auto skipIf = [&](llvm::Value *moved, const char *name) {
        auto *run =
            llvm::BasicBlock::Create(session.context(), name, &function);
        if (!skip)
          skip = llvm::BasicBlock::Create(session.context(), "cleanup.moved",
                                          &function);
        ir.CreateCondBr(moved, skip, run);
        ir.SetInsertPoint(run);
      };
      // The host is asked before the object's state is read, because
      // `storage` need not be an address: an assignment through a pointer to
      // a vacant region slot reaches here with the slot's number
      // (Storage::ResolveCleanup), which only the check in present() that
      // then fails may see. Reading it would access invalid memory. A
      // recorded address was an object's when its value was moved out.
      const auto skipRecorded = [&](const char *name) {
        const auto check = [&](uint64_t live) {
          return ir.CreateIsNotNull(frame.storage(
              macro_abi::Storage::CheckWhole, current->id, instruction.id,
              storage, session.layouts().get(item.type).size,
              ir.getInt64(live)));
        };
        auto *ask = check(0);
        auto *state = llvm::BasicBlock::Create(session.context(),
                                               "cleanup.recorded", &function);
        auto *run =
            llvm::BasicBlock::Create(session.context(), name, &function);
        ir.CreateCondBr(ask, state, run);
        ir.SetInsertPoint(state);
        skipIf(ir.CreateNot(lifetimes.holdsCleanup(ir, storage, item.type)),
               "cleanup.stale");
        check(1);
        ir.CreateBr(run);
        ir.SetInsertPoint(run);
      };
      if (at)
        if (auto it = movedFields.find(*at); it != movedFields.end()) {
          auto *moved = ir.CreateAnd(
              ir.CreateLoad(ir.getInt1Ty(), it->second),
              ir.CreateNot(lifetimes.holdsCleanup(ir, storage, item.type)));
          // A local whose address is taken: a pointer write may have
          // replaced the field since, whose replaced value's cleanup then
          // consumed the record (Storage::CheckWhole). The field is skipped
          // only while the record stands, as the evaluator skips a part
          // only while it is retired.
          if (addressTaken.contains(at->first) && plan->movedField(item.type)) {
            auto *ask = llvm::BasicBlock::Create(session.context(),
                                                 "cleanup.retired", &function);
            auto *run = llvm::BasicBlock::Create(session.context(),
                                                 "cleanup.restored", &function);
            ir.CreateCondBr(moved, ask, run);
            ir.SetInsertPoint(ask);
            skipRecorded("cleanup.present");
            ir.CreateBr(run);
            ir.SetInsertPoint(run);
          } else
            skipIf(moved, "cleanup.present");
        }
      if (plan->movedWhole(item.type) || plan->movedElement(item.type) ||
          plan->movedField(item.type))
        skipRecorded("cleanup.whole");
      present(visit, item, storage, level, path, at, local);
      if (skip) {
        ir.CreateBr(skip);
        ir.SetInsertPoint(skip);
      }
    };
    destroy(destroy, recipe, storage, 0, sourcePath,
            fields ? &*fields : nullptr, true);
  }
  void drop(const MirInstruction &instruction) {
    const MirDropObligation *obligation = nullptr;
    for (const auto &event : instruction.lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop)
        obligation = input.findDropObligation(event.source);
    if (!obligation && instruction.destination)
      for (const auto &candidate : input.dropObligations)
        if (candidate.place == *instruction.destination &&
            candidate.kind == MirDropObligationKind::Binding)
          obligation = &candidate;
    if (auto *debug = session.debugInfo()) {
      const auto place =
          instruction.destination.value_or(obligation ? obligation->place : 0);
      if (const auto *source = input.findPlace(place))
        debug->endLocal(ir, *source);
    }
    const auto *recipe = instruction.replacementCleanup
                             ? &*instruction.replacementCleanup
                         : obligation ? &obligation->dropType
                                      : nullptr;
    if (!recipe || (!obligation && !instruction.destination))
      throw BackendUnsupportedError(
          "LLVM cleanup requires its exact sealed obligation/recipe");
    if (!recipe->requiresActiveCleanup &&
        (session.procedural() || !addressValue(session.mir(), recipe->type))) {
      // A passive SSA value has a checked lifetime but no runtime cleanup.
      // In particular, failure before its producer cannot materialize that
      // value merely to call an empty cleanup helper: the SSA definition
      // does not dominate such a failure edge. Retire only its live flag.
      if (obligation)
        ir.CreateStore(ir.getFalse(), live.at(obligation->id));
      // As the evaluator reads the replaced value, a whole object assigned
      // through a pointer must be alive, and reaching it charges its path.
      if (const auto *target = instruction.destination
                                   ? input.findPlace(*instruction.destination)
                                   : nullptr;
          instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
          target && !target->projections.empty() &&
          (target->projections.front().kind ==
               MirProjectionKind::RawDereference ||
           target->projections.front().kind == MirProjectionKind::RawIndex) &&
          session.procedural() && session.procedural()->isMacro())
        (void)memory.address(*instruction.destination);
      retireDestination(instruction);
      return;
    }
    auto *done =
        llvm::BasicBlock::Create(session.context(), "drop.done", &function);
    if (obligation) {
      auto *run =
          llvm::BasicBlock::Create(session.context(), "drop", &function);
      auto *active = ir.CreateLoad(ir.getInt1Ty(), live.at(obligation->id));
      ir.CreateStore(ir.getFalse(), live.at(obligation->id));
      ir.CreateCondBr(active, run, done);
      ir.SetInsertPoint(run);
    }
    if (auto *plan = session.procedural()) {
      auto *selected =
          memory.address(instruction.destination ? *instruction.destination
                                                 : obligation->place);
      auto *sourcePath = instruction.replacementCleanup
                             ? ProceduralFrame(ir, failureDestination,
                                               plan->frame(this->address))
                                   .replacementPath()
                             : ir.getInt64(0);
      destroyProcedural(instruction, *recipe, selected, sourcePath,
                        instruction.destination ? *instruction.destination
                                                : obligation->place);
      retireDestination(instruction);
      ir.CreateBr(done);
      ir.SetInsertPoint(done);
      return;
    }
    const auto &term = current->terminator;
    const bool checked = term.kind == MirTerminatorKind::Invoke &&
                         term.invokeInstruction == instruction.id;
    llvm::Value *channel = nullptr;
    if (checked)
      channel = channels.at(term.failureRecord);
    else
      channel = scratchChannel();
    auto *address = memory.address(
        instruction.destination.value_or(obligation ? obligation->place : 0));
    if (obligation &&
        obligation->kind == MirDropObligationKind::ObjectAllocation) {
      auto *allocation = load(address, recipe->type);
      store(llvm::ConstantPointerNull::get(session.layouts().pointer()),
            address, recipe->type);
      if (recipe->type.kind != SemanticType::UniqueOwner ||
          recipe->type.arguments.size() != 1)
        throw std::logic_error(
            "LLVM object allocation release lost its sealed pointee");
      objectMemory.releaseBytes(allocation);
      ir.CreateBr(done);
      ir.SetInsertPoint(done);
      return;
    }
    // Replacing a complete object ends it like any other cleanup; only a
    // possibly enclosed polymorphic view keeps the replacement restriction.
    auto *cleanup = lifetimes.cleanup(
        *recipe,
        instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
            !(instruction.destination &&
              completeObjectPlace(session.mir(),
                                  *input.findPlace(*instruction.destination))));
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
    auto *status = evaluationCall(
        cleanup->getFunctionType(), cleanup,
        {address, channel, ir.getInt1(current->activeFailure != 0)});
#else
    auto *status = ir.CreateCall(
        cleanup, {address, channel, ir.getInt1(current->activeFailure != 0)});
#endif
    if (checked) {
      auto *bad =
          llvm::BasicBlock::Create(session.context(), "drop.failed", &function);
      Failures::branchOnSuccess(ir, status, done, bad);
      ir.SetInsertPoint(bad);
      failedOperation();
    } else {
      ir.CreateBr(done);
    }
    ir.SetInsertPoint(done);
  }
  // Moving a whole object out through its rvalue receiver retires the
  // receiver's whole designator in the evaluator (Storage::RetireWhole).
  void retireWhole(const MirOperand &operand, llvm::Value *source) {
    auto *plan = session.procedural();
    const auto *place = input.findPlace(operand.place);
    if (!plan || !plan->isMacro() || !stage || !place)
      return;
    const bool receiver = place->root == MirPlaceRootKind::This &&
                          place->projections.empty() &&
                          plan->movedWhole(place->type);
    // An array element, or a part of one, moved out is retired by its
    // path, as in the evaluator: its cleanup is charged once and skipped.
    const bool element =
        procedural::elementPart(*place) && plan->movedElement(place->type);
    // A field moved out of the receiver is retired by its path, in the
    // frame that owns the receiver: the field's later cleanup, in any
    // frame, is charged once and skipped.
    const bool field = place->root == MirPlaceRootKind::This &&
                       !place->projections.empty() &&
                       std::ranges::all_of(place->projections,
                                           [](const auto &part) {
                                             return part.kind ==
                                                    MirProjectionKind::Field;
                                           }) &&
                       plan->movedField(place->type);
    // So is a member moved out of a heap object, in its allocation.
    const bool member = procedural::heapMember(input, *place) &&
                        plan->movedField(place->type);
    // And a field moved out of a local whose address is taken, which a
    // pointer write may replace (see destroy's cleanup.present).
    const bool local =
        place->root == MirPlaceRootKind::Binding &&
        !place->projections.empty() && addressTaken.contains(place->binding) &&
        std::ranges::all_of(place->projections,
                            [](const auto &part) {
                              return part.kind == MirProjectionKind::Field;
                            }) &&
        plan->movedField(place->type);
    // A member moved out through a pointer: its range is retired in the
    // object the pointer names, found by address (Storage::Vacate without a
    // token), and its later cleanup is charged once and skipped.
    const bool raw =
        procedural::rawMember(*place) && plan->movedField(place->type);
    if (raw)
      ProceduralFrame(ir, failureDestination, plan->frame(address))
          .storage(macro_abi::Storage::Vacate, current->id, stage->id, source,
                   session.layouts().get(place->type).size |
                       macro_abi::vacatedPart);
    if ((!receiver && !element && !field && !member && !local && !raw) ||
        !plan->endsWithCleanup(place->type))
      return;
    ProceduralFrame(ir, failureDestination, plan->frame(address))
        .storage(macro_abi::Storage::RetireWhole, current->id, stage->id,
                 source, session.layouts().get(place->type).size);
  }
  bool trackedWhole(const MirPlace &place) const {
    return !addressTaken.empty() && place.root == MirPlaceRootKind::Binding &&
           place.projections.empty() && addressTaken.contains(place.binding);
  }
  // The place a fresh value is produced in, if placement gives it one.
  const MirPlace *placedIn(MirValueId value) const {
    const auto *target = placement.target(value);
    return target && target->place ? input.findPlace(target->place) : nullptr;
  }
  // A fresh initialization of a tracked local begins a new object.
  void retire(const MirPlace &place, const MirInstruction &instruction) {
    ProceduralFrame(ir, failureDestination,
                    session.procedural()->frame(address))
        .root(rootWords(session, ir, memory, place))
        .storage(macro_abi::Storage::Retire, current->id, instruction.id,
                 memory.address(place.id));
  }
  void instruction(const MirInstruction &instruction, ProceduralWork *work) {
    currentWork = work;
    stage = &instruction;
    if (bodyWork && instruction.result && instruction.operands.size() == 1 &&
        instruction.operands.front().place) {
      const auto &place = *input.findPlace(instruction.operands.front().place);
      const bool borrows = procedural::forwardsPlace(instruction);
      const bool loaded =
          (instruction.kind == MirInstructionKind::Load ||
           instruction.kind == MirInstructionKind::Move ||
           instruction.kind == MirInstructionKind::CallInput) &&
          instruction.info.type.kind == SemanticType::Reference &&
          instruction.info.type.arguments.size() == 1;
      if (borrows)
        referenceValues.insert_or_assign(*instruction.result, place.type);
      else if (loaded)
        referenceValues.insert_or_assign(*instruction.result,
                                         instruction.info.type.arguments[0]);
    }
    if (instruction.tombstone)
      return;
    // An instruction holding a type constant execution cannot store fails
    // where it is reached; only its failing edge is emitted.
    //
    // A refused aggregate fails only after its operands and length are
    // charged, which ProceduralWork::after() does: here it only has a value.
    if (const auto *plan = session.procedural();
        plan && (plan->unstorable(instruction) ||
                 plan->refusesAggregate(instruction))) {
      auto *refusal = plan->refusesAggregate(instruction) && work
                          ? placeholder(instruction)
                          : refusedValue(instruction);
      if (instruction.result && refusal)
        values.at(*instruction.result) = refusal;
      return;
    }
    // A fresh object produced directly in a tracked local begins the local's
    // new lifetime before its producer runs, since the producer (a callee
    // constructing its result there) can form addresses into it. So does
    // the first element of a fresh aggregate built in the local's storage.
    if (auto start = lifetimeStart.find(instruction.id);
        start != lifetimeStart.end() &&
        lifetimeBegun.insert(start->second).second)
      retire(*placedIn(start->second), instruction);
    const auto published = recordPublication(instruction);
    llvm::Value *publishedAddress =
        published.matched() ? publicationAddress(*published.initializer)
                            : nullptr;
    llvm::Value *result = nullptr;
    const auto *hosted = input.kind == MirBodyKind::HostedStartup
                             ? hostedArgumentOperation(session.mir(), input,
                                                       *current, instruction)
                             : nullptr;
    switch (instruction.kind) {
    case MirInstructionKind::Compute: {
      if (instruction.programConstantSubstitution &&
          instruction.operation == MirOperation::Literal &&
          !instruction.literal) {
        const auto found = std::find_if(
            input.programConstantSubstitutions.begin(),
            input.programConstantSubstitutions.end(), [&](const auto &value) {
              return value.hirValue == instruction.hirValue;
            });
        if (found == input.programConstantSubstitutions.end() ||
            !instruction.result)
          throw std::logic_error(
              "LLVM constant publication lost its verified inventory");
        auto *constant =
            scalars.constant(found->constant, instruction.info.type);
        if (addressValue(session.mir(), instruction.info.type)) {
          result = destination(*instruction.result);
          ir.CreateStore(constant, result);
        } else {
          result = constant;
        }
        break;
      }
      if (instruction.operation == MirOperation::NativeCallback) {
        if (!nativeCCallbackStageContract(
                session.mir(), session.program().target(), input, instruction))
          throw std::logic_error(
              "LLVM callback lost its exact conversion stage");
        result = nativeCCallbackAddress(session, ir,
                                        *instruction.nativeCallbackAdapter);
        break;
      }
      if (hosted) {
        auto *source = operand(instruction.operands.at(0));
        if (hosted->kind ==
            MirHostedStartupOperationKind::ConvertArgumentCount) {
          guard(hostedCountOutOfRange(ir, source),
                {DefinedFailureCode::NumericConversionOutOfRange,
                 DefinedFailureDetail::HostedArgumentCount});
          result = ir.CreateTrunc(source, ir.getInt32Ty());
        } else if (hosted->kind ==
                   MirHostedStartupOperationKind::ReadArgumentView) {
          result = hostedArgumentView(session, ir, nativeArguments, source);
        } else {
          throw std::logic_error(
              "LLVM hosted compute has the wrong sealed role");
        }
        break;
      }
      if (instruction.operation == MirOperation::FunctionItem) {
        result = ir.getInt8(0);
        break;
      }
      if (instruction.operation == MirOperation::Closure) {
        result = constructClosure(instruction);
        break;
      }
      if (instruction.operation == MirOperation::PayloadConstruct ||
          (instruction.operation == MirOperation::EnumConstant &&
           session.mir().findPayloadEnum(instruction.info.type))) {
        const auto &type = instruction.info.type;
        const auto &layout = session.layouts().payload(type);
        const auto variant = instruction.enumVariant.value();
        result = destination(*instruction.result);
        ir.CreateStore(ir.getInt32(PayloadLayout::inactive),
                       payloadTagAddress(ir, layout, result));
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index) {
          const auto &source = instruction.operands[index];
          if (source.kind == MirOperandKind::Value)
            if (const auto *target = placement.target(source.value);
                target && target->aggregate == *instruction.result &&
                target->variant == variant && target->element == index)
              continue;
          store(operand(instruction.operands[index]),
                payloadFieldAddress(ir, layout, result, variant, index),
                instruction.operands[index].type);
        }
        ir.CreateStore(ir.getInt32(variant),
                       payloadTagAddress(ir, layout, result));
        break;
      }
      if (instruction.operation == MirOperation::PayloadExtract &&
          isFreshHierarchyTransferProducer(instruction) &&
          needsHierarchyTransfer(session.mir(), instruction.info.type)) {
        // A hierarchy field moved out of its alternative is relocated into
        // the fresh local its planned publication names.
        result = freshTransfer(instruction);
        break;
      }
      if (instruction.operation == MirOperation::PayloadExtract) {
        const auto type = mirInstructionEnumType(instruction);
        const auto &layout = session.layouts().payload(type);
        const auto &source = instruction.operands.at(0);
        const auto &fieldType = session.mir()
                                    .findPayloadEnum(type)
                                    ->variants.at(*instruction.enumVariant)
                                    .payloadTypes.at(*instruction.payloadIndex);
        auto *enumAddress =
            source.place ? memory.address(source.place) : operand(source);
        auto *field = payloadFieldAddress(ir, layout, enumAddress,
                                          instruction.enumVariant.value(),
                                          instruction.payloadIndex.value());
        // The evaluator reads the whole enum, then the extracted field.
        if (work) {
          if (source.place)
            work->chargeRead(*input.findPlace(source.place), enumAddress,
                             input.findPlace(source.place)->type);
          work->chargeIndirectRead(field, fieldType);
        }
        const auto kind = instruction.payloadExtractionKind.value();
        if (work && kind == PayloadExtractionKind::BorrowValue)
          work->borrowPayload(enumAddress, session.layouts().get(type).size);
        result = kind == PayloadExtractionKind::BorrowValue
                     ? field
                     : load(field, fieldType);
        if (kind == PayloadExtractionKind::MoveValue &&
            !addressValue(session.mir(), instruction.info.type) &&
            lifetimes.needsMoveState(instruction.info.type))
          throw BackendUnsupportedError(
              "a payload moved out that keeps its source's state");
        if (kind == PayloadExtractionKind::MoveValue &&
            addressValue(session.mir(), instruction.info.type)) {
          auto *target = destination(*instruction.result);
          store(result, target, instruction.info.type);
          result = target;
          lifetimes.moved(ir, field, instruction.info.type);
        }
        break;
      }
      if (instruction.destination && instruction.operands.size() == 1 &&
          instruction.operation >= MirOperation::AddAssign &&
          instruction.operation <= MirOperation::ShiftRightAssign) {
        const auto &place = *input.findPlace(*instruction.destination);
        auto *address = memory.address(place.id);
        const std::array inputs{load(address, place.type),
                                operand(instruction.operands.front())};
        result = scalars.mutate(instruction, place.type, inputs);
        store(result, address, place.type);
        break;
      }
      if ((instruction.operation == MirOperation::Equal ||
           instruction.operation == MirOperation::NotEqual) &&
          instruction.operands.at(0).type.kind == SemanticType::StringView) {
        result = equalText(session, ir, operand(instruction.operands[0]),
                           operand(instruction.operands[1]));
        if (instruction.operation == MirOperation::NotEqual)
          result = ir.CreateNot(result);
        break;
      }
      if (auto *plan = session.procedural();
          plan && instruction.operation == MirOperation::Convert &&
          instruction.info.type.kind == SemanticType::RawPointer) {
        auto &element = instruction.info.type.arguments.at(0);
        ProceduralFrame frame(ir, failureDestination, plan->frame(address));
        auto *pointer = operand(instruction.operands.at(0));
        uint64_t layout = 0, designation = element.kind;
        if (element != SemanticType::Void) {
          auto fact = plan->layout(element);
          layout = fact.object.size | (uint64_t(fact.object.alignment) << 32);
          if (fact.observation > UINT32_MAX || fact.object.size > UINT32_MAX ||
              fact.object.alignment > UINT32_MAX)
            throw BackendUnsupportedError(
                "procedural scalar layout exceeds packet");
          designation =
              plan->regionKey(element) | (uint64_t(fact.observation) << 32);
        }
        llvm::Value *args[] = {
            ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::Type)),
            ir.CreatePtrToInt(pointer, ir.getInt64Ty()),
            ir.getInt64(designation)};
        result = ir.CreateIntToPtr(frame.service(0, args, ir.getInt64(layout),
                                                 nullptr, current->id,
                                                 instruction.id),
                                   ir.getPtrTy());
        break;
      }
      if (instruction.operation == MirOperation::AddressOf) {
        const auto *source = input.findPlace(instruction.operands.at(0).place);
        if (auto *plan = session.procedural();
            plan && procedural::registersStorage(input, instruction) &&
            source && procedural::addressedArray(input, *source)) {
          // Do not form an unchecked native GEP. An address can name a
          // logical endpoint, while only a live element may be accessed.
          const auto &index = source->projections.back();
          const auto *basePlace = procedural::addressedArray(input, *source);
          if (!basePlace)
            throw std::logic_error("unverified array address");
          const auto &array = *basePlace;
          auto *offset = index.index ? values.at(index.index)
                                     : ir.getInt64(*index.constantIndex);
          const bool isSigned =
              index.index &&
              constantIntegerDomain(input.findValue(index.index)->info.type)
                  ->signedValue;
          auto frame =
              ProceduralFrame(ir, failureDestination, plan->frame(address));
          // An array in a pointer's referent is rooted where the referent
          // is (Storage::Derive).
          const bool derived = procedural::derivedAddress(*source);
          auto *base =
              (derived ? frame
                       : frame.root(
                             addressRootWords(session, ir, memory, array)))
                  .storage(derived ? macro_abi::Storage::Derive
                           : source->root == MirPlaceRootKind::Symbol
                               ? macro_abi::Storage::Static
                               : macro_abi::Storage::Local,
                           current->id, instruction.id,
                           memory.address(array.id),
                           plan->elementKey(source->type));
          const auto width = session.layouts().get(source->type).size;
          if (array.type.arrayLength > UINT32_MAX ||
              width > macro_abi::maxElementWidth || !width)
            throw BackendUnsupportedError(
                "unsupported procedural fixed array extent");
          llvm::Value *args[] = {
              ir.getInt64(
                  static_cast<uint64_t>(macro_abi::Storage::ArrayElement)),
              ir.CreatePtrToInt(base, ir.getInt64Ty()),
              ir.CreateIntCast(offset, ir.getInt64Ty(), isSigned)};
          auto shape =
              macro_abi::arrayShape(array.type.arrayLength, width, isSigned);
          auto *token = frame.service(0, args, ir.getInt64(shape), nullptr,
                                      current->id, instruction.id);
          frame.debit(current->id, instruction.id, 1, macro_abi::AddressBudget);
          result = ir.CreateIntToPtr(token, ir.getPtrTy());
          break;
        }
        result = memory.selected(instruction.operands.at(0));
        if (session.procedural() &&
            !procedural::registersStorage(input, instruction))
          break;
        if (auto *plan = session.procedural()) {
          const auto &place =
              *input.findPlace(instruction.operands.at(0).place);
          // A part of a pointer's referent is rooted where the referent is
          // (Storage::Derive); the referent itself is the pointer.
          const bool derived = procedural::derivedAddress(place);
          if (derived && place.projections.size() == 1)
            break;
          ProceduralFrame frame(ir, failureDestination, plan->frame(address));
          if (!derived)
            frame.root(addressRootWords(session, ir, memory, place));
          result =
              frame
                  .storage(
                      derived ? macro_abi::Storage::Derive
                      : place.root == MirPlaceRootKind::Symbol
                          ? macro_abi::Storage::Static
                          : macro_abi::Storage::Local,
                      current->id, instruction.id, result,
                      // The host tells an element or field from the whole
                      // object: statically from the place's own projections,
                      // and through a reference from that reference's path.
                      plan->elementKey(instruction.info.type.arguments.at(0)) |
                          uint64_t(
                              session.layouts()
                                  .get(instruction.info.type.arguments.at(0))
                                  .size)
                              << 32 |
                          uint64_t(procedural::designatesSubobject(
                              input, instruction.operands.at(0)))
                              << 63 |
                          procedural::formedDesignator);
        }
        break;
      }
      if (instruction.operation == MirOperation::PointerAdd ||
          instruction.operation == MirOperation::PointerSubtract ||
          instruction.operation == MirOperation::PointerDifference) {
        auto *left = operand(instruction.operands.at(0));
        auto *right = operand(instruction.operands.at(1));
        const bool reversed =
            instruction.operation == MirOperation::PointerAdd &&
            instruction.operands[1].type.kind == SemanticType::RawPointer;
        const auto &type = instruction.operands[reversed ? 1 : 0].type;
        if (reversed)
          std::swap(left, right);
        if (instruction.operation == MirOperation::PointerDifference) {
          if (auto *plan = session.procedural()) {
            llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(
                                       macro_abi::Storage::Difference)),
                                   ir.CreatePtrToInt(left, ir.getInt64Ty()),
                                   ir.CreatePtrToInt(right, ir.getInt64Ty())};
            result =
                ProceduralFrame(ir, failureDestination, plan->frame(address))
                    .service(0, args, nullptr, nullptr, current->id,
                             instruction.id);
          } else
            result = memory.difference(left, right, type.arguments.at(0));
        } else {
          const auto domain = constantIntegerDomain(
              instruction.operands[reversed ? 0 : 1].type);
          if (auto *plan = session.procedural()) {
            const bool negative =
                instruction.operation == MirOperation::PointerSubtract;
            auto *offset =
                ir.CreateIntCast(right, ir.getInt64Ty(), domain->signedValue);
            llvm::Value *args[] = {
                ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::Advance)),
                ir.CreatePtrToInt(left, ir.getInt64Ty()), offset};
            auto *next =
                ProceduralFrame(ir, failureDestination, plan->frame(address))
                    .service(0, args,
                             ir.getInt64(negative + 2 * domain->signedValue),
                             nullptr, current->id, instruction.id);
            result = ir.CreateIntToPtr(next, ir.getPtrTy());
            break;
          }
          result = memory.advance(
              left, type.arguments.at(0), right, domain && domain->signedValue,
              instruction.operation == MirOperation::PointerSubtract);
        }
        break;
      }
      if ((instruction.operation == MirOperation::Equal ||
           instruction.operation == MirOperation::NotEqual) &&
          // An object's SSA value is its address, which is not its identity.
          !addressValue(session.mir(), instruction.operands.at(0).type) &&
          session.layouts()
              .get(instruction.operands.at(0).type)
              .value->isPointerTy()) {
        auto *left = operand(instruction.operands[0]);
        auto *right = operand(instruction.operands[1]);
        if (auto *plan = session.procedural();
            plan &&
            instruction.operands[0].type.kind == SemanticType::RawPointer &&
            instruction.operands[1].type.kind == SemanticType::RawPointer) {
          // The host answers: two designators of one element are equal
          // although formed in different generations of its object.
          llvm::Value *args[] = {
              ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::Compare)),
              ir.CreatePtrToInt(left, ir.getInt64Ty()),
              ir.CreatePtrToInt(right, ir.getInt64Ty())};
          auto *same =
              ProceduralFrame(ir, failureDestination, plan->frame(address))
                  .service(0, args, nullptr, nullptr, current->id,
                           instruction.id);
          result = instruction.operation == MirOperation::Equal
                       ? ir.CreateICmpNE(same, ir.getInt64(0))
                       : ir.CreateICmpEQ(same, ir.getInt64(0));
          break;
        }
        result = instruction.operation == MirOperation::Equal
                     ? ir.CreateICmpEQ(left, right)
                     : ir.CreateICmpNE(left, right);
        break;
      }
      if (instruction.operation == MirOperation::Aggregate) {
        const auto &type = instruction.info.type;
        if (type.kind != SemanticType::Array)
          throw BackendUnsupportedError(
              "LLVM aggregate requires a fixed array");
        if (addressValue(session.mir(), type)) {
          result = destination(*instruction.result);
          for (std::size_t index = 0; index < instruction.operands.size();
               ++index) {
            const auto &source = instruction.operands[index];
            // Fresh elements already occupy this slot. Do not even load them
            // into an SSA aggregate: their constructor observed this address.
            if (source.kind == MirOperandKind::Value &&
                placement.target(source.value)) {
              const auto &target = *placement.target(source.value);
              if (target.aggregate == *instruction.result &&
                  target.element == index)
                continue;
            }
            auto *slot =
                ir.CreateGEP(session.layouts().get(type).storage, result,
                             {ir.getInt64(0), ir.getInt64(index)});
            // An element copied from a checked object is a generated copy
            // that installs the element's own dispatch state.
            if (const auto *value = source.kind == MirOperandKind::Value
                                        ? input.findValue(source.value)
                                        : nullptr;
                value && value->info.category == ValueCategory::Place &&
                needsHierarchyTransfer(session.mir(), type.arguments.at(0))) {
              copyHierarchy(slot, operand(source), type.arguments.at(0));
              continue;
            }
            store(aggregateElement(source, type.arguments.at(0)), slot,
                  type.arguments.at(0));
          }
          break;
        }
        result =
            llvm::Constant::getNullValue(session.layouts().get(type).value);
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index) {
          auto *element = aggregateElement(instruction.operands[index],
                                           type.arguments.at(0));
          if (type.arguments.at(0) == SemanticType::Bool)
            element = ir.CreateZExt(element, ir.getInt8Ty());
          if (type.arguments.at(0).kind == SemanticType::Class)
            element = ir.CreateLoad(
                session.layouts().get(type.arguments.at(0)).storage, element);
          result = ir.CreateInsertValue(result, element,
                                        static_cast<unsigned>(index));
        }
        break;
      }
      if (instruction.operation == MirOperation::Index) {
        const auto &source = instruction.operands.at(0);
        auto *container = operand(source);
        const auto &offset = instruction.operands.at(1);
        auto domain = constantIntegerDomain(offset.type);
        auto *index = ir.CreateIntCast(operand(offset), ir.getInt64Ty(),
                                       domain && domain->signedValue);
        auto *address =
            source.type.kind == SemanticType::RawPointer
                ? memory.advance(container, source.type.arguments.at(0), index,
                                 true, false)
                : memory.index(memory.arrayValue(container, source.type),
                               source.type, index, true);
        result = load(address, instruction.info.type);
        break;
      }
      std::vector<llvm::Value *> inputs;
      for (const auto &value : instruction.operands)
        inputs.push_back(operand(value));
      result = scalars.compute(instruction, inputs);
      break;
    }
    case MirInstructionKind::Load:
    case MirInstructionKind::Move:
      if (const auto *slot = materializedTemporary(instruction)) {
        // MIR names a branch-produced object in its hidden temporary through
        // this Move or Load: the value is that object in place, not a copy, and
        // the temporary keeps its live state and cleanup.
        result = memory.address(slot->id);
        break;
      }
      // Only a planned producer transfers; another place-category Load of
      // hierarchy storage observes its address for a reference consumer.
      if (isFreshHierarchyTransferProducer(instruction) &&
          needsHierarchyTransfer(session.mir(), instruction.info.type) &&
          (instruction.info.category != ValueCategory::Place ||
           placement.fresh(*instruction.result))) {
        result = freshTransfer(instruction);
        break;
      }
      if (instruction.kind == MirInstructionKind::Load &&
          instruction.info.category == ValueCategory::Place &&
          addressValue(session.mir(), instruction.info.type)) {
        // A place observation preserves identity; only value materialization
        // may copy/transfer its representation into another storage slot.
        result = memory.selected(instruction.operands.at(0));
        // The evaluator reads the place here (readPlace), importing what a
        // constant's copy holds.
        if (bodyWork && instruction.operands.at(0).place)
          bodyWork->chargeRead(
              *input.findPlace(instruction.operands.at(0).place), result,
              instruction.info.type);
        break;
      }
      [[fallthrough]];
    case MirInstructionKind::CallInput:
      if (hosted) {
        if (hosted->kind !=
                MirHostedStartupOperationKind::ValidateArgumentCount ||
            !nativeArgumentCount ||
            !nativeArgumentCount->getType()->isIntegerTy(32))
          throw std::logic_error(
              "LLVM hosted count has no native C Int32 argument");
        result = ir.CreateSExt(nativeArgumentCount, ir.getInt64Ty());
        guard(ir.CreateICmpSLT(result, ir.getInt64(0)),
              {DefinedFailureCode::HostedRuntimeContractFailure,
               DefinedFailureDetail::NegativeArgumentCount});
        break;
      }
      // A by-value argument copied from a checked place is a generated copy
      // into its prepared slot, never a byte transport of dispatch state.
      if (instruction.kind == MirInstructionKind::CallInput &&
          instruction.callInputKind == HirCallInputKind::CopyValue &&
          instruction.destination && instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Copy &&
          instruction.operands.front().place &&
          needsHierarchyTransfer(session.mir(), instruction.info.type)) {
        auto *destination = memory.address(*instruction.destination);
        copyHierarchy(destination,
                      memory.address(instruction.operands.front().place),
                      instruction.info.type);
        result = destination;
        break;
      }
      {
        // A Move into a destination publishes the moved object there, and
        // that object is the Move's value: one live object, not a copy.
        llvm::Value *moveDestination =
            instruction.kind == MirInstructionKind::Move &&
                    instruction.destination && !publishedAddress &&
                    addressValue(session.mir(), instruction.info.type)
                ? memory.address(*instruction.destination)
                : nullptr;
        result = operand(instruction.operands.at(0),
                         moveDestination ? moveDestination : publishedAddress);
      }
      if (observedParameter(instruction)) {
        auto *copy = publishedAddress ? publishedAddress
                                      : memory.temporary(instruction.info.type);
        store(result, copy, instruction.info.type);
        result = copy;
      }
      if (instruction.kind == MirInstructionKind::CallInput &&
          instruction.info.type == SemanticType::CString &&
          instruction.operands[0].type == SemanticType::StringView) {
        if (!wholeCStringLiteral(input, instruction.operands[0]))
          throw BackendUnsupportedError(
              "LLVM C-string call input requires exact complete source-literal "
              "provenance");
        result = ir.CreateExtractValue(result, 0);
      }
      if (instruction.kind == MirInstructionKind::Move &&
          instruction.destination) {
        const auto &place = *input.findPlace(*instruction.destination);
        auto *destination = memory.address(place.id);
        if (result != destination)
          store(result, destination, place.type);
        if (addressValue(session.mir(), place.type))
          result = destination;
      }
      if (instruction.kind == MirInstructionKind::CallInput &&
          instruction.destination) {
        const auto &place = *input.findPlace(*instruction.destination);
        auto *destination = memory.address(place.id);
        // Publish before activating the prepared parameter's drop obligation:
        // a later argument can fail before ownership reaches the callee.
        if (result != destination)
          store(result, destination, place.type);
        if (addressValue(session.mir(), place.type))
          result = destination;
      }
      break;
    case MirInstructionKind::Initialize:
    case MirInstructionKind::Assign: {
      const auto &place = *input.findPlace(*instruction.destination);
      if (instruction.kind == MirInstructionKind::Initialize &&
          trackedWhole(place) &&
          !(instruction.operands.size() == 1 &&
            instruction.operands[0].kind == MirOperandKind::Value &&
            placedIn(instruction.operands[0].value) == &place))
        retire(place, instruction);
      if (instruction.kind == MirInstructionKind::Assign &&
          instruction.operation == MirOperation::Assign &&
          instruction.operands.size() == 1 &&
          addressValue(session.mir(), place.type) &&
          needsHierarchyTransfer(session.mir(), place.type)) {
        // The paired cleanup, if any, ended the previous object. A replacing
        // value relocates with its cleanup state; an observed checked view is
        // copied by logical fields. Either installs the destination's state.
        const auto &source = instruction.operands.front();
        const auto *value = source.kind == MirOperandKind::Value
                                ? input.findValue(source.value)
                                : nullptr;
        if (!value)
          throw BackendUnsupportedError(
              "LLVM hierarchy replacement requires a value or checked view");
        if (work)
          work->beforeDestination();
        auto *target = memory.address(place.id);
        if (value->info.category == ValueCategory::Place)
          lifetimes.generatedCopy(ir, target, operand(source), place.type);
        else
          ir.CreateCall(lifetimes.generatedRelocation(place.type),
                        {target, operand(source)});
        break;
      }
      if (instruction.operands.empty()) {
        if (owner &&
            isMirDeclarationOnlyFieldInitialization(*owner, input, instruction))
          break; // Storage declaration only; the constructor owns its write.
        if (input.kind != MirBodyKind::Module ||
            !globals.contains(place.symbol))
          throw std::logic_error(
              "LLVM data initialization lost its sealed global");
        break;
      }
      // A branch result lives in its own slot until this publication.
      // Relocate the complete object and let the verified Reparent event
      // hand the sole cleanup obligation to the local.
      if (publishesHierarchyTemporary(input, instruction) &&
          needsHierarchyTransfer(session.program().mir(), place.type)) {
        ir.CreateCall(
            lifetimes.generatedRelocation(place.type),
            {memory.address(place.id), operand(instruction.operands.front())});
        break;
      }
      // A copied closure holding hierarchy storage is copied capture by
      // capture into the fresh local; owned hierarchy captures install their
      // own dispatch state through the generated logical-field copy.
      if (instruction.kind == MirInstructionKind::Initialize &&
          place.type.kind == SemanticType::Lambda &&
          instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Value &&
          needsHierarchyTransfer(session.mir(), place.type))
        if (const auto *copied =
                closureCopyLoad(instruction.operands.front())) {
          copyClosure(memory.address(place.id),
                      memory.address(copied->operands.front().place),
                      place.type);
          break;
        }
      if (instruction.kind == MirInstructionKind::Initialize &&
          place.type.kind == SemanticType::Reference &&
          place.type.arguments.at(0).kind == SemanticType::Class) {
        // The loan still protects its original object. Only this reference
        // slot publishes the selected destination view; later uses load an
        // already-adjusted address and must not repeat this conversion.
        auto presentation = instruction.operands.at(0);
        presentation.type = place.type;
        result = memory.selected(presentation);
        // The evaluator reads the bound object whole (operand()).
        if (const auto &bound = instruction.operands.at(0); bodyWork) {
          if (bound.place && bound.kind != MirOperandKind::Address)
            bodyWork->chargeRead(*input.findPlace(bound.place), result,
                                 input.findPlace(bound.place)->type);
          else if (bound.kind == MirOperandKind::Loan)
            bodyWork->chargeIndirectRead(result, place.type.arguments.at(0));
          else
            chargeReferenceValue(bound);
        }
      } else {
        result = operand(instruction.operands.at(0));
      }
      if (instruction.kind == MirInstructionKind::Assign &&
          instruction.operation >= MirOperation::AddAssign &&
          instruction.operation <= MirOperation::ShiftRightAssign) {
        const std::array inputs{load(memory.address(place.id), place.type),
                                result};
        result = scalars.mutate(instruction, place.type, inputs);
      }
      if (instruction.kind == MirInstructionKind::Initialize &&
          instruction.operands[0].kind == MirOperandKind::Value &&
          placement.target(instruction.operands[0].value)) {
        const auto &target = *placement.target(instruction.operands[0].value);
        if (target.place == place.id)
          break;
      }
      if (place.type.kind != SemanticType::Reference)
        result = scalars.convert(result, instruction.operands[0].type,
                                 place.type, false);
      if (work)
        work->beforeDestination();
      auto *target = memory.address(place.id);
      if (work) {
        work->beforeStore();
        if (instruction.kind == MirInstructionKind::Assign)
          work->ownerWrite(target, result, place.type);
      }
      store(result, target, place.type);
      if (auto *plan = session.procedural();
          plan && plan->isMacro() &&
          instruction.kind == MirInstructionKind::Assign &&
          place.root == MirPlaceRootKind::Binding &&
          place.projections.empty() && addressTaken.contains(place.binding))
        ProceduralFrame(ir, failureDestination, plan->frame(address))
            .root(rootWords(session, ir, memory, place))
            .storage(macro_abi::Storage::ResetValue, current->id,
                     instruction.id, target, plan->elementKey(place.type));
      break;
    }
    case MirInstructionKind::AllocateObject:
      store(allocateOwned(instruction),
            memory.address(*instruction.destination), instruction.info.type);
      break;
    case MirInstructionKind::InitializeBase: {
      if (!constructor || !instruction.destination)
        throw BackendUnsupportedError(
            "LLVM base initialization requires its exact selected constructor "
            "and destination");
      auto *target = memory.address(*instruction.destination);
      if (instruction.constructorTarget) {
        lifetimes.active(ir, target, instruction.info.type, false);
        static_cast<void>(call(instruction, target));
      } else {
        lifetimes.generatedEmpty(ir, target, input, instruction, constructor);
      }
      // call() leaves IR on the existing normal continuation. A failed base
      // retains its own phase and cannot install any derived dispatch state.
      if (constructor->dispatchState &&
          constructor->dispatchState->afterBaseInitialization == instruction.id)
        dispatch.installPhase(ir, thisAddress,
                              constructor->dispatchState->activeClass);
      break;
    }
    case MirInstructionKind::Construct: {
      if (refused(instruction)) {
        result = refusedValue(instruction);
        break;
      }
      if (isFreshHierarchyTransferProducer(instruction) &&
          needsHierarchyTransfer(session.mir(), instruction.info.type)) {
        result = freshTransfer(instruction);
        break;
      }
      auto *target = destination(*instruction.result);
      if (instruction.info.type.kind == SemanticType::Class &&
          uninitializedStorageRepresentation(
              session.mir(),
              session.layouts().instance(instruction.info.type))) {
        const auto &object = session.layouts().instance(instruction.info.type);
        if (instruction.constructorTarget || !instruction.operands.empty() ||
            instruction.constructorKind != ConstructorKind::Ordinary ||
            object.defaultConstructor != SpecialMemberStatus::Generated ||
            object.generatedDefaultRequiresSchedule)
          throw BackendUnsupportedError(
              "LLVM vacant storage requires exact generated reservation");
        result = target;
        break; // No payload lifetime, zeroing, state byte or cleanup is begun.
      }
      lifetimes.active(ir, target, instruction.info.type, false);
      if (instruction.constructorTarget) {
        result = call(instruction, target);
      } else if (mir_detail::passiveUnionFieldConstruction(session.mir(),
                                                           instruction)) {
        const auto &object = session.layouts().instance(instruction.info.type);
        const auto index = session.layouts().fieldIndex(
            object.type, object.declaredFields.front().symbol);
        // The sealed union projection retains the same address at offset zero.
        // Initialize only the selected field, including its typed copy width.
        const auto &field = object.declaredFields.at(index);
        store(operand(instruction.operands.front()), target, field.type);
        lifetimes.active(ir, target, object.type, true);
        result = target;
      } else if (instruction.constructorKind == ConstructorKind::Ordinary &&
                 instruction.operands.empty() &&
                 instruction.info.type.kind == SemanticType::Class) {
        if (needsHierarchyTransfer(session.mir(), instruction.info.type)) {
          lifetimes.generatedEmpty(ir, target, input, instruction);
        } else {
          const auto &object =
              session.layouts().instance(instruction.info.type);
          if (object.defaultConstructor != SpecialMemberStatus::Generated ||
              object.generatedDefaultRequiresSchedule ||
              (!object.declaredFields.empty() && !object.unionLayout) ||
              !object.bases.empty())
            throw BackendUnsupportedError(
                "LLVM targetless default construction requires an exact empty "
                "generated object");
          ir.CreateStore(llvm::Constant::getNullValue(
                             session.layouts().get(object.type).storage),
                         target);
          lifetimes.active(ir, target, object.type, true);
        }
        result = target;
      } else if (instruction.info.type.kind == SemanticType::Class &&
                 instruction.operands.size() == 1 &&
                 instruction.constructorKind != ConstructorKind::Ordinary) {
        auto *source = operand(instruction.operands[0]);
        store(source, target, instruction.info.type);
        if (instruction.constructorKind == ConstructorKind::Move)
          lifetimes.moved(ir, source, instruction.info.type);
        result = target;
      } else {
        throw BackendUnsupportedError("LLVM construction requires a selected "
                                      "constructor or generated transfer");
      }
      break;
    }
    case MirInstructionKind::Drop:
    case MirInstructionKind::CleanupBeforeAssign:
      drop(instruction);
      break;
    case MirInstructionKind::Call:
    case MirInstructionKind::CallBody:
      result = call(instruction);
      break;
    case MirInstructionKind::Borrow: {
      // The evaluator reads the borrowed place whole as it evaluates the
      // operand (operand()), before forming the loan. A provenance-only
      // borrow (procedural::provenanceOnly) reads nothing.
      // Only when it charges is the place's address formed here: forming
      // it resolves its pointers, which the loan below does again.
      if (const auto &borrowed = instruction.operands.at(0);
          bodyWork && borrowed.place &&
          (borrowed.kind == MirOperandKind::BorrowRead ||
           borrowed.kind == MirOperandKind::BorrowWrite ||
           borrowed.kind == MirOperandKind::Loan)) {
        if (const auto &read = *input.findPlace(borrowed.place);
            bodyWork->chargesRead(read, read.type))
          bodyWork->chargeIndirectRead(memory.address(borrowed.place),
                                       read.type);
      } else if (const auto &referent =
                     borrowed.type.kind == SemanticType::Reference &&
                             borrowed.type.arguments.size() == 1
                         ? borrowed.type.arguments.front()
                         : borrowed.type;
                 bodyWork && borrowed.kind == MirOperandKind::Loan &&
                 !procedural::provenanceOnly(instruction, borrowed) &&
                 bodyWork->chargesReads(referent))
        bodyWork->chargeIndirectRead(memory.selected(borrowed), referent);
      const auto &loan = *input.findLoan(*instruction.loan);
      const auto publication = fieldPublication(loan);
      if (publication.matched() &&
          publication.kind == StoredFieldPublicationKind::ProvenanceOnly)
        break;
      if (const auto &selection = loan.referenceSelection) {
        result = values.at(selection->value);
        if (!result)
          throw std::logic_error(
              "LLVM payload reference lost its dominating selected address");
      } else if (const auto &borrowed = instruction.operands.at(0);
                 !instruction.result && !publication.matched() &&
                 borrowed.kind == MirOperandKind::Loan && borrowed.place == 0 &&
                 !loanAddressRead(loan.id)) {
        // The operand names a loan, not a place, so selecting it performs no
        // checked address work, and nothing in this body reads the produced
        // loan's address: it only states the provenance of a value this body
        // passes on, such as a returned view or a payload holding one. There
        // is no runtime address to publish.
        break;
      } else {
        // A procedural loan whose only reader is its slot may hold the null
        // marker: an index the borrow's MIR does not record (the evaluator
        // forms the loan without locating its source) diverts, and the
        // slot's first load fails (Places::loan). An address that also
        // flows into a value or a stored field fails where it is formed.
        FormingLoan forming;
        auto *previous = std::exchange(
            formingLoan, session.procedural() && !instruction.result &&
                                 !publication.matched()
                             ? &forming
                             : nullptr);
        if (const auto *referent =
                carrierBorrowSource(input, borrowed, loan)) {
          forming.carrier = true;
          result = memory.address(referent->id);
        } else
          result = memory.selected(instruction.operands.at(0));
        formingLoan = previous;
        if (!forming.outside.empty()) {
          auto *inside = ir.GetInsertBlock();
          auto *formed = llvm::BasicBlock::Create(session.context(),
                                                  "loan.formed", &function);
          ir.CreateBr(formed);
          for (auto *outside : forming.outside) {
            ir.SetInsertPoint(outside);
            ir.CreateBr(formed);
          }
          ir.SetInsertPoint(formed);
          auto *joined = ir.CreatePHI(result->getType(),
                                      unsigned(forming.outside.size() + 1));
          joined->addIncoming(result, inside);
          auto *marker = llvm::ConstantPointerNull::get(
              llvm::cast<llvm::PointerType>(result->getType()));
          for (auto *outside : forming.outside)
            joined->addIncoming(marker, outside);
          result = joined;
          if (!memory.isMarkable(*instruction.loan))
            throw std::logic_error(
                "LLVM procedural loan marker on an untested slot");
        }
      }
      memory.publish(*instruction.loan, result);
      publishStoredField(loan, result);
      break;
    }
    case MirInstructionKind::Lifecycle:
    case MirInstructionKind::EndBorrow:
    case MirInstructionKind::ActivateBorrow:
    case MirInstructionKind::ParkRangeCursor:
    case MirInstructionKind::RestoreRangeCursor:
      break; // Scalar permission/availability transitions have no runtime
             // state.
    case MirInstructionKind::BeginThreadLocals:
      ir.CreateCall(
          declareRuntimeService(session, RuntimeService::BeginThreadLocals));
      break;
    case MirInstructionKind::EnsureThreadLocal: {
      const auto *storage =
          session.mir().findThreadLocalStorage(instruction.threadLocalStorage);
      if (storage && storage->dataInitializer)
        break;
      const auto &term = current->terminator;
      if (term.kind != MirTerminatorKind::Invoke ||
          term.invokeInstruction != instruction.id)
        throw std::logic_error("LLVM dynamic TLS access lost its Invoke");
      threadLocals.ensure(
          ir, instruction.threadLocalStorage, channels.at(term.failureRecord),
          [&](llvm::Value *condition, DefinedFailureOutcome outcome) {
            guard(condition, outcome);
          },
          [&] { failedOperation(); });
      break;
    }
    case MirInstructionKind::DrainThreadLocals: {
      const auto &term = current->terminator;
      if (term.kind == MirTerminatorKind::Invoke &&
          term.invokeInstruction == instruction.id) {
        auto *channel = channels.at(term.failureRecord);
        auto *status = ir.CreateCall(
            declareRuntimeService(session,
                                  RuntimeService::DrainThreadLocalsChecked),
            {failures.record(ir, channel),
             failures.originAddress(ir, channel)});
        auto *done = llvm::BasicBlock::Create(session.context(),
                                              "tls.drain.done", &function);
        auto *bad = llvm::BasicBlock::Create(session.context(),
                                             "tls.drain.failed", &function);
        Failures::branchOnSuccess(ir, ir.CreateICmpNE(status, ir.getInt32(0)),
                                  done, bad);
        ir.SetInsertPoint(bad);
        failedOperation();
        ir.SetInsertPoint(done);
        break;
      }
      auto *null = llvm::ConstantPointerNull::get(session.layouts().pointer());
      auto *channel = current->activeFailure
                          ? channels.at(current->activeFailure)
                          : nullptr;
      ir.CreateCall(
          declareRuntimeService(session, RuntimeService::DrainThreadLocals),
          {channel ? failures.record(ir, channel) : null,
           channel ? failures.origin(ir, channel) : null});
      break;
    }
    case MirInstructionKind::CleanupProgramStorage: {
      const auto &term = current->terminator;
      const bool checked = term.kind == MirTerminatorKind::Invoke &&
                           term.invokeInstruction == instruction.id;
      auto *channel =
          checked ? channels.at(term.failureRecord) : scratchChannel();
      auto *status = lifetimes.cleanupProgramStorage(
          ir, channel, current->activeFailure != 0);
      auto *done = llvm::BasicBlock::Create(session.context(),
                                            "program.cleanup.done", &function);
      auto *bad = llvm::BasicBlock::Create(session.context(),
                                           "program.cleanup.failed", &function);
      Failures::branchOnSuccess(ir, status, done, bad);
      ir.SetInsertPoint(bad);
      if (checked) {
        failedOperation();
      } else if (current->activeFailure) {
        failures.terminateCleanup(ir, channels.at(current->activeFailure),
                                  channel);
        if (failures.workerContainment())
          abandonFrame();
      } else {
        // An infallible recipe cannot produce a failure status.
        ir.CreateUnreachable();
      }
      ir.SetInsertPoint(done);
      break;
    }
    case MirInstructionKind::RetireProgramStorage:
      lifetimes.retireProgramStorage(ir);
      break;
    case MirInstructionKind::AsyncLoadState:
      if (!asyncFrame || !instruction.result)
        throw std::logic_error("LLVM frame state load is outside its frame");
      result = ir.CreateLoad(ir.getInt32Ty(),
                             asyncHeader(AsyncFrameLayout::stateIndex));
      break;
    case MirInstructionKind::AsyncStoreState: {
      const auto *state =
          instruction.operands.size() == 1 && instruction.operands[0].literal
              ? std::get_if<std::uint64_t>(&*instruction.operands[0].literal)
              : nullptr;
      if (!asyncFrame || !state || *state == 0 ||
          *state > asyncFrame->frame.states.size())
        throw std::logic_error("LLVM frame state store is outside its frame");
      ir.CreateStore(ir.getInt32(static_cast<std::uint32_t>(*state)),
                     asyncHeader(AsyncFrameLayout::stateIndex));
      break;
    }
    case MirInstructionKind::AsyncComplete:
      // The following Return publishes the result and calls this recorded
      // completion hook (completeAsyncFrame).
      if (!asyncFrame ||
          instruction.functionTarget != asyncFrame->completionTarget ||
          current->terminator.kind != MirTerminatorKind::Return)
        throw std::logic_error("LLVM frame completion is outside its frame");
      break;
    case MirInstructionKind::AsyncCurrentWaker:
      if (!asyncFrame || !instruction.result)
        throw std::logic_error("LLVM current waker is outside its frame");
      result = destination(*instruction.result);
      ir.CreateStore(frameAddress, result);
      break;
    default:
      throw BackendUnsupportedError(
          "LLVM instruction shape is not implemented");
    }
    if (address.kind == MirBodyKind::Module)
      lifetimes.publishProgramStorage(ir, instruction.id);
    // A constructed borrowed carrier publishes its own address, not the
    // referent that provides the result's lifetime dependency.
    if ((instruction.kind == MirInstructionKind::Call ||
         instruction.kind == MirInstructionKind::CallBody ||
         instruction.kind == MirInstructionKind::Construct) &&
        instruction.loan && result && result->getType()->isPointerTy())
      memory.publish(*instruction.loan, result);
    if (instruction.result && result)
      values.at(*instruction.result) = result;
    if (instruction.result && result &&
        !addressValue(session.mir(), instruction.info.type)) {
      // Scalar and counted-text values normally remain SSA values. A
      // branch-local temporary borrowed by a call needs storage that also
      // remains nameable by its conditional full-expression cleanup.
      for (const auto &drop : input.dropObligations) {
        const auto *place = input.findPlace(drop.place);
        if (drop.kind == MirDropObligationKind::Value &&
            drop.value == instruction.hirValue && place &&
            place->root == MirPlaceRootKind::Temporary &&
            place->sourceValue == instruction.hirValue &&
            (instruction.destination == place->id ||
             instruction.successResultDrop == drop.id)) {
          store(result, memory.address(place->id), place->type);
          break;
        }
      }
    }
    if (published.matched()) {
      if (!result)
        throw std::logic_error(
            "LLVM constructor publication lost its source result");
      if (published.transport ==
          UnstagedConstructorFieldPublicationTransport::ExactValue) {
        store(result, publishedAddress, published.targetType);
      } else if (published.transport ==
                 UnstagedConstructorFieldPublicationTransport::NullPointer) {
        auto *storage = llvm::dyn_cast<llvm::PointerType>(
            session.layouts().get(published.targetType).storage);
        if (!storage)
          throw std::logic_error(
              "LLVM null pointer publication lost its pointer storage");
        store(llvm::ConstantPointerNull::get(storage), publishedAddress,
              published.targetType);
      } else {
        throw std::logic_error(
            "LLVM constructor publication lost its exact transport");
      }
    }
    lifecycle(instruction.lifecycle);
  }

  // Draft RFC 0015 frame lowering helpers. ---------------------------------
  // The child-frame storage of a call MIR places inline, created on first
  // use as an entry-block slot sized and aligned for the callee's frame;
  // finishAsyncFrame moves it into this frame at its MIR storage.
  [[nodiscard]] llvm::AllocaInst *childFrame(const MirInstruction &call) {
    if (!asyncFrame)
      return nullptr;
    const auto &calls = asyncFrame->frame.calls;
    const auto found =
        std::find_if(calls.begin(), calls.end(), [&](const MirAsyncCall &row) {
          return row.instruction == call.id;
        });
    if (found == calls.end() || found->placement != MirAsyncPlacement::Inline)
      return nullptr;
    const auto &slots = asyncFrame->frame.slots;
    if (found->slot >= slots.size() ||
        slots[found->slot].kind != MirAsyncSlotKind::ChildFrame ||
        slots[found->slot].instruction != call.id ||
        slots[found->slot].callee != found->callee ||
        (found->callee.kind == MirBodyKind::Lambda
             ? call.lambdaTarget != found->callee.owner
             : call.functionTarget != found->callee.owner) ||
        !childLayouts)
      throw std::logic_error("LLVM inline call lost its child-frame slot");
    if (const auto existing = childFrames.find(found->slot);
        existing != childFrames.end())
      return existing->second;
    const auto layout = childLayouts->find(
        AsyncBodyKey(found->callee.kind, found->callee.owner));
    if (layout == childLayouts->end())
      throw std::logic_error("LLVM child frame was not laid out first");
    llvm::IRBuilder<> entry(&function.getEntryBlock(),
                            function.getEntryBlock().begin());
    auto *storage = entry.CreateAlloca(
        llvm::ArrayType::get(entry.getInt8Ty(), layout->second.size));
    storage->setAlignment(llvm::Align(layout->second.alignment));
    childFrames.emplace(found->slot, storage);
    return storage;
  }
  [[nodiscard]] const MirAsyncState *asyncStateRow(MirBlockId block) const {
    for (const auto &state : asyncFrame->frame.states)
      if (state.suspendBlock == block)
        return &state;
    return nullptr;
  }

  [[nodiscard]] llvm::Value *asyncHeader(unsigned index) {
    return ir.CreateStructGEP(
        session.layouts().asyncFrame(input.returnType).header, frameAddress,
        index);
  }

  // The resume body reads each parameter from the storage the ramp moved it
  // into, and publishes a loan its callers opened at entry once, in state 0.
  void bindAsyncParameters(std::span<const ParameterLane> parameters) {
    const auto layout = session.layouts().asyncFrame(input.returnType);
    if (input.returnType != SemanticType::Void)
      returnDestination =
          llvm::IRBuilder<>(&function.getEntryBlock())
              .CreateConstInBoundsGEP1_64(ir.getInt8Ty(), frameAddress,
                                          layout.resultOffset);
    for (const auto &lane : parameters) {
      if (lane.packElement || !lane.materialized)
        throw BackendUnsupportedError(
            "LLVM async frame requires one materialized lane per parameter");
      const auto root = std::find_if(
          input.places.begin(), input.places.end(), [&](const MirPlace &place) {
            return place.root == MirPlaceRootKind::Binding &&
                   place.binding == lane.binding && place.projections.empty();
          });
      if (root == input.places.end() || root->type != lane.type)
        throw std::logic_error("LLVM async parameter lost its root place");
      auto *storage =
          llvm::dyn_cast<llvm::AllocaInst>(memory.address(root->id));
      if (!storage)
        throw std::logic_error("LLVM async parameter lost its local storage");
      asyncParameters.push_back(storage);
      if (auto *debug = session.debugInfo())
        debug->local(ir, *root, storage,
                     static_cast<unsigned>(asyncParameters.size()));
      for (const auto &loan : input.loans) {
        if (!loan.entry || loan.kind == MirLoanKind::Stored ||
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      lane.binding) == loan.carriers.end())
          continue;
        if (lane.type.kind == SemanticType::Reference)
          memory.publish(loan.id, load(storage, lane.type));
        else if (addressValue(session.mir(), lane.type))
          memory.publish(loan.id, storage);
        else
          throw BackendUnsupportedError(
              "LLVM async entry loan requires an addressable parameter");
      }
    }
  }

  // A Return in a resume body: the result is already in the frame. Mark the
  // frame done and call the scheduler's completion hook with the frame
  // itself, then return to the resumer. Who is woken is the hook's policy.
  void completeAsyncFrame(const MirBlock &block) {
    const auto completion =
        std::find_if(block.instructions.begin(), block.instructions.end(),
                     [](const MirInstruction &stage) {
                       return !stage.tombstone &&
                              stage.kind == MirInstructionKind::AsyncComplete;
                     });
    if (completion == block.instructions.end() ||
        completion->functionTarget != asyncFrame->completionTarget)
      throw std::logic_error("LLVM async return lost its frame completion");
    if (!asyncFrame->completionTarget)
      throw BackendUnsupportedError(
          "LLVM async frame requires the scheduler's completion hook");
    ir.CreateStore(ir.getInt8(1), asyncHeader(AsyncFrameLayout::doneIndex));
    const auto &target =
        *session.mir().findFunctionInstance(*asyncFrame->completionTarget);
    if (target.parameterTypes.size() != 1 || target.tracksCaller ||
        target.returnType != SemanticType::Void ||
        (target.owner && !target.staticMember))
      throw std::logic_error("LLVM async completion hook lost its signature");
    const auto signature = session.abi().gti(
        target.returnType, target.parameterTypes, target.mayRaiseDefinedFailure,
        false, target.tracksCaller);
    auto *waker =
        llvm::IRBuilder<>(&function.getEntryBlock(),
                          function.getEntryBlock().begin())
            .CreateAlloca(
                session.layouts().get(target.parameterTypes.front()).storage);
    ir.CreateStore(frameAddress, waker);
    std::vector<llvm::Value *> arguments;
    for (const auto &parameter : signature.parameters) {
      switch (parameter.channel) {
      case AbiChannel::Argument:
        arguments.push_back(waker);
        break;
      case AbiChannel::FailureDestination:
        arguments.push_back(scratchChannel());
        break;
      default:
        throw std::logic_error(
            "LLVM async completion call has a foreign channel");
      }
    }
    auto *call = ir.CreateCall(
        signature.type, session.abi().declareFunction(target.id), arguments);
    signature.applyTo(*call);
    if (signature.statusResult) {
      // The hook cannot defer a failure to anyone: a failure while completing
      // a frame ends the process like any contained failure.
      auto *failed = llvm::BasicBlock::Create(
          session.context(), "async.complete.failed", &function);
      auto *completed = llvm::BasicBlock::Create(session.context(),
                                                 "async.completed", &function);
      Failures::branchOnSuccess(ir, call, completed, failed);
      ir.SetInsertPoint(failed);
      failures.terminate(ir, scratchChannel());
      ir.SetInsertPoint(completed);
    }
    ir.CreateRetVoid();
  }

  // Installs the resume function's real control flow and frame residency.
  //
  // Emission followed the virtual CFG, where every definition dominates its
  // uses. Replacing the dispatch's state-0 edge with the switch over every
  // state, and each suspension's edge with a return, leaves a value defined
  // before a suspension without dominating its use after the resumption;
  // such a value moves into a stack slot, stored at its definition and
  // loaded at each use. A body that suspends then keeps every stack slot in
  // the frame (MIR's coarse residency: every root, loan and crossing value,
  // plus the backend's own drop flags, failure channels and call scratch).
  // A body that never suspends keeps only its parameters there.
  void finishAsyncFrame(std::span<const ParameterLane> parameters) {
    const auto &frame = asyncFrame->frame;
    if (!asyncDispatch || asyncSuspensions.size() != frame.states.size() ||
        asyncParameters.size() != parameters.size())
      throw std::logic_error("LLVM resume body lost a frame state edge");
    auto &entry = function.getEntryBlock();
    auto *invalid =
        llvm::BasicBlock::Create(session.context(), "async.invalid", &function);
    llvm::IRBuilder<>(invalid).CreateUnreachable();
    {
      llvm::IRBuilder<> rewrite(asyncDispatch);
      auto *dispatch = rewrite.CreateSwitch(
          asyncState, invalid, static_cast<unsigned>(frame.states.size() + 1));
      dispatch->addCase(rewrite.getInt32(0), asyncStart);
      std::sort(asyncSuspensions.begin(), asyncSuspensions.end(),
                [](const auto &left, const auto &right) {
                  return left.first < right.first;
                });
      for (const auto &[state, edge] : asyncSuspensions) {
        auto *resume = edge->getSuccessor(0);
        if (!resume->phis().empty())
          throw std::logic_error("LLVM resume block has an incoming value");
        dispatch->addCase(rewrite.getInt32(state), resume);
      }
      asyncDispatch->eraseFromParent();
    }
    for (const auto &[state, edge] : asyncSuspensions) {
      llvm::IRBuilder<> suspend(edge);
      suspend.CreateRetVoid();
      edge->eraseFromParent();
    }

    std::vector<llvm::Instruction *> crossing;
    {
      llvm::DominatorTree tree(function);
      for (auto &block : function) {
        if (&block == &entry)
          continue;
        for (auto &instruction : block)
          for (const auto &use : instruction.uses())
            if (!tree.dominates(&instruction, use)) {
              crossing.push_back(&instruction);
              break;
            }
      }
    }
    for (auto *instruction : crossing)
      if (!llvm::DemoteRegToStack(*instruction, false,
                                  entry.getFirstInsertionPt()))
        throw std::logic_error("LLVM async frame could not spill a value");

    // Residency is MIR's (`MirAsyncFrame::slots`): a root, loan or value
    // temporary MIR keeps in the frame occupies its slot's storage, shared
    // with every other slot of that storage, and one MIR leaves out stays a
    // stack slot of the resume function, created afresh at each resumption.
    // Of the storage MIR does not describe the backend decides only this:
    // a failure channel stays on the stack when no suspension lies on a
    // failure's cleanup chain (a channel carries a failure only along its
    // chain, which never rejoins normal execution), and every other alloca
    // (parameters, the receiver address, drop flags, the cleanup token,
    // spilled SSA values and helper storage) has frame storage of its own.
    // A body that never suspends keeps only its parameters in the frame.
    const bool suspends = !frame.states.empty();
    if (!suspends && !childFrames.empty())
      throw std::logic_error("LLVM child frame in a body that never suspends");
    std::map<llvm::AllocaInst *, std::set<std::uint32_t>> mirStorage;
    std::set<llvm::AllocaInst *> stack;
    if (suspends) {
      std::map<MirLoanId, std::uint32_t> loanSlots;
      std::map<MirValueId, std::uint32_t> valueSlots;
      for (std::uint32_t index = 0; index < frame.slots.size(); ++index) {
        const auto &slot = frame.slots[index];
        if (slot.kind == MirAsyncSlotKind::Loan)
          loanSlots.emplace(slot.loan, index);
        else if (slot.kind == MirAsyncSlotKind::Value)
          valueSlots.emplace(slot.value, index);
      }
      const auto classify = [&](llvm::Value *storage,
                                std::optional<std::uint32_t> slot) {
        auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage);
        if (!alloca)
          return;
        if (!slot)
          stack.insert(alloca);
        else if (*slot < frame.slots.size())
          mirStorage[alloca].insert(frame.slots[*slot].storage);
        else
          throw std::logic_error("LLVM async place names no frame slot");
      };
      for (const auto &place : input.places)
        if (place.projections.empty() && !place.foreignStorage &&
            (place.root == MirPlaceRootKind::Binding ||
             place.root == MirPlaceRootKind::Temporary))
          classify(memory.rootStorage(place), place.frameSlot);
      const auto lookup = [](const auto &slots, auto id) {
        const auto found = slots.find(id);
        return found == slots.end()
                   ? std::nullopt
                   : std::optional<std::uint32_t>{found->second};
      };
      for (const auto &loan : input.loans)
        classify(memory.loanStorage(loan.id), lookup(loanSlots, loan.id));
      for (const auto &[value, storage] : temporaries)
        classify(storage, lookup(valueSlots, value));
      for (const auto &[slot, storage] : childFrames)
        classify(storage, slot);
      const auto onChain = [&](MirBlockId id) {
        const auto *block = input.findBlock(id);
        return !block || block->activeFailure != 0 ||
               block->failureParameter != 0;
      };
      if (std::none_of(frame.states.begin(), frame.states.end(),
                       [&](const MirAsyncState &state) {
                         return onChain(state.suspendBlock) ||
                                onChain(state.resumeBlock);
                       }))
        for (auto *channel : failureChannelStorage)
          if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(channel))
            stack.insert(alloca);
    }

    // Frame storage units, in a fixed order: each parameter, the receiver
    // address, then every other resident alloca in function order, one unit
    // per MIR storage. An alloca that holds several MIR storages at once
    // (one backend slot for two MIR roots) gets a unit of its own.
    std::vector<std::vector<llvm::AllocaInst *>> units;
    for (auto *parameter : asyncParameters)
      units.push_back({parameter});
    if (asyncReceiver)
      units.push_back({asyncReceiver});
    std::map<std::uint32_t, std::size_t> storageUnits;
    for (auto &block : function)
      for (auto &instruction : block) {
        auto *slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
        if (!slot)
          continue;
        if (&block != &entry || !slot->isStaticAlloca())
          throw BackendUnsupportedError(
              "LLVM async frame requires static local storage");
        if (!suspends || slot == asyncReceiver ||
            std::find(asyncParameters.begin(), asyncParameters.end(), slot) !=
                asyncParameters.end())
          continue;
        if (const auto found = mirStorage.find(slot);
            found != mirStorage.end()) {
          if (found->second.size() == 1) {
            const auto [unit, inserted] =
                storageUnits.try_emplace(*found->second.begin(), units.size());
            if (inserted)
              units.emplace_back();
            units[unit->second].push_back(slot);
          } else {
            units.push_back({slot});
          }
          continue;
        }
        if (!stack.contains(slot))
          units.push_back({slot});
      }
    std::vector<AsyncFrameSlot> slots;
    const auto &data = session.dataLayout();
    for (const auto &unit : units) {
      AsyncFrameSlot storage{1, 1};
      for (auto *slot : unit) {
        const auto size = slot->getAllocationSize(data);
        if (!size || size->isScalable())
          throw BackendUnsupportedError(
              "LLVM async frame requires fixed-size local storage");
        storage.size = std::max<std::uint64_t>(
            storage.size, std::max<std::uint64_t>(size->getFixedValue(), 1));
        storage.alignment = std::max<std::uint64_t>(
            storage.alignment,
            std::max<std::uint64_t>(
                slot->getAlign().value(),
                data.getABITypeAlign(slot->getAllocatedType()).value()));
      }
      slots.push_back(storage);
    }
    asyncResult.layout = session.layouts().asyncFrame(input.returnType, slots);
    for (std::size_t index = 0; index < units.size(); ++index)
      for (auto *slot : units[index]) {
        // Built in place of the alloca, which every use already follows.
        llvm::IRBuilder<> place(slot);
        auto *storage = place.CreateConstInBoundsGEP1_64(
            place.getInt8Ty(), frameAddress,
            asyncResult.layout.slotOffsets[index]);
        // Lifetime markers describe stack slots; frame storage outlives
        // them.
        for (auto *user : llvm::make_early_inc_range(slot->users()))
          if (auto *marker = llvm::dyn_cast<llvm::IntrinsicInst>(user);
              marker && marker->isLifetimeStartOrEnd())
            marker->eraseFromParent();
        slot->replaceAllUsesWith(storage);
        slot->eraseFromParent();
      }
    asyncResult.parameterOffsets.assign(
        asyncResult.layout.slotOffsets.begin(),
        asyncResult.layout.slotOffsets.begin() +
            static_cast<std::ptrdiff_t>(asyncParameters.size()));
    if (asyncReceiver)
      asyncResult.receiverOffset =
          asyncResult.layout.slotOffsets[asyncParameters.size()];
    if (auto *debug = session.debugInfo())
      debug->finishAsyncResume(function);
  }

  void terminator(const MirBlock &block) {
    if (!ir.GetInsertBlock()->empty() &&
        ir.GetInsertBlock()->back().isTerminator())
      return;
    const auto &term = block.terminator;
    switch (term.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
      lifecycle(term.successLifecycle);
      jump(term.target, term.targetArguments);
      break;
    case MirTerminatorKind::ContinueFailure: {
      auto *channel = channels.at(term.failureRecord);
      failures.copyChannel(ir, channel, channels.at(block.activeFailure));
      jump(term.target, term.targetArguments);
      break;
    }
    case MirTerminatorKind::Branch: {
      auto *condition = operand(*term.value);
      auto *taken = edge(term.target, term.targetArguments);
      auto *alternate = edge(term.elseTarget, term.elseArguments);
      ir.CreateCondBr(condition, taken, alternate);
      break;
    }
    case MirTerminatorKind::Switch: {
      auto *value = operand(*term.value);
      const auto &type = term.value->type.kind == SemanticType::Reference
                             ? term.value->type.arguments.at(0)
                             : term.value->type;
      if (session.mir().findPayloadEnum(type)) {
        const auto &layout = session.layouts().payload(type);
        value = ir.CreateLoad(ir.getInt32Ty(),
                              payloadTagAddress(ir, layout, value));
      }
      // A Switch terminator carries its cases in `switchTargets` and its
      // default in `target`/`targetArguments`, exactly as a Branch carries
      // `target`/`elseTarget`. Searching the case list for a valueless entry
      // never found that default, so every switch with a default lowered to
      // an unreachable fallback and fell through to the following block.
      llvm::BasicBlock *fallback = nullptr;
      for (const auto &target : term.switchTargets)
        if (!target.value) {
          fallback = edge(target.target, target.arguments);
        }
      if (!fallback && term.target != 0)
        fallback = edge(term.target, term.targetArguments);
      if (!fallback) {
        fallback = llvm::BasicBlock::Create(session.context(),
                                            "switch.exhaustive", &function);
        llvm::IRBuilder<> dead(fallback);
        dead.CreateUnreachable();
      }
      auto *output = ir.CreateSwitch(value, fallback);
      for (const auto &target : term.switchTargets)
        if (target.value) {
          const auto &constant = target.value->value;
          auto *bits =
              integerConstant(llvm::cast<llvm::IntegerType>(value->getType()),
                              constant.negative, constant.magnitude);
          output->addCase(bits, edge(target.target, target.arguments));
        }
      break;
    }
    case MirTerminatorKind::Return: {
      // A nested helper may have registered immutable storage at depth
      // zero even when the root itself never takes an address.
      if (auto *plan = session.procedural();
          formsAddress || !addressTaken.empty() ||
          (plan && plan->isMacro() && plan->frame(address) == plan->root()))
        ProceduralFrame(ir, failureDestination,
                        session.procedural()->frame(address))
            .storage(macro_abi::Storage::Leave, block.id, 0);
      if (input.kind == MirBodyKind::Constructor && owner)
        lifetimes.active(ir, thisAddress, owner->type, true);
      auto *value = term.value ? operand(*term.value) : nullptr;
      if (term.value && input.returnType.kind == SemanticType::Reference &&
          input.returnType.arguments.at(0).kind == SemanticType::Class) {
        // Publish the declared return view, just as reference initialization
        // does. The source loan continues to protect the original object.
        auto presentation = *term.value;
        presentation.type = input.returnType;
        value = memory.selected(presentation);
      }
      if (term.value) {
        const auto conversion =
            mir_detail::scalarReturnConversion(input, *term.value);
        if (conversion == mir_detail::MirScalarReturnConversion::Invalid)
          throw std::logic_error(
              "LLVM scalar return lost its verified conversion");
        if (conversion == mir_detail::MirScalarReturnConversion::Initialization)
          value =
              scalars.convert(value, term.value->type, input.returnType, false);
      }
      if (input.kind == MirBodyKind::HostedStartup) {
        const auto &plan = session.mir().hostedStartupPlan();
        const auto *operation =
            plan ? plan->findOperation(term.hostedStartupOperation) : nullptr;
        if (!operation || operation->block != block.id)
          throw std::logic_error(
              "LLVM hosted return lost its sealed startup operation");
        value = hostedReturnStatus(ir, *operation, value);
      }
      if (returnDestination && value &&
          !(term.value->kind == MirOperandKind::Value &&
            placement.target(term.value->value) &&
            placement.target(term.value->value)->returned))
        store(value, returnDestination, input.returnType);
      if (asyncFrame) {
        completeAsyncFrame(block);
        break;
      }
      if (abi.statusResult)
        ir.CreateRet(ir.getTrue());
      else if (returnDestination || !value)
        ir.CreateRetVoid();
      else
        ir.CreateRet(value);
      break;
    }
    case MirTerminatorKind::PropagateFailure:
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
      leaveFailureCleanup();
      // Resume the original exception after the verified MIR cleanup path.
      // Locally originated failures instead enter the isolated carrier once.
      {
        auto *state = ir.CreateLoad(unwindType(), unwindSlot());
        auto *resume = llvm::BasicBlock::Create(session.context(), "c04.resume",
                                                &function);
        auto *raise =
            llvm::BasicBlock::Create(session.context(), "c04.raise", &function);
        ir.CreateCondBr(ir.CreateIsNotNull(ir.CreateExtractValue(state, 0)),
                        resume, raise);
        ir.SetInsertPoint(resume);
        ir.CreateResume(state);
        ir.SetInsertPoint(raise);
      }
      ir.CreateCall(
          session.module().getOrInsertFunction(
              "__gti_c04_evaluate_raise",
              llvm::FunctionType::get(ir.getVoidTy(),
                                      {session.layouts().pointer()}, false)),
          {channels.at(term.failureRecord)});
      ir.CreateUnreachable();
      break;
#endif
      if (!failureDestination)
        throw std::logic_error("LLVM failure propagation has no destination");
      failures.copyChannel(ir, failureDestination,
                           channels.at(term.failureRecord));
      leaveFailureCleanup();
      ir.CreateRet(ir.getFalse());
      break;
    case MirTerminatorKind::ContainFailure:
      leaveFailureCleanup();
      failures.terminate(ir, channels.at(term.failureRecord));
      break;
    case MirTerminatorKind::TerminateCleanupFailure:
      failures.terminateCleanup(ir, channels.at(block.activeFailure),
                                channels.at(term.failureRecord));
      if (failures.workerContainment())
        abandonFrame();
      break;
    case MirTerminatorKind::Exit:
      if (abi.statusResult)
        ir.CreateRet(ir.getTrue());
      else
        ir.CreateRetVoid();
      break;
    case MirTerminatorKind::Unreachable:
      ir.CreateUnreachable();
      break;
    case MirTerminatorKind::None:
      throw std::logic_error("LLVM body has an unterminated MIR block");
    case MirTerminatorKind::Suspend:
      // Frame lowering removes every Suspend before a backend sees MIR.
      throw std::logic_error("LLVM body reached an unlowered async suspend");
    case MirTerminatorKind::ResumeDispatch:
      // Emitted as the virtual edge to state 0; finishAsyncFrame replaces it
      // with the switch over every state.
      if (!asyncFrame || block.id != asyncFrame->frame.dispatchBlock ||
          term.target != asyncFrame->frame.initialBlock || !term.value ||
          !term.targetArguments.empty() || asyncDispatch)
        throw std::logic_error(
            "LLVM resume dispatch differs from its sealed frame table");
      asyncState = operand(*term.value);
      asyncDispatch = ir.CreateBr(asyncStart);
      break;
    case MirTerminatorKind::SuspendReturn: {
      // Emitted as the virtual edge to the resume block; finishAsyncFrame
      // turns it into the resume function's return.
      const auto *state = asyncFrame ? asyncStateRow(block.id) : nullptr;
      if (!state || term.target != state->resumeBlock ||
          !term.targetArguments.empty() ||
          !input.findBlock(term.target)->parameters.empty())
        throw std::logic_error(
            "LLVM suspension differs from its sealed frame table");
      asyncSuspensions.emplace_back(state->index,
                                    ir.CreateBr(blocks.at(term.target)));
      break;
    }
    }
  }

  void emit(std::span<const ParameterLane> parameters) {
    if (constructor && owner && owner->polymorphic &&
        (!constructor->dispatchState ||
         constructor->definitionKind != MirDefinitionKind::Source))
      throw BackendUnsupportedError("LLVM polymorphic construction requires "
                                    "its verified active-class schedule");
    countWork(WorkKind::LlvmBody);
    auto *entry =
        llvm::BasicBlock::Create(session.context(), "entry", &function);
    ir.SetInsertPoint(entry);
    if (asyncFrame) {
      // Every resumption enters `entry`, so it keeps only storage; the body's
      // one-time initialization runs in state 0's `async.start`.
      frameAddress = function.getArg(0);
      if (receiverType) {
        // `this` is a receiver address the ramp saved; reloading it on each
        // resumption keeps it out of the values that cross a suspension.
        asyncReceiver = ir.CreateAlloca(ir.getPtrTy(), nullptr, "async.this");
        thisAddress = ir.CreateLoad(ir.getPtrTy(), asyncReceiver);
        memory.receiver(thisAddress, *receiverType);
      }
      asyncStart =
          llvm::BasicBlock::Create(session.context(), "async.start", &function);
      ir.SetInsertPoint(asyncStart);
    }
    // The incoming-cleanup context is read only by code that runs inside a
    // failure chain. A chain that executes no instruction and only moves the
    // record onward (propagation, containment, plain edges) cannot observe
    // it, so such a body neither enters nor leaves it.
    const auto observesCleanup = [&](const MirBlock &block) {
      if (block.activeFailure == 0)
        return false;
      if (std::any_of(
              block.instructions.begin(), block.instructions.end(),
              [&](const MirInstruction &stage) {
                if (stage.tombstone)
                  return false;
                if (stage.kind == MirInstructionKind::Drop &&
                    !stage.replacementCleanup) {
                  for (const auto &event : stage.lifecycle) {
                    if (event.kind != MirLifecycleEventKind::Drop)
                      continue;
                    const auto *obligation =
                        input.findDropObligation(event.source);
                    if (!obligation ||
                        obligation->kind != MirDropObligationKind::Binding)
                      break;
                    const auto &recipe = obligation->dropType;
                    // Retiring an inert binding only clears compiler
                    // activation state. No user cleanup, resource
                    // release, child schedule or dispatch observes TLS.
                    if (!event.target && !recipe.requiresActiveCleanup &&
                        !recipe.destructor && recipe.aggregate.empty() &&
                        !recipe.fixedArray && !recipe.recursiveCleanup &&
                        !recipe.polymorphicCleanup &&
                        recipe.type.kind != SemanticType::UniqueOwner &&
                        std::all_of(stage.lifecycle.begin(),
                                    stage.lifecycle.end(),
                                    [&](const MirLifecycleEvent &other) {
                                      return (!other.source && !other.target) ||
                                             (other.kind ==
                                                  MirLifecycleEventKind::Drop &&
                                              other.source == event.source &&
                                              !other.target);
                                    }))
                      return false;
                  }
                }
                if (std::any_of(stage.lifecycle.begin(), stage.lifecycle.end(),
                                [](const MirLifecycleEvent &event) {
                                  return event.source || event.target;
                                }))
                  return true;
                switch (stage.kind) {
                case MirInstructionKind::Lifecycle:
                case MirInstructionKind::EndBorrow:
                case MirInstructionKind::ActivateBorrow:
                case MirInstructionKind::ParkRangeCursor:
                case MirInstructionKind::RestoreRangeCursor:
                  return false;
                default:
                  return true;
                }
              }))
        return true;
      switch (block.terminator.kind) {
      case MirTerminatorKind::Goto:
      case MirTerminatorKind::ContinueFailure:
      case MirTerminatorKind::PropagateFailure:
      case MirTerminatorKind::ContainFailure:
      case MirTerminatorKind::Unreachable:
        return false;
      default:
        return true;
      }
    };
    if ((!session.procedural() || !session.procedural()->isMacro()) &&
        std::any_of(input.blocks.begin(), input.blocks.end(),
                    observesCleanup)) {
      // A defined-failure chain cannot rejoin normal execution. One token
      // spans that invocation's cleanup, with no TLS work on successful paths.
      cleanupToken = ir.CreateAlloca(session.layouts().pointer());
      ir.CreateStore(
          llvm::ConstantPointerNull::get(session.layouts().pointer()),
          cleanupToken);
    }
    if (auto *debug = session.debugInfo())
      debug->location(ir, address, 0, 0);
    for (const auto &block : input.blocks) {
      blocks.at(block.id) = llvm::BasicBlock::Create(
          session.context(), "bb" + std::to_string(block.id), &function);
      llvm::IRBuilder<> header(blocks.at(block.id));
      for (const auto &parameter : block.parameters)
        values.at(parameter.value) =
            header.CreatePHI(session.layouts().get(parameter.type).value, 0);
    }
    memory.allocate(globals);
    if (input.kind == MirBodyKind::HostedStartup &&
        function.getFunctionType() != abi.type)
      throw std::logic_error(
          "LLVM hosted declaration/body native ABI disagrees");
    if (input.kind == MirBodyKind::HostedStartup
            ? !parameters.empty()
            : !asyncFrame &&
                  parameters.size() !=
                      static_cast<std::size_t>(std::count_if(
                          abi.parameters.begin(), abi.parameters.end(),
                          [](const auto &parameter) {
                            return parameter.channel == AbiChannel::Argument;
                          })))
      throw std::logic_error(
          "LLVM incoming ABI arguments differ from sealed parameter bindings");
    llvm::Value *atomicArgument = nullptr;
    for (std::size_t index = 0; index < abi.parameters.size(); ++index) {
      auto *argument = function.getArg(index);
      const auto &parameter = abi.parameters[index];
      switch (parameter.channel) {
      case AbiChannel::ResultDestination:
        returnDestination = argument;
        break;
      case AbiChannel::FailureDestination:
        failureDestination = argument;
        break;
      case AbiChannel::CallerSite:
        callerSite = argument;
        break;
      case AbiChannel::CallerArtifact:
        callerArtifact = argument;
        break;
      case AbiChannel::Argument: {
        if (input.kind == MirBodyKind::HostedStartup) {
          if (parameter.sourceIndex == 0 &&
              argument->getType()->isIntegerTy(32))
            nativeArgumentCount = argument;
          else if (parameter.sourceIndex == 1 &&
                   argument->getType()->isPointerTy())
            nativeArguments = argument;
          else
            throw std::logic_error(
                "LLVM hosted arguments differ from the native C plan");
          break;
        }
        if (parameter.sourceIndex >= parameters.size())
          throw std::logic_error(
              "LLVM ABI argument exceeds its exact parameter map");
        const auto &lane = parameters[parameter.sourceIndex];
        memory.parameter(lane, argument, parameter.indirect);
        if (auto *debug = session.debugInfo())
          debug->parameter(ir, *argument);
        if (parameter.sourceIndex == 0 && !parameter.indirect)
          atomicArgument = argument;
        // Only ordinary prefix lanes have a one-to-one source parameter.
        // Expanded packs and hidden ABI channels do not acquire fake names.
        if (auto *debug = session.debugInfo();
            debug && !lane.packElement && lane.materialized)
          for (const auto &place : input.places) {
            if (place.root != MirPlaceRootKind::Binding ||
                place.binding != lane.binding || !place.projections.empty() ||
                !place.initiallyAvailable || place.type != lane.type)
              continue;
            const auto *symbol = session.program().findSymbol(place.symbol);
            if (symbol && symbol->kind == SymbolKind::Parameter)
              debug->local(ir, place, memory.address(place.id),
                           static_cast<unsigned>(parameter.sourceIndex + 1));
          }
        break;
      }
      case AbiChannel::Receiver:
        if (!receiverType)
          throw std::logic_error("LLVM receiver has no sealed object type");
        thisAddress = argument;
        memory.receiver(argument, *receiverType);
        if (auto *debug = session.debugInfo())
          for (const auto &place : input.places)
            if (place.root == MirPlaceRootKind::This &&
                place.projections.empty() && place.type == *receiverType)
              debug->local(ir, place, argument);
        break;
      }
    }
    if (asyncFrame) {
      bindAsyncParameters(parameters);
      if (auto *debug = session.debugInfo(); debug && receiverType)
        for (const auto &place : input.places)
          if (place.root == MirPlaceRootKind::This &&
              place.projections.empty() && place.type == *receiverType)
            debug->local(ir, place, thisAddress);
    }
    if (input.kind == MirBodyKind::Constructor && owner &&
        owner->compilerCapability ==
            CompilerCapabilityTypeKind::AtomicStorage) {
      const auto *constructor =
          session.mir().findConstructorInstance(address.owner);
      if (address.kind != MirBodyKind::Constructor || !constructor ||
          &constructor->body != &input || !thisAddress || !atomicArgument ||
          parameters.size() != 1 || !parameters[0].materialized ||
          parameters[0].packElement ||
          constructor->parameterBindings.size() != 1 ||
          constructor->parameterTypes.size() != 1 ||
          parameters[0].binding != constructor->parameterBindings[0] ||
          parameters[0].type != constructor->parameterTypes[0])
        throw BackendUnsupportedError(
            "LLVM atomic initialization lost its exact constructor ABI lane");
      atomics.initialize(*constructor, thisAddress, atomicArgument);
    }
    if (input.kind == MirBodyKind::Constructor && owner &&
        owner->compilerCapability == CompilerCapabilityTypeKind::MutexStorage) {
      const auto *constructor =
          session.mir().findConstructorInstance(address.owner);
      const auto payload =
          constructor ? nativeMutexConstructor(session.mir(), *constructor)
                      : std::nullopt;
      if (!payload || !thisAddress || parameters.size() != 1 ||
          parameters[0].binding != constructor->parameterBindings[0] ||
          parameters[0].type != *payload || !parameters[0].materialized)
        throw BackendUnsupportedError(
            "LLVM mutex initialization lost its sealed payload constructor");
      const auto layout = session.layouts().mutexStorage(owner->type);
      auto *source = memory.address(input.places.front().id);
      Mutexes(session, ir).initializeShell(thisAddress, owner->type);
      auto *destination = ir.CreateStructGEP(layout.object.storage, thisAddress,
                                             layout.payloadIndex);
      if (lifetimes.transferMutexes(ir, destination, source, *payload)) {
      } else if (needsHierarchyTransfer(session.mir(), *payload)) {
        // A hierarchy payload is relocated by its generated relocation,
        // which rebuilds its dispatch state inside the shell; object bytes
        // never move.
        ir.CreateCall(lifetimes.generatedRelocation(*payload),
                      {destination, source});
      } else {
        store(load(source, *payload), destination, *payload);
      }
      lifetimes.moved(ir, source, *payload);
      ir.CreateStore(ir.getInt8(MutexStorageLayout::shellLive |
                                MutexStorageLayout::payloadLive),
                     ir.CreateStructGEP(layout.object.storage, thisAddress,
                                        layout.payloadActiveIndex));
    }
    if (input.kind == MirBodyKind::HostedStartup &&
        session.mir().hostedStartupPlan()->kind ==
            ProgramEntryKind::OwnedArguments &&
        (!nativeArgumentCount || !nativeArguments))
      throw std::logic_error(
          "LLVM hosted arguments were not supplied by the native entry");
    if (auto *debug = session.debugInfo())
      if (const auto *body = session.program().findBody(address);
          body && body->sourceDebug.tables)
        for (const auto &local : body->sourceDebug.tables->locals) {
          if (local.policy != MirSourceLocalPolicy::ExistingPlace ||
              local.declaration.parameter || local.declaration.receiver)
            continue;
          const auto &place = *input.findPlace(local.place);
          debug->local(ir, place, memory.address(place.id));
        }
    // Each record needs channel storage only while its failure is in flight.
    // A channel is read and written only as a block's active record (the
    // failure being unwound) and as its terminator's record (written on a
    // failure edge, or read to propagate), so a record produced while another
    // is active is nested in it: it must not share storage with that record
    // or with any record the active one is itself nested in, since a
    // contained secondary failure resumes unwinding them. Records with no
    // such relation share one channel; giving every record its own made
    // frames tens of KB at -O0 (issue #397). A shared cleanup continuation
    // receives the active failure unchanged and never reads its source again,
    // so it may reuse that source's channel (the copy is then skipped) and
    // inherits only what the source is nested in.
    std::vector<std::size_t> channelSlot(input.failureRecords.size() + 1, 0);
    std::size_t channelSlots = 0;
    {
      const std::size_t count = input.failureRecords.size();
      std::vector<std::set<MirFailureRecordId>> enclosing(count + 1);
      struct Nesting {
        MirFailureRecordId outer = 0;
        MirFailureRecordId inner = 0;
        bool transfer = false;
      };
      std::vector<Nesting> nested;
      for (const auto &block : input.blocks)
        if (block.activeFailure != 0 && block.terminator.failureRecord != 0 &&
            block.activeFailure != block.terminator.failureRecord &&
            block.activeFailure <= count &&
            block.terminator.failureRecord <= count)
          nested.push_back(
              {block.activeFailure, block.terminator.failureRecord,
               block.terminator.kind == MirTerminatorKind::ContinueFailure});
      for (bool changed = true; changed;) {
        changed = false;
        for (const auto &[outer, inner, transfer] : nested) {
          auto &set = enclosing[inner];
          const auto before = set.size();
          if (!transfer)
            set.insert(outer);
          set.insert(enclosing[outer].begin(), enclosing[outer].end());
          set.erase(inner);
          changed = changed || set.size() != before;
        }
      }
      std::vector<std::set<MirFailureRecordId>> interferes(count + 1);
      for (MirFailureRecordId record = 1; record <= count; ++record)
        for (const auto outer : enclosing[record]) {
          interferes[record].insert(outer);
          interferes[outer].insert(record);
        }
      std::vector<std::vector<MirFailureRecordId>> slots;
      for (MirFailureRecordId record = 1; record <= count; ++record) {
        std::size_t slot = 0;
        while (slot < slots.size() &&
               std::any_of(
                   slots[slot].begin(), slots[slot].end(),
                   [&](MirFailureRecordId other) {
                     return interferes[record].contains(other);
                   }))
          ++slot;
        if (slot == slots.size())
          slots.emplace_back();
        slots[slot].push_back(record);
        channelSlot[record] = slot;
      }
      channelSlots = slots.size();
    }
    std::vector<llvm::Value *> slotChannels(channelSlots, nullptr);
    for (const auto &record : input.failureRecords) {
#if !defined(GTI_LLVM_C04_NATIVE_UNWIND)
      // A propagation-only body has no local cleanup that can observe or
      // retain distinct records. Write directly into the caller's failure
      // destination; all successful paths ignore it. Compiled-library
      // propagation-only frames defer the incoming-secondary-failure check to
      // their GTI caller; other frames check before returning. Bodies with
      // cleanup keep independent channels for primary/secondary failures.
      if (failureDestination && !cleanupToken) {
        channels.at(record.id) = failureDestination;
        continue;
      }
#endif
      auto &slot = slotChannels.at(channelSlot.at(record.id));
      if (slot == nullptr) {
        slot = ir.CreateAlloca(session.abi().failureChannel());
        failureChannelStorage.push_back(slot);
      }
      channels.at(record.id) = slot;
    }
    if (constructor && owner &&
        owner->compilerCapability ==
            CompilerCapabilityTypeKind::PolymorphicStorage) {
      // Initialize private representation without replacing the source body.
      polymorphicStorage.initializeDefaultConstructor(ir, *constructor,
                                                      thisAddress);
    }
    if (constructor && constructor->dispatchState &&
        constructor->dispatchState->afterBaseInitialization == 0)
      dispatch.installPhase(ir, thisAddress,
                            constructor->dispatchState->activeClass);
    // A constructor's entry Stored loans are the sealed field-publication
    // contract. Their referent address, not the Load of its scalar contents,
    // initializes the physical reference field.
    if (input.kind == MirBodyKind::Constructor && owner)
      for (const auto &loan : input.loans)
        if (loan.entry && loan.kind == MirLoanKind::Stored &&
            loan.storedField) {
          const auto publication = fieldPublication(loan);
          if (publication.kind == StoredFieldPublicationKind::ProvenanceOnly)
            continue;
          const auto &source = *input.findPlace(loan.source);
          auto *address = memory.address(source.id);
          if (source.type.kind == SemanticType::Reference)
            address = load(address, source.type);
          publishStoredField(loan, address);
        }
    for (const auto &obligation : input.dropObligations) {
      live.at(obligation.id) = ir.CreateAlloca(ir.getInt1Ty());
      ir.CreateStore(ir.getInt1(obligation.initiallyActive),
                     live.at(obligation.id));
    }
    if (auto *debug = session.debugInfo())
      debug->point(ir, {input.entry, 0, false, true}, values);
    std::optional<ProceduralWork> work;
    if (session.procedural()) {
      if (cleanupToken || !failureDestination)
        throw std::logic_error("invalid procedural failure channel");
      addressTaken = session.procedural()->trackedLocals(input);
      for (const auto &b : input.blocks)
        for (const auto &op : b.instructions) {
          if (!op.result)
            continue;
          auto outer = *op.result;
          const auto *target = placement.target(outer);
          while (target && target->aggregate) {
            outer = target->aggregate;
            target = placement.target(outer);
          }
          if (const auto *place = placedIn(outer);
              place && trackedWhole(*place))
            lifetimeStart.emplace(op.id, outer);
        }
      if (session.procedural()->isMacro())
        for (const auto &b : input.blocks)
          for (const auto &op : b.instructions)
            for (const auto &operand : op.operands)
              if (operand.kind == MirOperandKind::Move)
                if (auto path = fieldPath(operand.place);
                    path && !path->second.empty() &&
                    !movedFields.contains(*path)) {
                  auto *flag = ir.CreateAlloca(ir.getInt1Ty());
                  ir.CreateStore(ir.getFalse(), flag);
                  movedFields.emplace(*path, flag);
                }
      formsAddress = std::ranges::any_of(input.blocks, [&](const auto &b) {
        return std::ranges::any_of(b.instructions, [&](const auto &op) {
          return procedural::registersStorage(input, op);
        });
      });
      memory.proceduralIndex = [this](llvm::Value *outside,
                                      DefinedFailureOutcome outcome) {
        proceduralIndex(outside, outcome);
      };
      memory.markedLoan = [this](llvm::Value *marked) { markedLoan(marked); };
      // Every slot the borrow lowering may leave holding the marker is
      // tested on every load, decided before any block is emitted.
      for (const auto &b : input.blocks)
        for (const auto &op : b.instructions)
          if (!op.tombstone && op.kind == MirInstructionKind::Borrow &&
              op.loan && !op.result)
            if (const auto *formed = input.findLoan(*op.loan);
                formed && !formed->referenceSelection &&
                !fieldPublication(*formed).matched())
              memory.markable(*op.loan);
      memory.resolveRaw = [&](llvm::Value *pointer, const SemanticType &type,
                              llvm::Value *offset, bool isSigned) {
        // A raw access, a nested index's guard below a pointer's referent, or
        // the address of a part of the referent (Storage::Derive). During a
        // terminator `stage` still names an earlier row: a terminator only
        // reads its operand, at its own position (row 0), as the evaluator
        // does once it leaves the block's instructions.
        const MirInstruction *row = terminating ? nullptr : stage;
        if (!terminating &&
            (!stage ||
             !(session.procedural()->localAccess(*stage) ||
               (session.procedural()->isMacro() &&
                (procedural::indexGuard(input, *stage) ||
                 (procedural::registersStorage(input, *stage) &&
                  procedural::derivedAddress(
                      *input.findPlace(stage->operands.at(0).place))))))))
          throw BackendUnsupportedError("unadmitted procedural pointer use");
        const MirInstructionId site = row ? row->id : 0;
        ProceduralFrame frame(ir, failureDestination,
                              session.procedural()->frame(address));
        // Forming the address of a part of the referent checks no lifetime.
        // An index guard reads its place: only an address that registers
        // storage is formed.
        const bool forming =
            row && procedural::registersStorage(input, *row);
        // The address of the referent itself (&*p, &p[i]): the evaluator's
        // resolvePointer answers it, and its AddressOf projects an element
        // pointer's array again (macro_abi::resolveFormingWhole).
        const bool whole =
            forming && row->operands.size() == 1 &&
            input.findPlace(row->operands.front().place)->projections.size() ==
                1;
        if (offset) {
          llvm::Value *args[] = {
              ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::Advance)),
              ir.CreatePtrToInt(pointer, ir.getInt64Ty()), offset};
          pointer = ir.CreateIntToPtr(
              frame.service(0, args,
                            ir.getInt64((forming ? macro_abi::advanceForming
                                                 : 0) |
                                        (4 + 2 * isSigned)),
                            nullptr, current->id, site),
              ir.getPtrTy());
        }
        // Only a destination reached through the pointer is written; a
        // reference bound to the referent reads its place.
        const bool writesThrough =
            row && row->destination &&
            std::ranges::any_of(
                input.findPlace(*row->destination)->projections,
                [](const auto &part) {
                  return part.kind == MirProjectionKind::RawDereference ||
                         part.kind == MirProjectionKind::RawIndex;
                });
        // A member access already resolved and charged its pointer path
        // where the evaluator does (ProceduralWork::path).
        const bool cleanup =
            row && row->kind == MirInstructionKind::CleanupBeforeAssign &&
            row->replacementCleanup &&
            row->replacementCleanup->requiresActiveCleanup;
        // A member read's probe, or an access before() already resolved
        // and charged, writes nothing: only the store's own unresolved
        // access is the write (ProceduralWork::writeThrough).
        const bool charged = work && work->resolvedPointer();
        const bool write =
            writesThrough && !charged && !(work && work->readsDestination);
        llvm::Value *args[] = {
            ir.getInt64(static_cast<uint64_t>(
                cleanup ? macro_abi::Storage::ResolveCleanup
                : row && row->kind == MirInstructionKind::CleanupBeforeAssign
                    ? macro_abi::Storage::Resolve
                : write ? macro_abi::Storage::ResolveWrite
                        : macro_abi::Storage::Resolve)),
            ir.CreatePtrToInt(pointer, ir.getInt64Ty()),
            ir.getInt64(session.procedural()->elementKey(type))};
        if (!forming &&
            !macro_abi::resolveSizeFits(session.layouts().get(type).size))
          throw BackendUnsupportedError("procedural access too large");
        // A negative index below the referent: the evaluator fails while
        // locating, so the access charges no path (1 | resolveNegative).
        // Forming the address of a part of the referent checks no lifetime.
        // A cleanup's resolve keeps the replaced object's extent, which its
        // checks find ended, however its path was charged.
        auto *access =
            charged ? ir.getInt64(
                          forming ? 1 | macro_abi::resolveForming |
                                        (whole ? macro_abi::resolveFormingWhole
                                               : 0)
                          : cleanup
                              ? 1 | session.layouts().get(type).size << 1
                              : 1)
            : forming
                ? throw std::logic_error("unresolved procedural address")
                : ir.CreateSelect(
                      work && row ? work->negativeRaw(*row) : ir.getFalse(),
                      ir.getInt64(1 | macro_abi::resolveNegative),
                      ir.getInt64(session.layouts().get(type).size << 1));
        auto *resolved =
            frame.service(0, args, access, nullptr, current->id, site);
        // The replaced object's cleanup projects from the pointer's
        // designator, as the evaluator's does: the whole referent's, or for
        // a part of it the path before() extended from that designator.
        if (cleanup && row->destination &&
            input.findPlace(*row->destination)->projections.size() == 1)
          frame.setReplacementPath(frame.textAnswer());
        // The address of the referent itself (&*p, &p[i]) is the designator
        // the host answers: the pointer the access resolved, or for an
        // element whose array no longer projects, a plain address.
        return ir.CreateIntToPtr(resolved, ir.getPtrTy());
      };
      work.emplace(session, ir, failureDestination, address, input, memory,
                   thisAddress, values);
      work->constants = &globals;
      bodyWork = &*work;
      if (session.procedural()->isMacro())
        for (const auto &place : input.places)
          if (place.root == MirPlaceRootKind::Symbol &&
              session.procedural()->addressHoldingConstants().contains(
                  place.symbol))
            memory.rebaseConstant(place.symbol, [&work, symbol = place.symbol] {
              return work->constantStorage(symbol);
            });
      work->enter(abi, parameters, receiverType ? &*receiverType : nullptr);
    }
    if (asyncFrame) {
      ir.CreateBr(blocks.at(asyncFrame->frame.initialBlock));
      // State 0's initialization allocated its storage where it ran; every
      // resumption must reach that storage, so it belongs to the entry.
      for (auto &staged : llvm::make_early_inc_range(*asyncStart))
        if (llvm::isa<llvm::AllocaInst>(staged))
          staged.moveBefore(entry->getFirstInsertionPt());
      llvm::IRBuilder<>(entry).CreateBr(blocks.at(input.entry));
    } else {
      ir.CreateBr(blocks.at(input.entry));
    }

    // RPO ensures ordinary SSA definitions precede their uses. Loop headers
    // already have PHIs, whose backedge inputs are completed by predecessor
    // emission.
    std::set<MirBlockId> visited;
    std::vector<MirBlockId> order;
    std::function<void(MirBlockId)> visit = [&](MirBlockId id) {
      if (!id || !visited.insert(id).second)
        return;
      const auto &term = input.findBlock(id)->terminator;
      visit(term.target);
      visit(term.elseTarget);
      for (const auto &target : term.switchTargets)
        visit(target.target);
      order.push_back(id);
    };
    visit(input.entry);
    std::reverse(order.begin(), order.end());
    for (auto id : order) {
      current = input.findBlock(id);
      ir.SetInsertPoint(blocks.at(id));
      // Constant execution stops at the first checked failure. The
      // request already holds its origin. Application unwinding, including
      // any secondary failure during cleanup, does not run in this profile.
      if (work && session.procedural()->isMacro() && current->activeFailure) {
        ir.CreateRet(ir.getFalse());
        continue;
      }
      if (auto *debug = session.debugInfo(); debug && id != input.entry)
        debug->point(ir, {id, 0, false, true}, values);
      for (const auto &row : current->instructions) {
        if (auto *debug = session.debugInfo()) {
          debug->point(ir, {id, row.id, false}, values);
          debug->location(ir, address, id, row.id);
          // Selected move construction can consume a place without a Move
          // operand. End its value location, never its lexical scope.
          if (row.constructorKind == ConstructorKind::Move)
            for (const auto &operand : row.operands)
              if (const auto *place = input.findPlace(operand.place))
                debug->endLocal(ir, *place);
        }
        if (work && !current->activeFailure) {
          // Charges in before() that resolve a pointer belong to this row.
          stage = &row;
          work->before(id, row);
        }
        instruction(row, work && !current->activeFailure ? &*work : nullptr);
        if (ir.GetInsertBlock()->empty() ||
            !ir.GetInsertBlock()->back().isTerminator())
          trackMovedFields(row), vacateMoved(row);
        if (work && session.procedural()->isMacro() &&
            !current->activeFailure &&
            (ir.GetInsertBlock()->empty() ||
             !ir.GetInsertBlock()->back().isTerminator())) {
          auto *field = constructor &&
                                row.kind == MirInstructionKind::Initialize &&
                                row.constructorInitializer && row.destination &&
                                input.findPlace(*row.destination)->root ==
                                    MirPlaceRootKind::This
                            ? memory.address(*row.destination)
                            : nullptr;
          work->after(id, row, row.result ? values.at(*row.result) : nullptr,
                      field);
        }
        if (auto *debug = session.debugInfo())
          debug->point(ir, {id, row.id, true}, values);
      }
      if (auto *debug = session.debugInfo()) {
        debug->point(ir, {id, 0, false}, values);
        debug->location(ir, address, id, 0);
      }
      // The evaluator stops at the originating checked instruction.
      // Its propagation-only continuation never consumes another step.
      terminating = true;
      if (session.procedural() && !current->activeFailure &&
          (ir.GetInsertBlock()->empty() ||
           !ir.GetInsertBlock()->back().isTerminator())) {
        work->finish(*current);
      }
      terminator(*current);
      terminating = false;
    }
    for (const auto &block : input.blocks)
      if (!visited.contains(block.id)) {
        ir.SetInsertPoint(blocks.at(block.id));
        ir.SetCurrentDebugLocation({});
        ir.CreateUnreachable();
      }
  }
};

const MirClassInstance *Bodies::owner(MirBodyAddress address) {
  const auto &program = session.mir();
  if (address.kind == MirBodyKind::FieldInitializers)
    return program.findClassInstance(address.owner);
  if (address.kind == MirBodyKind::Constructor)
    return program.findClassInstance(
        program.findConstructorInstance(address.owner)->owner);
  if (address.kind == MirBodyKind::Destructor)
    return program.findClassInstance(
        program.findDestructorInstance(address.owner)->owner);
  if (address.kind == MirBodyKind::Function) {
    const auto *target = program.findFunctionInstance(address.owner);
    if (target->owner && !target->staticMember)
      return program.findClassInstance(*target->owner);
  }
  return nullptr;
}
FunctionAbi Bodies::signature(MirBodyAddress address) {
  const auto &program = session.mir();
  if (address.kind == MirBodyKind::HostedStartup)
    return hostedEntryAbi(session);
  if (address.kind == MirBodyKind::Function) {
    const auto &target = *program.findFunctionInstance(address.owner);
    return session.abi().gti(target.returnType, target.parameterTypes,
                             target.mayRaiseDefinedFailure, owner(address),
                             target.tracksCaller);
  }
  if (address.kind == MirBodyKind::Constructor) {
    const auto &target = *program.findConstructorInstance(address.owner);
    return session.abi().gti(SemanticType::Void, target.parameterTypes,
                             target.mayRaiseDefinedFailure, true);
  }
  if (address.kind == MirBodyKind::Destructor) {
    const auto &target = *program.findDestructorInstance(address.owner);
    return session.abi().gti(SemanticType::Void, {},
                             target.mayRaiseDefinedFailure, true);
  }
  if (address.kind == MirBodyKind::Lambda) {
    const auto &target = *program.findLambda(address.owner);
    return session.abi().gti(target.returnType, target.parameterTypes,
                             !target.body.failureRecords.empty(),
                             !target.captureTypes.empty());
  }
  const auto &body = *findMirBody(program, address);
  return session.abi().gti(body.returnType, {},
                           address.kind != MirBodyKind::HostedStartup &&
                               !body.failureRecords.empty(),
                           owner(address));
}
llvm::Function *Bodies::function(MirBodyAddress address) {
  const auto key = std::pair(address.kind, address.owner);
  if (const auto found = functions.find(key); found != functions.end())
    return found->second;
  llvm::Function *output = nullptr;
  if (address.kind == MirBodyKind::Function)
    output = session.abi().declareFunction(address.owner);
  else if (address.kind == MirBodyKind::HostedStartup) {
    const auto plan = hostedEntryAbi(session);
    output =
        llvm::Function::Create(plan.type, llvm::GlobalValue::ExternalLinkage,
                               "main", session.module());
    plan.applyTo(*output);
    session.requireDefinition(*output);
  } else if (address.kind == MirBodyKind::Module ||
             address.kind == MirBodyKind::Lambda ||
             address.kind == MirBodyKind::Constructor ||
             address.kind == MirBodyKind::Destructor ||
             address.kind == MirBodyKind::FieldInitializers ||
             address.kind == MirBodyKind::StaticFieldInitializers ||
             address.kind == MirBodyKind::ThreadLocalInitializer) {
    const auto plan = signature(address);
    if (const auto name = session.procedural()
                              ? std::string{}
                              : session.program().packageSymbol(address);
        !name.empty()) {
      output =
          llvm::Function::Create(plan.type, llvm::GlobalValue::ExternalLinkage,
                                 name, session.module());
      plan.applyTo(*output);
      functions.emplace(key, output);
      return output;
    }
    output = llvm::Function::Create(
        plan.type, llvm::GlobalValue::InternalLinkage,
        session.privateSymbol(address), session.module());
    plan.applyTo(*output);
    session.requireDefinition(*output);
  } else
    throw BackendUnsupportedError("LLVM body kind is not implemented");
  if (address.kind == MirBodyKind::Constructor)
    applyCodegenAttributes(*output, session.mir()
                                        .findConstructorInstance(address.owner)
                                        ->codegenAttributes);
  else if (address.kind == MirBodyKind::Destructor)
    applyCodegenAttributes(
        *output,
        session.mir().findDestructorInstance(address.owner)->codegenAttributes);
  functions.emplace(key, output);
  session.recordBody(address, *output);
  if (auto *debug = session.debugInfo();
      debug && address.kind == MirBodyKind::Lambda)
    debug->registerLambdaBody(address, *output);
  if (auto *debug = session.debugInfo();
      debug && (address.kind == MirBodyKind::Constructor ||
                address.kind == MirBodyKind::Destructor))
    debug->registerLifecycleBody(address, *output);
  if (auto *debug = session.debugInfo();
      debug && address.kind == MirBodyKind::HostedStartup)
    debug->registerHostedStartupBody(address, *output);
  return output;
}
void Bodies::body(MirBodyAddress address) {
  const auto &input = *findMirBody(session.mir(), address);
  const auto plan = signature(address);
  if (address.kind == MirBodyKind::Function) {
    const auto &declaration =
        *session.mir().findFunctionInstance(address.owner);
    if (declaration.definitionKind != MirDefinitionKind::Source)
      return;
    if (declaration.async) {
      asyncBody(address);
      return;
    }
  }
  if (address.kind == MirBodyKind::Lambda &&
      session.mir().findLambda(address.owner)->async) {
    asyncBody(address);
    return;
  }
  const auto parameters = parameterPlan(session.mir(), address, input);
  const auto *lambda = address.kind == MirBodyKind::Lambda
                           ? session.mir().findLambda(address.owner)
                           : nullptr;
  const auto *classOwner = owner(address);
  std::optional<SemanticType> receiverType;
  if (classOwner)
    receiverType = classOwner->type;
  else if (lambda && !lambda->captureTypes.empty())
    receiverType = lambda->type;
  auto *output = function(address);
  auto *definition = output;
  if (session.procedural() && session.procedural()->isMacro()) {
    definition = llvm::Function::Create(
        output->getFunctionType(), llvm::GlobalValue::InternalLinkage,
        output->getName() + ".body", session.module());
    plan.applyTo(*definition);
    emitProceduralGate(session, *output, *definition, address, input, plan,
                       receiverType ? &*receiverType : nullptr);
  }
  if (auto *debug = session.debugInfo())
    debug->begin(address, *output);
  Body emission(
      session, failures, dispatch, lifetimes, threadLocals, *definition,
      address, input, plan, parameters.concrete.lanes,
      parameters.concrete.packs, parameters.sourceBindings, globals, callables,
      threads, [&](MirBodyAddress target) { return function(target); },
      [&](MirBodyAddress target) { return signature(target); }, classOwner,
      address.kind == MirBodyKind::Constructor
          ? session.mir().findConstructorInstance(address.owner)
          : nullptr,
      lambda, std::move(receiverType));
  if (address.kind == MirBodyKind::Function &&
      coldTerminalFailureBody(
          *session.mir().findFunctionInstance(address.owner), plan, *output)) {
    output->addFnAttr(llvm::Attribute::Cold);
    output->addFnAttr(llvm::Attribute::NoInline);
  }
}
// Draft RFC 0015: an async function or lambda is two native functions. Its call
// symbol is the ramp, with the function's ordinary private ABI: it allocates
// the frame, moves each argument into the frame storage its resume body
// reads, runs the resume body until it first suspends or completes, and
// returns the task over the frame. The resume body is `void(ptr frame)`; the
// frame header names it, so a waker resumes a frame without knowing its
// function. No coroutine intrinsics are involved.
void Bodies::asyncBody(MirBodyAddress address) {
  const AsyncBodyKey key(address.kind, address.owner);
  if (asyncLayouts.contains(key))
    return;
  const auto &program = session.mir();
  const auto *instance = address.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(address.owner)
                             : nullptr;
  const auto *lambda = address.kind == MirBodyKind::Lambda
                           ? program.findLambda(address.owner)
                           : nullptr;
  if (!(instance ? instance->async.has_value() &&
                       instance->definitionKind == MirDefinitionKind::Source
                 : lambda && lambda->async))
    throw std::logic_error("LLVM async body is no lowered async function");
  const auto &async = instance ? *instance->async : *lambda->async;
  // A child frame's size is its callee's frame size: lay out every callee
  // this frame places inline first. MIR proves inline placements acyclic.
  if (!asyncInProgress.insert(key).second)
    throw std::logic_error("LLVM inline async frames form a cycle");
  for (const auto &slot : async.frame.slots)
    if (slot.kind == MirAsyncSlotKind::ChildFrame)
      asyncBody(slot.callee);
  const auto &input = instance ? instance->body : lambda->body;
  const auto parameters = parameterPlan(program, address, input);
  if (!parameters.concrete.packs.empty() ||
      (instance && instance->tracksCaller))
    throw BackendUnsupportedError(
        "LLVM async frame requires a function without packs or caller "
        "location");
  const auto *classOwner = owner(address);
  std::optional<SemanticType> receiverType;
  if (instance && classOwner && instance->owner && !instance->staticMember)
    receiverType = classOwner->type;
  else if (lambda && !lambda->captureTypes.empty())
    // A closure is its async lambda's receiver: the frame keeps its address.
    receiverType = lambda->type;
  auto &context = session.context();
  auto *pointer = session.layouts().pointer();
  auto *resumeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {pointer}, false);
  const auto name = "__gti_native_v1_resume_" + asyncSymbolSuffix(address);
  if (session.module().getNamedValue(name))
    throw std::logic_error("LLVM async resume symbol collision");
  auto *resume = llvm::Function::Create(
      resumeType, llvm::GlobalValue::InternalLinkage, name, session.module());
  resume->addParamAttr(0, llvm::Attribute::NonNull);
  session.requireDefinition(*resume);
  if (auto *debug = session.debugInfo())
    debug->beginAsyncResume(address, *resume);
  const FunctionAbi resumeAbi{.type = resumeType};
  Body emission(
      session, failures, dispatch, lifetimes, threadLocals, *resume, address,
      input, resumeAbi, parameters.concrete.lanes, parameters.concrete.packs,
      parameters.sourceBindings, globals, callables, threads,
      [&](MirBodyAddress target) { return function(target); },
      [&](MirBodyAddress target) { return signature(target); },
      receiverType ? classOwner : nullptr, nullptr, lambda, receiverType,
      &async, &asyncLayouts);
  const auto &frame = emission.asyncEmission();

  asyncLayouts.emplace(key, frame.layout);
  asyncInProgress.erase(key);

  auto *ramp = function(address);
  const auto plan = signature(address);
  if (ramp->getFunctionType() != plan.type)
    throw std::logic_error("LLVM async ramp differs from its declared ABI");
  // The resume function runs the async function's own source body.
  resume->setMetadata("gti.source", ramp->getMetadata("gti.source"));
  emitAsyncRamp(*ramp, plan, parameters.concrete.lanes, frame, *resume, false);
  // A call MIR places inline (`MirAsyncPlacement::Inline`) enters through
  // the inline ramp: the same entry with the caller's child-frame storage
  // as one more, last, argument, and no allocation.
  if (inlineCallees.contains(key)) {
    auto *inlineRamp = asyncInlineRamp(session, address, plan.type);
    if (!inlineRamp->empty())
      throw std::logic_error("LLVM inline async ramp is already defined");
    FunctionAbi inlinePlan = plan;
    inlinePlan.type = inlineRamp->getFunctionType();
    inlinePlan.applyTo(*inlineRamp);
    inlineRamp->addParamAttr(plan.type->getNumParams(),
                             llvm::Attribute::NonNull);
    session.requireDefinition(*inlineRamp);
    emitAsyncRamp(*inlineRamp, plan, parameters.concrete.lanes, frame, *resume,
                  true);
  }
}

void Bodies::emitAsyncRamp(llvm::Function &ramp, const FunctionAbi &plan,
                           std::span<const ParameterLane> lanes,
                           const AsyncFrameEmission &frame,
                           llvm::Function &resume, bool inlineStorage) {
  auto &context = session.context();
  auto *pointer = session.layouts().pointer();
  llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", &ramp));
  Memory memory(
      session, ir,
      [](const MirDropType &) -> llvm::Function * {
        throw std::logic_error("LLVM async ramp has no cleanup");
      },
      [](llvm::Value *, llvm::Value *, const SemanticType &) {
        throw std::logic_error("LLVM async ramp has no relocation");
      },
      [](llvm::Value *, DefinedFailureOutcome) {
        throw std::logic_error("LLVM async ramp has no checked operation");
      });
  llvm::Value *frameAddress = nullptr;
  if (inlineStorage) {
    // The caller's child-frame storage, sized and aligned for this frame.
    frameAddress = ramp.getArg(static_cast<unsigned>(plan.parameters.size()));
  } else {
    frameAddress =
        memory.allocateStorage(frame.layout.size, frame.layout.alignment);
    auto *exhausted =
        llvm::BasicBlock::Create(context, "async.exhausted", &ramp);
    auto *allocated = llvm::BasicBlock::Create(context, "async.frame", &ramp);
    ir.CreateCondBr(ir.CreateIsNull(frameAddress), exhausted, allocated);
    ir.SetInsertPoint(exhausted);
    // Frame exhaustion has no task to report to; it ends the process.
    ir.CreateCall(
        declareRuntimeService(session, RuntimeService::ContractTerminate));
    ir.CreateUnreachable();
    ir.SetInsertPoint(allocated);
  }
  const auto header = [&](unsigned index) {
    return ir.CreateStructGEP(frame.layout.header, frameAddress, index);
  };
  auto *null = llvm::ConstantPointerNull::get(pointer);
  ir.CreateStore(&resume, header(AsyncFrameLayout::resumeIndex));
  ir.CreateStore(null, header(AsyncFrameLayout::nextIndex));
  ir.CreateStore(null, header(AsyncFrameLayout::waiterIndex));
  ir.CreateStore(ir.getInt32(0), header(AsyncFrameLayout::stateIndex));
  ir.CreateStore(ir.getInt8(0), header(AsyncFrameLayout::doneIndex));
  // std.async's fields start empty: no request, not parked, no group.
  ir.CreateStore(ir.getInt8(0), header(AsyncFrameLayout::flagsIndex));
  ir.CreateStore(ir.getInt8(0), header(AsyncFrameLayout::parkIndex));
  // Whether the take must leave the storage to its owner frame.
  ir.CreateStore(ir.getInt8(inlineStorage ? 1 : 0),
                 header(AsyncFrameLayout::storageIndex));
  ir.CreateStore(null, header(AsyncFrameLayout::waitIndex));
  ir.CreateStore(ir.getInt64(0), header(AsyncFrameLayout::waitTokenIndex));
  ir.CreateStore(null, header(AsyncFrameLayout::siblingIndex));
  ir.CreateStore(ir.getInt64(0), header(AsyncFrameLayout::groupIndex));
  llvm::Value *resultDestination = nullptr;
  const auto &program = session.mir();
  for (std::size_t index = 0; index < plan.parameters.size(); ++index) {
    const auto &parameter = plan.parameters[index];
    auto *argument = ramp.getArg(static_cast<unsigned>(index));
    switch (parameter.channel) {
    case AbiChannel::ResultDestination:
      resultDestination = argument;
      break;
    case AbiChannel::FailureDestination:
      // Failures inside the frame are contained there; the ramp never fails.
      break;
    case AbiChannel::Receiver:
      if (!frame.receiverOffset)
        throw std::logic_error("LLVM async ramp lost its receiver slot");
      ir.CreateStore(argument,
                     ir.CreateConstInBoundsGEP1_64(ir.getInt8Ty(), frameAddress,
                                                   *frame.receiverOffset));
      break;
    case AbiChannel::Argument: {
      if (parameter.sourceIndex >= lanes.size() ||
          parameter.sourceIndex >= frame.parameterOffsets.size())
        throw std::logic_error("LLVM async ramp argument exceeds its lanes");
      const auto &type = lanes[parameter.sourceIndex].type;
      const auto layout = session.layouts().get(type);
      auto *target = ir.CreateConstInBoundsGEP1_64(
          ir.getInt8Ty(), frameAddress,
          frame.parameterOffsets[parameter.sourceIndex]);
      if (addressValue(program, type) && parameter.indirect) {
        // The argument object becomes the frame's: relocate, never copy.
        if (needsHierarchyTransfer(program, type))
          ir.CreateCall(lifetimes.generatedRelocation(type),
                        {target, argument});
        else
          ir.CreateMemCpy(target, llvm::MaybeAlign(layout.alignment), argument,
                          llvm::MaybeAlign(layout.alignment), layout.size);
        break;
      }
      llvm::Value *value = argument;
      if (parameter.indirect)
        value = ir.CreateLoad(layout.storage, argument);
      if (type == SemanticType::Bool && value->getType()->isIntegerTy(1))
        value = ir.CreateZExt(value, ir.getInt8Ty());
      ir.CreateStore(value, target);
      break;
    }
    default:
      throw std::logic_error("LLVM async ramp has a foreign ABI channel");
    }
  }
  ir.CreateCall(resume.getFunctionType(), &resume, {frameAddress});
  if (resultDestination) {
    ir.CreateStore(frameAddress, resultDestination);
    if (plan.statusResult)
      ir.CreateRet(ir.getTrue());
    else
      ir.CreateRetVoid();
  } else if (plan.statusResult || !ramp.getReturnType()->isPointerTy()) {
    throw std::logic_error("LLVM async ramp lost its task result channel");
  } else {
    ir.CreateRet(frameAddress);
  }
}

void Bodies::lower(const LlvmAdmissionPlan &admission) {
  threadLocals.allocate(globals);
  llvm::IRBuilder<> constants(session.context());
  Scalars scalars(
      session, constants,
      [](llvm::Value *, DefinedFailureOutcome) {
        throw std::logic_error(
            "LLVM static datum cannot perform runtime checking");
      },
      globals);
  const auto &mir = session.mir();
  const auto *module = findMirBody(mir, {MirBodyKind::Module, 0});
  const auto &steps = mir.programInitializationPlan().steps;
  // Declare all storage roots first so initializers can refer to each other,
  // including a compiler-generated backing array later in the source plan.
  for (const auto &step : steps) {
    const auto layout =
        session.layouts().get(module->findPlace(step.storagePlace)->type);
    const auto &storage = session.program().compiledModuleStorage();
    const auto shared = storage.find(step.symbol);
    auto *global = new llvm::GlobalVariable(
        session.module(), layout.storage, false,
        shared == storage.end() ? llvm::GlobalValue::InternalLinkage
                                : llvm::GlobalValue::WeakODRLinkage,
        llvm::Constant::getNullValue(layout.storage),
        shared == storage.end()
            ? "__gti_native_v1_g" + std::to_string(step.symbol)
            : shared->second);
    global->setAlignment(llvm::Align(layout.alignment));
    globals.emplace(step.symbol, global);
  }
  for (const auto &step : steps) {
    if (!step.dataConstant)
      continue;
    const auto &type = module->findPlace(step.storagePlace)->type;
    auto *initial = scalars.constant(*step.dataConstant, type);
    const auto layout = session.layouts().get(type);
    if (session.dataLayout().getTypeAllocSize(initial->getType()) !=
        layout.size)
      throw std::logic_error(
          "LLVM global initializer differs from its sealed extent");
    auto *&global = globals.at(step.symbol);
    if (global->getValueType() == initial->getType()) {
      global->setInitializer(initial);
      continue;
    }
    // Some aggregate constants use typed fragments to retain relocations
    // within byte-congruent storage. Opaque-pointer uses survive the swap.
    auto *replacement =
        new llvm::GlobalVariable(session.module(), initial->getType(), false,
                                 global->getLinkage(), initial);
    replacement->takeName(global);
    replacement->setAlignment(global->getAlign());
    global->replaceAllUsesWith(replacement);
    global->eraseFromParent();
    global = replacement;
  }
  // A package object that reads a named constant defines it as well. Give
  // both definitions one name so the linker keeps a single object.
  if (const auto *package = session.options().packageCode;
      package && !package->producer && !package->symbols.empty())
    for (const auto &step : steps) {
      const auto *symbol = session.program().findSymbol(step.symbol);
      auto *global = globals.at(step.symbol);
      if (!symbol || !global->hasInternalLinkage())
        continue;
      if (const auto name = sharedConstantSymbol(*symbol, step, *global);
          package->symbols.contains(name)) {
        global->setName(name);
        global->setLinkage(llvm::GlobalValue::WeakODRLinkage);
      }
    }
  declareNativeCStorage(session, globals);
  lifetimes.prepareProgramStorage(globals);
  if (auto *base = session.options().baseDefinitions)
    for (auto address : admission.requiredBodies())
      for (const auto &block : findMirBody(session.mir(), address)->blocks)
        for (const auto &stage : block.instructions)
          if (const auto owned = dynamicOwnerAllocation(session.mir(), stage))
            base->owned.insert(*owned);
  std::vector<MirBodyAddress> emitted;
  for (auto address : admission.requiredBodies())
    if (!session.options().replacement ||
        session.options().replacement->emits(address))
      emitted.push_back(address);
  for (auto address : emitted)
    static_cast<void>(function(address));
  std::vector<MirNativeCallbackAdapterId> callbacks;
  for (auto address : emitted)
    for (const auto &block : findMirBody(session.mir(), address)->blocks)
      for (const auto &stage : block.instructions)
        if (!stage.tombstone) {
          // A private body's address can escape the object. Keep these bodies
          // source-backed until native and recipe code share a code identity.
          if (session.program().compiledModuleProducer() &&
              (stage.functionPointerFunctionTarget ||
               stage.functionPointerLambdaTarget ||
               stage.nativeCallbackAdapter ||
               stage.dispatch == CallDispatch::Virtual))
            throw BackendUnsupportedError(
                "native module closure requires shared function-address or "
                "virtual dispatch identity");
          if (stage.nativeCallbackAdapter)
            callbacks.push_back(*stage.nativeCallbackAdapter);
        }
  emitNativeCCallbacks(session, failures, callbacks);
  const auto noteInlineCallees =
      [&](const std::optional<MirAsyncFunction> &async) {
        if (async)
          for (const auto &slot : async->frame.slots)
            if (slot.kind == MirAsyncSlotKind::ChildFrame)
              inlineCallees.emplace(slot.callee.kind, slot.callee.owner);
      };
  for (const auto &instance : session.mir().functionInstances())
    noteInlineCallees(instance.async);
  for (const auto &lambda : session.mir().lambdaInstances())
    noteInlineCallees(lambda.async);
  for (auto address : emitted)
    body(address);
  if (session.options().replacement)
    return;
  for (const auto &binding : session.program().compiledScalarBindings()) {
    if (binding.imported)
      continue;
    const auto &target = *session.mir().findFunctionInstance(binding.function);
    const auto outer =
        session.abi().gti(target.returnType, target.parameterTypes, true);
    const auto inner =
        session.abi().gti(target.returnType, target.parameterTypes,
                          target.mayRaiseDefinedFailure);
    if (session.module().getNamedValue(binding.symbol))
      throw std::logic_error("compiled scalar symbol collision");
    auto *wrapper =
        llvm::Function::Create(outer.type, llvm::GlobalValue::ExternalLinkage,
                               binding.symbol, session.module());
    outer.applyTo(*wrapper);
    applyCodegenAttributes(*wrapper, binding.codegenAttributes);
    session.requireDefinition(*wrapper);
    llvm::IRBuilder<> ir(
        llvm::BasicBlock::Create(session.context(), "entry", wrapper));
    std::vector<llvm::Value *> arguments;
    for (std::size_t index = 0; index < outer.parameters.size(); ++index)
      if (target.mayRaiseDefinedFailure ||
          (inner.resultDestination && outer.resultDestination == index) ||
          outer.parameters[index].channel == AbiChannel::Argument)
        arguments.push_back(wrapper->getArg(index));
    auto *call = ir.CreateCall(
        function({MirBodyKind::Function, binding.function}), arguments);
    inner.applyTo(*call);
    if (target.mayRaiseDefinedFailure) {
      // Both contracts have the same scalar status/result/failure channels.
      // Propagate the original failure record without rebuilding its origin.
      ir.CreateRet(call);
    } else {
      if (outer.resultDestination && !inner.resultDestination)
        ir.CreateStore(call, wrapper->getArg(*outer.resultDestination));
      ir.CreateRet(ir.getTrue());
    }
  }
  if (session.program().embeddingPlan()) {
    // Data-only modules have storage but no executable initializer.
    const MirBodyAddress init{MirBodyKind::Module, 0};
    const auto *body = session.program().findBody(init);
    emitEmbedding(session, failures,
                  body && body->role == LoweredBodyRole::DataOnly
                      ? nullptr
                      : function(init));
  }
  emitAsyncReport();
  emitCompiledMir(session, globals);
}

// What a failure report needs to list pending awaits (RFC 0015 question 16):
// `gti_async_report_v1`, one row per emitted async body with the location of
// each suspend state's await, and an entry that calls the scheduler's
// completion hook with a report request. Nothing reads it until a failure, so
// frames carry no pointer to it; the report finds a frame's row by resume
// function.
void Bodies::emitAsyncReport() {
  auto *pending = session.module().getNamedGlobal(asyncReportPlaceholder);
  if (!pending)
    return;
  auto &context = session.context();
  auto *pointer = session.layouts().pointer();
  const auto &program = session.mir();
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  const auto constant = [&](llvm::Constant *value, const char *name) {
    return new llvm::GlobalVariable(session.module(), value->getType(), true,
                                    llvm::GlobalValue::PrivateLinkage, value,
                                    name);
  };
  std::map<std::string, llvm::Constant *> texts;
  const auto text = [&](const std::string &value) -> llvm::Constant * {
    auto &bytes = texts[value];
    if (!bytes)
      bytes =
          constant(llvm::ConstantDataArray::getString(context, value, false),
                   "gti.async.text");
    return llvm::ConstantStruct::get(
        session.abi().textView(),
        {bytes, llvm::ConstantInt::get(i64, value.size())});
  };
  auto *awaitType =
      llvm::StructType::get(context, {session.abi().textView(), i64});
  auto *rowType = llvm::StructType::get(
      context, {pointer, session.abi().textView(), pointer, i64});
  std::vector<llvm::Constant *> rows;
  std::optional<HirFunctionInstanceId> hook;
  for (const auto &[key, layout] : asyncLayouts) {
    const MirBodyAddress address{key.first, (key.second)};
    const auto *instance = key.first == MirBodyKind::Function
                               ? program.findFunctionInstance(address.owner)
                               : nullptr;
    const auto *lambda = instance ? nullptr : program.findLambda(address.owner);
    const auto &async = instance ? *instance->async : *lambda->async;
    const auto &body = instance ? instance->body : lambda->body;
    hook = async.completionTarget;
    std::string name = "<lambda>";
    if (instance)
      name = session.program()
                 .findFunctionDeclaration(instance->declaration)
                 ->qualifiedName;
    std::vector<llvm::Constant *> awaits;
    for (const auto &state : async.frame.states) {
      const auto location =
          std::find_if(body.awaitLocations.begin(), body.awaitLocations.end(),
                       [&](const MirAwaitLocation &row) {
                         return row.await == state.await;
                       });
      if (location == body.awaitLocations.end())
        throw std::logic_error("LLVM async state lost its await location");
      awaits.push_back(llvm::ConstantStruct::get(
          awaitType, {text(program.failureMetadata()
                               .findSource(location->sourceUnit)
                               ->logicalName),
                      llvm::ConstantInt::get(
                          i64, static_cast<std::uint64_t>(location->line))}));
    }
    auto *table = llvm::ArrayType::get(awaitType, awaits.size());
    rows.push_back(llvm::ConstantStruct::get(
        rowType,
        {session.module().getFunction("__gti_native_v1_resume_" +
                                      asyncSymbolSuffix(address)),
         text(name),
         awaits.empty() ? static_cast<llvm::Constant *>(
                              llvm::ConstantPointerNull::get(pointer))
                        : constant(llvm::ConstantArray::get(table, awaits),
                                   "gti.async.awaits"),
         llvm::ConstantInt::get(i64, awaits.size())}));
  }
  llvm::Constant *description = llvm::ConstantPointerNull::get(pointer);
  if (hook) {
    const auto &target = *program.findFunctionInstance(*hook);
    const auto signature = session.abi().gti(
        target.returnType, target.parameterTypes, target.mayRaiseDefinedFailure,
        false, target.tracksCaller);
    auto *report = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false),
        llvm::GlobalValue::InternalLinkage, "__gti_native_v1_async_report",
        session.module());
    report->addFnAttr(llvm::Attribute::Cold);
    report->addFnAttr(llvm::Attribute::NoInline);
    session.requireDefinition(*report);
    llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", report));
    // No frame's header: all zero but `group`, which no member has.
    auto *header = session.layouts().asyncFrame(SemanticType::Void).header;
    auto *request = ir.CreateAlloca(header);
    ir.CreateStore(llvm::Constant::getNullValue(header), request);
    ir.CreateStore(
        ir.getInt64(std::numeric_limits<std::uint64_t>::max()),
        ir.CreateStructGEP(header, request, AsyncFrameLayout::groupIndex));
    auto *waker = ir.CreateAlloca(
        session.layouts().get(target.parameterTypes.front()).storage);
    ir.CreateStore(request, waker);
    std::vector<llvm::Value *> arguments;
    for (const auto &parameter : signature.parameters)
      arguments.push_back(
          parameter.channel == AbiChannel::Argument
              ? waker
              : ir.CreateAlloca(session.abi().failureChannel()));
    // A failure here ends the listing: the original report still prints.
    auto *call = ir.CreateCall(
        signature.type, session.abi().declareFunction(target.id), arguments);
    signature.applyTo(*call);
    ir.CreateRetVoid();
    auto *table = llvm::ArrayType::get(rowType, rows.size());
    description = constant(llvm::ConstantStruct::getAnon(
                               {llvm::ConstantInt::get(i32, 1),
                                llvm::ConstantInt::get(i32, 0), report,
                                constant(llvm::ConstantArray::get(table, rows),
                                         "gti.async.functions"),
                                llvm::ConstantInt::get(i64, rows.size())}),
                           "gti.async.report");
  }
  pending->replaceAllUsesWith(description);
  pending->eraseFromParent();
}
#if defined(GTI_LLVM_C04_MIR_EVALUATION)
void Bodies::lowerEvaluation(std::span<const MirBodyAddress> bodies,
                             bool fixedCallBoundaries) {
  for (auto address : bodies) {
    auto *output = function(address);
    // Keep the controlled baseline separate from ordinary pipeline decisions.
    if (fixedCallBoundaries)
      output->addFnAttr(llvm::Attribute::NoInline);
    output->setUWTableKind(llvm::UWTableKind::Sync);
  }
  for (auto address : bodies)
    body(address);
}
#endif
} // namespace

void lowerScalarProgram(Session &session, const LlvmAdmissionPlan &admission) {
  Bodies(session, admission).lower(admission);
}

void lowerProceduralProgram(Session &session) {
  const auto &plan = *session.procedural();
  Bodies(session, plan).lowerHelpers(plan.bodies());
}

#if defined(GTI_LLVM_C04_MIR_EVALUATION)
void lowerC04Evaluation(Session &session, const LlvmAdmissionPlan &admission,
                        std::span<const HirFunctionInstanceId> functions,
                        bool fixedCallBoundaries,
                        C04EvaluationProfile profile) {
  const auto bodies =
      validateC04Evaluation(session, admission, functions, profile);
  Bodies(session, admission).lowerEvaluation(bodies, fixedCallBoundaries);
}
#endif

} // namespace lang::native_llvm
