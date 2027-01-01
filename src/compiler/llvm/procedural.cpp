#include "procedural.h"
#include "../procedural_mir_queries.h"
#include "abi.h"
#include "body.h"
#include "failure.h"
#include "parameter_packs.h"
#include "payloads.h"
#include "placement.h"
#include "places.h"
#include <llvm/IR/IntrinsicInst.h>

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
  locate(block, op.id, proceduralFailure(op, outcome.code));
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
// The failure is recorded already; the body only returns.
llvm::BasicBlock *ProceduralFrame::stopped() {
  if (!stop) {
    stop = llvm::BasicBlock::Create(ir.getContext(), "stopped",
                                    ir.GetInsertBlock()->getParent());
    llvm::IRBuilder<>(stop).CreateRet(ir.getFalse());
  }
  return stop;
}
// Keep the exact charge points in native control flow, but emit the
// update and cold failure record only once per module. The operation
// itself stays in its caller. This helper has no worker or host imports.
void ProceduralFrame::account(MirBlockId block, MirInstructionId op,
                              llvm::Value *work, Limit limit) {
  auto *body = ir.GetInsertBlock()->getParent();
  auto *module = body->getParent();
  auto *fn = module->getFunction("gti.budget");
  if (!fn) {
    auto *word = ir.getInt64Ty();
    auto *signature = llvm::FunctionType::get(
        ir.getInt1Ty(), {ir.getPtrTy(), word, word, word, word, word}, false);
    fn = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage,
                                "gti.budget", module);
    auto bb = [&](const char *name) {
      return llvm::BasicBlock::Create(ir.getContext(), name, fn);
    };
    llvm::IRBuilder<> b(bb("entry"));
    Request req{b, fn->getArg(0)};
    auto *steps = req.read(Steps), *ceiling = req.read(StepLimit);
    auto *cost = fn->getArg(1), *kind = fn->getArg(2);
    auto *total = b.CreateAdd(steps, cost);
    auto *fail = bb("budget.exhausted"), *ok = bb("budget.ok");
    b.CreateCondBr(b.CreateICmpULT(b.CreateSub(ceiling, steps), cost), fail,
                   ok);
    b.SetInsertPoint(ok);
    req.write(Steps, total);
    b.CreateRet(b.getTrue());
    b.SetInsertPoint(fail);
    auto *bulk = b.CreateOr(b.CreateICmpEQ(kind, b.getInt64(FieldBudget)),
                            b.CreateICmpEQ(kind, b.getInt64(PathBudget)));
    auto *dispatch = b.CreateICmpEQ(kind, b.getInt64(DispatchBudget));
    // Failed dispatch consumes the first unavailable step. Only runs
    // with consecutive instruction IDs are grouped below.
    auto *available = b.CreateSub(ceiling, steps);
    req.write(Steps,
              b.CreateSelect(dispatch, b.CreateAdd(ceiling, b.getInt64(1)),
                             b.CreateSelect(bulk, steps, ceiling)));
    req.write(Owner, fn->getArg(3));
    req.write(Block, fn->getArg(4));
    req.write(Instruction,
              b.CreateSelect(dispatch, b.CreateAdd(fn->getArg(5), available),
                             fn->getArg(5)));
    req.write(Detail, kind);
    req.set(Failure,
            static_cast<unsigned>(ConstantEvaluationFailure::ResourceLimit));
    b.CreateRet(b.getFalse());
  }
  auto *success =
      ir.CreateCall(fn, {request, work, ir.getInt64(limit), ir.getInt64(owner),
                         ir.getInt64(block), ir.getInt64(op)});
  auto *next = llvm::BasicBlock::Create(ir.getContext(), "budget.next", body);
  ir.CreateCondBr(success, next, stopped());
  dispatchEnd = limit == DispatchBudget ? next : nullptr;
  dispatchCall = limit == DispatchBudget ? success : nullptr;
  ir.SetInsertPoint(next);
}
void ProceduralFrame::debit(MirBlockId block, MirInstructionId op, size_t work,
                            Limit limit) {
  if (work)
    debit(block, op, ir.getInt64(work), limit);
}
void ProceduralFrame::debit(MirBlockId block, MirInstructionId op,
                            llvm::Value *work, Limit limit) {
  if (auto *number = llvm::dyn_cast<llvm::ConstantInt>(work);
      number && number->isZero())
    return;
  account(block, op, work, limit);
}
void ProceduralFrame::refuseCall(MirBlockId block, MirInstructionId op,
                                 ConstantEvaluationFailure failure) {
  locate(block, op, failure);
  ir.CreateRet(ir.getFalse());
}
void ProceduralFrame::observeLayout(size_t index) {
  if (index)
    Request{ir, request}.set(NativeLayout, index);
}
void ProceduralFrame::enter(MirBlockId entry) {
  Request req{ir, request};
  stopIf(ir.CreateICmpUGE(req.read(Depth), req.read(DepthLimit)), entry, 0,
         DepthBudget);
}
ProceduralWork::ProceduralWork(Session &s, llvm::IRBuilder<> &builder,
                               llvm::Value *request, MirBodyAddress id,
                               const MirBody &body, Places &memory,
                               llvm::Value *self,
                               const std::vector<llvm::Value *> &operands)
    : session(s), ir(builder), plan(*s.procedural()), address(id), body(body),
      memory(memory), operands(operands), budget(ir, request, plan.frame(id)),
      self(self) {
  if (!plan.isMacro())
    return;
  scratch =
      ir.CreateIntToPtr(Request{ir, request}.read(Scratch), ir.getPtrTy());
  tracked = plan.trackedLocals(body);
}
// Take, destroy and an initializing write give a local a new generation;
// plain assignment does not. A reference or address formed from a local
// records the generation it observed, so a later use through it fails
// exactly where the evaluator finds its designator stale. The capture
// node is free: it changes neither the selected count nor any charge.
llvm::Value *ProceduralWork::captureLocal(const MirPlace &place,
                                          llvm::Value *base, bool reference) {
  if (!place.projections.empty() &&
      place.projections.front().kind == MirProjectionKind::PackElement)
    return base;
  if (!tracked.contains(place.binding))
    return base;
  auto [root, type] = memory.rootOf(place);
  if (!root)
    return base;
  llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(Storage::Capture)),
                         ir.CreatePtrToInt(root, ir.getInt64Ty()),
                         ir.getInt64(session.layouts().get(type).size |
                                     (reference ? captureReference : 0))};
  return budget.root(rootWords(session, ir, memory, place))
      .service(0, args, base, nullptr, block, op);
}
void ProceduralWork::recordShape(const MirPlace &place, size_t prefix,
                                 const SemanticType &array, llvm::Value *path,
                                 llvm::Value *referent) {
  // A reference to an array element records the array's shape, as forming
  // the element's address does, so an address formed through the reference
  // is that element: it compares, subtracts and steps as one, and forming
  // it charges the array's own path as the evaluator's does. Every array
  // the place selects an element of is recorded, registered by its
  // element's path, as ArrayElement's is.
  if (array.kind != SemanticType::Array || array.arguments.size() != 1)
    return;
  const auto &element = array.arguments.front();
  const auto key = plan.elementKey(element);
  const auto width = session.layouts().get(element).size;
  if (!key || array.arrayLength > UINT32_MAX || !width ||
      width > macro_abi::maxElementWidth)
    return;
  auto *held = ir.CreateLoad(ir.getInt64Ty(), slot(1));
  ir.CreateStore(path, slot(1));
  // Through a reference or loan the array is the referent's: the host
  // roots it there when it knows the referent (Storage::Local). Below a
  // pointer it is rooted where the pointer's referent resolved
  // (Storage::Derive), as forming the element's address roots it.
  llvm::Value *cell;
  if (procedural::derivedAddress(place)) {
    // The array's address only: the pointer's referent resolved where the
    // reference was designated (referent, the resolve's answer; the place
    // has no other dereference), so addressing the array again resolves,
    // checks and charges nothing.
    if (!referent)
      throw std::logic_error("procedural shape below a pointer lost its "
                             "resolved referent");
    auto *resolved = ir.CreateIntToPtr(referent, ir.getPtrTy());
    auto hook =
        std::exchange(memory.resolveRaw,
                      [resolved](llvm::Value *, const SemanticType &,
                                 llvm::Value *, bool) { return resolved; });
    auto *array = memory.addressPrefix(place.id, prefix);
    memory.resolveRaw = std::move(hook);
    cell = budget.storage(Storage::Derive, block, op, array, key);
  } else {
    cell = budget.root(addressRootWords(session, ir, memory, place))
               .storage(Storage::Local, block, op,
                        memory.addressPrefix(place.id, prefix), key);
  }
  ir.CreateStore(held, slot(1));
  llvm::Value *shape[] = {
      ir.getInt64(static_cast<uint64_t>(Storage::ArrayShape)),
      ir.CreatePtrToInt(cell, ir.getInt64Ty()), ir.getInt64(0)};
  budget.service(0, shape,
                 ir.getInt64(macro_abi::arrayShape(array.arrayLength, width)),
                 nullptr, block, op);
}
// A constant whose value holds addresses holds zero at those positions in
// the image (Scalars::zeroAddresses). The first use of the constant in a
// request (or of a constant that addresses it) has the host copy the image
// into memory the request owns (Storage::HolderCopy) and writes there the
// designator the host gives each address, formed as `&target.path` forms it
// in a macro, so it is rooted, bounds-checked and read-only as that address
// is. The evaluator restores the same addresses when it reads such a
// constant (mir_constant_evaluator.cpp importAddress); each read charges
// what that import does (chargeRead). A worker serves a single request
// (procedural_worker.cpp serve), the fill flag and the copy's address live
// in the request's scratch, and the copy ends with the request's host
// storage, so no designator of another request is ever read.
void ProceduralWork::fillAddresses(const std::vector<SymbolId> &holders) {
  const auto &mir = plan.mir();
  auto *fn = ir.GetInsertBlock()->getParent();
  for (const auto holder : holders) {
    auto *storage = findMirConstantStorage(mir, holder);
    const auto *value = procedural::dataConstant(mir, holder);
    if (!constants || !constants->contains(holder) || !storage || !value)
      throw std::logic_error("procedural constant lost its native storage");
    auto *image = constants->at(holder);
    // The pointer positions of the holder's value, with their addresses.
    std::vector<std::tuple<uint64_t, const ConstantStorageAddress *,
                           const SemanticType *>>
        positions;
    auto walk = [&](auto &self, const ConstantValue &part,
                    const SemanticType &type, uint64_t offset) -> void {
      const auto *aggregate = std::get_if<ConstantAggregateValue>(&part);
      if (!aggregate || !aggregate->value)
        return;
      const auto &node = *aggregate->value;
      if (node.staticAddress) {
        positions.emplace_back(offset, &*node.staticAddress, &type);
        return;
      }
      if (node.kind == ConstantAggregateKind::Array &&
          type.kind == SemanticType::Array) {
        const auto stride = session.layouts().get(type.arguments.at(0)).stride;
        for (size_t i = 0; i < node.elements.size(); ++i)
          self(self, node.elements[i], type.arguments.at(0),
               offset + i * stride);
        return;
      }
      if (node.kind == ConstantAggregateKind::Object &&
          type.kind == SemanticType::Class) {
        const auto &owner = session.layouts().instance(type);
        const auto layout = session.layouts().get(type);
        for (const auto &field : owner.declaredFields) {
          const auto selected =
              std::ranges::find_if(node.fields, [&](const auto &item) {
                return item.symbol == field.symbol;
              });
          if (selected == node.fields.end())
            throw std::logic_error("procedural constant lost a field");
          self(self, selected->value, field.type,
               offset + layout.fieldOffsets.at(
                            session.layouts().fieldIndex(type, field.symbol)));
        }
        return;
      }
      if (node.kind == ConstantAggregateKind::PayloadEnum &&
          type.kind == SemanticType::Enum) {
        const auto *payload = mir.findPayloadEnum(type);
        if (!payload || node.variant >= payload->variants.size())
          throw std::logic_error("procedural constant lost its payload");
        const auto &layout = session.layouts().payload(type);
        const auto *variant =
            session.dataLayout().getStructLayout(layout.variants[node.variant]);
        for (size_t i = 0; i < node.elements.size(); ++i)
          self(self, node.elements[i],
               payload->variants[node.variant].payloadTypes.at(i),
               offset + layout.type.fieldOffsets.at(layout.payloadIndex) +
                   variant->getElementOffset(i));
        return;
      }
      if (!constantAddressDependencies(part).empty())
        throw BackendUnsupportedError(
            "procedural constant address outside a field or element");
    };
    walk(walk, *value, storage->type, 0);

    auto *flag = slot(plan.fillSlot(holder));
    auto *fill = llvm::BasicBlock::Create(ir.getContext(), "fill", fn);
    auto *done = llvm::BasicBlock::Create(ir.getContext(), "filled", fn);
    ir.CreateCondBr(ir.CreateIsNull(ir.CreateLoad(ir.getInt64Ty(), flag)), fill,
                    done);
    ir.SetInsertPoint(fill);
    ir.CreateStore(ir.getInt64(1), flag);
    llvm::Value *copy[] = {
        ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::HolderCopy)),
        ir.CreatePtrToInt(image, ir.getInt64Ty()),
        ir.CreatePtrToInt(holderTable(holder), ir.getInt64Ty())};
    auto *answer = budget.service(0, copy, ir.getInt64(0), nullptr, block, op);
    ir.CreateStore(answer, slot(plan.copySlot(holder)));
    auto *global = ir.CreateIntToPtr(answer, ir.getPtrTy());
    for (const auto &[offset, address, type] : positions) {
      const auto resolved = resolveMirConstantAddress(mir, *address, *type);
      if (!resolved || resolved->erased ||
          !constants->contains(address->symbol))
        throw std::logic_error("procedural constant address lost its target");
      auto *target = constantStorage(address->symbol);
      const auto &root = *resolved->types.front();
      const uint64_t rootSize = session.layouts().get(root).size;
      if (address->symbol > UINT32_MAX || rootSize >= (uint64_t{1} << 30))
        throw BackendUnsupportedError("unsupported procedural constant root");
      const auto words = std::pair<llvm::Value *, llvm::Value *>{
          ir.getInt64(address->symbol | rootSize << 32 | macro_abi::rootSymbol),
          target};
      // The target's path, as path() forms it for a constant's place, and
      // the byte offset it selects.
      llvm::Value *path = ir.getInt64(0);
      uint64_t at = 0;
      for (size_t i = 0; i < address->path.size(); ++i) {
        const auto &part = address->path[i];
        const auto &container = *resolved->types[i];
        if (part.field) {
          path = budget.project(block, op, path, plan.fieldCount(part.field),
                                plan.fieldPosition(part.field) + 1);
          at += session.layouts().get(container).fieldOffsets.at(
              session.layouts().fieldIndex(container, part.field));
        } else {
          path = ir.CreateAdd(path, ir.getInt64(1));
          at += session.layouts().get(*resolved->types[i + 1]).stride *
                part.index;
        }
      }
      auto *place = ir.CreateConstGEP1_64(ir.getInt8Ty(), target, at);
      const auto &referent = *resolved->referent;
      if (type->kind == SemanticType::Reference) {
        // A stored reference's carrier: the referent's address and its path,
        // as a constructor publishes a reference field (storeFieldPath).
        auto *carrier = ir.CreateConstGEP1_64(ir.getInt8Ty(), global, offset);
        ir.CreateStore(place, carrier);
        ir.CreateStore(
            path, ir.CreateStructGEP(session.layouts().proceduralReference(),
                                     carrier, 1));
        continue;
      }
      // An element's array is designated with the element's index on its
      // path, as `&array[i]` locates it (path(): an index adds one).
      budget.setReplacementPath(
          address->arrayOffset ? ir.CreateAdd(path, ir.getInt64(1)) : path);
      llvm::Value *cell = nullptr;
      if (address->arrayOffset) {
        // An element: the array's designator, then the element of it, as
        // `&array[i]` forms it.
        const auto &array = *resolved->types.back();
        const auto width = session.layouts().get(referent).size;
        if (array.kind != SemanticType::Array ||
            array.arrayLength > UINT32_MAX ||
            width > macro_abi::maxElementWidth || !width)
          throw BackendUnsupportedError(
              "unsupported procedural fixed array extent");
        auto *base =
            budget.root(words).storage(macro_abi::Storage::Static, block, op,
                                       place, plan.elementKey(referent));
        llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(
                                   macro_abi::Storage::ArrayElement)),
                               ir.CreatePtrToInt(base, ir.getInt64Ty()),
                               ir.getInt64(*address->arrayOffset)};
        cell = budget.service(
            0, args,
            ir.getInt64(macro_abi::arrayShape(array.arrayLength, width)),
            nullptr, block, op);
        // Forming `&array[i]` charges a step the evaluator's import does
        // not (importAddress charges the path, already counted).
      } else {
        cell = ir.CreatePtrToInt(
            budget.root(words).storage(
                macro_abi::Storage::Static, block, op, place,
                plan.elementKey(referent) |
                    uint64_t(session.layouts().get(referent).size) << 32 |
                    uint64_t(!address->path.empty()) << 63 |
                    procedural::formedDesignator),
            ir.getInt64Ty());
      }
      ir.CreateStore(ir.CreateIntToPtr(cell, ir.getPtrTy()),
                     ir.CreateConstGEP1_64(ir.getInt8Ty(), global, offset));
    }
    ir.CreateBr(done);
    ir.SetInsertPoint(done);
  }
}
llvm::Value *ProceduralWork::constantStorage(SymbolId symbol) {
  if (!constants || !constants->contains(symbol))
    throw std::logic_error("procedural constant lost its native storage");
  auto *image = constants->at(symbol);
  if (!plan.addressHoldingConstants().contains(symbol))
    return image;
  // Before its fill the copy is the image: an access no fill preceded
  // reads zero where an address would be, never another request's memory.
  auto *copy = ir.CreateLoad(ir.getInt64Ty(), slot(plan.copySlot(symbol)));
  return ir.CreateSelect(ir.CreateIsNull(copy), image,
                         ir.CreateIntToPtr(copy, ir.getPtrTy()));
}
llvm::GlobalVariable *ProceduralWork::holderTable(SymbolId holder) {
  if (auto found = holderTables.find(holder); found != holderTables.end())
    return found->second;
  const auto &mir = plan.mir();
  const auto *value = procedural::dataConstant(mir, holder);
  const auto &type = findMirConstantStorage(mir, holder)->type;
  struct Entry {
    uint64_t offset, key, cost;
    std::vector<SymbolId> targets;
  };
  std::vector<Entry> entries;
  auto targetsOf = [](auto &self, const ConstantValue &part,
                      std::vector<SymbolId> &into) -> void {
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&part);
    if (!aggregate || !aggregate->value)
      return;
    const auto &node = *aggregate->value;
    if (node.kind == ConstantAggregateKind::StaticAddress) {
      into.push_back(node.staticAddress->symbol);
      return;
    }
    for (const auto &element : node.elements)
      self(self, element, into);
    for (const auto &field : node.fields)
      self(self, field.value, into);
  };
  auto walk = [&](auto &self, const ConstantValue &part,
                  const SemanticType &partType, uint64_t offset) -> void {
    const auto cost = procedural::importCost(part);
    if (!cost)
      return;
    Entry entry{offset, plan.costKey(partType), cost, {}};
    if (!entry.key)
      throw std::logic_error("procedural constant part has no read key");
    targetsOf(targetsOf, part, entry.targets);
    entries.push_back(std::move(entry));
    const auto &node = *std::get<ConstantAggregateValue>(part).value;
    if (node.kind == ConstantAggregateKind::Array &&
        partType.kind == SemanticType::Array) {
      const auto stride =
          session.layouts().get(partType.arguments.at(0)).stride;
      for (size_t i = 0; i < node.elements.size(); ++i)
        self(self, node.elements[i], partType.arguments.at(0),
             offset + i * stride);
    } else if (node.kind == ConstantAggregateKind::Object &&
               partType.kind == SemanticType::Class) {
      const auto &owner = session.layouts().instance(partType);
      const auto layout = session.layouts().get(partType);
      for (const auto &field : owner.declaredFields) {
        const auto selected =
            std::ranges::find_if(node.fields, [&](const auto &item) {
              return item.symbol == field.symbol;
            });
        if (selected != node.fields.end())
          self(self, selected->value, field.type,
               offset + layout.fieldOffsets.at(session.layouts().fieldIndex(
                            partType, field.symbol)));
      }
    } else if (node.kind == ConstantAggregateKind::PayloadEnum &&
               partType.kind == SemanticType::Enum) {
      const auto *payload = mir.findPayloadEnum(partType);
      if (!payload || node.variant >= payload->variants.size())
        throw std::logic_error("procedural constant lost its payload");
      const auto &layout = session.layouts().payload(partType);
      const auto *variant =
          session.dataLayout().getStructLayout(layout.variants[node.variant]);
      for (size_t i = 0; i < node.elements.size(); ++i)
        self(self, node.elements[i],
             payload->variants[node.variant].payloadTypes.at(i),
             offset + layout.type.fieldOffsets.at(layout.payloadIndex) +
                 variant->getElementOffset(i));
    }
  };
  walk(walk, *value, type, 0);
  std::ranges::sort(entries, {},
                    [](const Entry &e) { return std::pair{e.offset, e.key}; });
  const auto layout = session.layouts().get(type);
  std::vector<uint64_t> words{layout.size, layout.alignment, entries.size(), 0};
  std::vector<uint64_t> targets;
  for (const auto &entry : entries) {
    const auto first = targets.size() / macro_abi::holderTarget;
    for (const auto target : entry.targets) {
      const auto &value = *procedural::dataConstant(mir, target);
      targets.insert(targets.end(),
                     {plan.storageSlot(target), procedural::valueNodes(value),
                      procedural::valueUnits(value)});
    }
    words.insert(words.end(), {entry.offset, entry.key, entry.cost, first,
                               targets.size() / macro_abi::holderTarget});
  }
  words[3] = targets.size() / macro_abi::holderTarget;
  words.insert(words.end(), targets.begin(), targets.end());
  auto *data = llvm::ConstantDataArray::get(session.context(), words);
  auto *table =
      new llvm::GlobalVariable(session.module(), data->getType(), true,
                               llvm::GlobalValue::PrivateLinkage, data,
                               "gti.constant.table." + std::to_string(holder));
  table->setAlignment(llvm::Align(8));
  holderTables.emplace(holder, table);
  return table;
}
void ProceduralWork::chargeRead(const MirPlace &place, llvm::Value *address,
                                const SemanticType &type) {
  if (chargesRead(place, type))
    chargeIndirectRead(address, type);
}
bool ProceduralWork::chargesRead(const MirPlace &place,
                                 const SemanticType &type) const {
  if (!chargesReads(type))
    return false;
  // A local, or a constant that holds no address, read without passing
  // through a pointer or reference is never inside a copy.
  const bool indirect =
      place.root == MirPlaceRootKind::Value ||
      place.root == MirPlaceRootKind::Loan ||
      place.root == MirPlaceRootKind::This ||
      std::ranges::any_of(place.projections, [](const auto &part) {
        return part.kind == MirProjectionKind::Dereference ||
               part.kind == MirProjectionKind::RawDereference ||
               part.kind == MirProjectionKind::RawIndex;
      });
  return indirect || (place.root == MirPlaceRootKind::Symbol &&
                      plan.addressHoldingConstants().contains(place.symbol));
}
const SemanticType *ProceduralWork::prefixType(const MirPlace &place,
                                               size_t length) const {
  if (length == place.projections.size())
    return &place.type;
  for (const auto &candidate : body.places)
    if (procedural::samePrefixRoot(candidate, place) &&
        candidate.projections.size() == length &&
        std::equal(candidate.projections.begin(), candidate.projections.end(),
                   place.projections.begin()))
      return &candidate.type;
  // A field's declared type, from the shorter prefix.
  if (length && place.projections[length - 1].kind == MirProjectionKind::Field)
    if (const auto *owner = prefixType(place, length - 1);
        owner && owner->kind == SemanticType::Class)
      for (const auto &field :
           session.layouts().instance(*owner).declaredFields)
        if (field.symbol == place.projections[length - 1].field)
          return &field.type;
  if (length == 0 && place.root == MirPlaceRootKind::Symbol)
    if (const auto *storage = findMirConstantStorage(plan.mir(), place.symbol))
      return &storage->type;
  return nullptr;
}
void ProceduralWork::chargeIndirectRead(llvm::Value *address,
                                        const SemanticType &type) {
  if (!plan.isMacro() || plan.addressHoldingConstants().empty())
    return;
  const auto key = plan.costKey(type);
  if (!key)
    return;
  llvm::Value *args[] = {
      ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::ChargeRead)),
      ir.CreatePtrToInt(address, ir.getInt64Ty()), ir.getInt64(key)};
  budget.service(0, args, ir.getInt64(0), nullptr, block, op);
}
llvm::Value *ProceduralWork::slot(size_t index) {
  if (!scratch || index >= plan.scratchSize())
    throw std::logic_error("missing procedure work slot");
  return ir.CreateConstGEP1_64(ir.getInt64Ty(), scratch, index);
}
// Visit only the active alternative. Inactive payload bytes can be
// uninitialized and must never supply nested discriminants.
llvm::Value *ProceduralWork::exact(const SemanticType &type,
                                   llvm::Value *storage, bool heap) {
  llvm::Value *count = ir.getInt64(1);
  if (heap && type.kind == SemanticType::StringView)
    return ir.CreateAdd(
        count,
        ir.CreateExtractValue(
            ir.CreateLoad(session.layouts().get(type).storage, storage), 1));
  if (type.kind == SemanticType::Array) {
    if (!type.arrayLength)
      return count;
    auto &element = type.arguments.front();
    if (!heap && !addressValue(plan.mir(), type)) {
      auto *child = exact(element, nullptr);
      return ir.CreateAdd(count,
                          ir.CreateMul(ir.getInt64(type.arrayLength), child));
    }
    // Payload tags are data-dependent. Visit live elements without
    // expanding a source-specified extent into that many IR blocks.
    auto *entry = ir.GetInsertBlock();
    auto *fn = entry->getParent();
    auto *loop = llvm::BasicBlock::Create(ir.getContext(), "work.element", fn);
    auto *done = llvm::BasicBlock::Create(ir.getContext(), "work.end", fn);
    ir.CreateBr(loop);
    ir.SetInsertPoint(loop);
    auto *index = ir.CreatePHI(ir.getInt64Ty(), 2);
    auto *total = ir.CreatePHI(ir.getInt64Ty(), 2);
    index->addIncoming(ir.getInt64(0), entry);
    total->addIncoming(count, entry);
    auto *ptr = ir.CreateGEP(session.layouts().get(type).storage, storage,
                             {ir.getInt64(0), index});
    auto *next = ir.CreateAdd(total, exact(element, ptr, heap));
    auto *step = ir.CreateAdd(index, ir.getInt64(1));
    index->addIncoming(step, ir.GetInsertBlock());
    total->addIncoming(next, ir.GetInsertBlock());
    ir.CreateCondBr(ir.CreateICmpULT(step, ir.getInt64(type.arrayLength)), loop,
                    done);
    ir.SetInsertPoint(done);
    return next;
  }
  if (type.kind == SemanticType::Reference)
    return exact(type.arguments.at(0), storage);
  // The evaluator measures a raw pointer stored in an allocation as a node
  // holding its offset.
  if (measuring && type.kind == SemanticType::RawPointer)
    return ir.getInt64(2);
  if (type.kind == SemanticType::Class && !plan.isHandle(type)) {
    for (auto &owner : plan.mir().classInstances())
      if (owner.type == type) {
        for (auto &field : owner.declaredFields) {
          auto *pointer = ir.CreateStructGEP(
              session.layouts().get(type).storage, storage,
              session.layouts().fieldIndex(type, field.symbol));
          count = ir.CreateAdd(count, field.type.kind == SemanticType::Reference
                                          ? ir.getInt64(1)
                                          : exact(field.type, pointer, heap));
        }
        return count;
      }
    throw std::logic_error("missing procedural work layout");
  }
  if (type.kind != SemanticType::Enum)
    return count;
  auto *payload = plan.mir().findPayloadEnum(type);
  if (!payload)
    return count;
  auto &layout = session.layouts().payload(type);
  auto *tag =
      ir.CreateLoad(ir.getInt32Ty(), payloadTagAddress(ir, layout, storage));
  auto *start = ir.GetInsertBlock();
  auto *fn = start->getParent();
  auto *done = llvm::BasicBlock::Create(ir.getContext(), "work.done", fn);
  auto *select = ir.CreateSwitch(tag, done, payload->variants.size());
  ir.SetInsertPoint(done);
  auto *total = ir.CreatePHI(ir.getInt64Ty(), payload->variants.size() + 1);
  total->addIncoming(count, start);
  for (size_t v = 0; v < payload->variants.size(); ++v) {
    auto &fields = payload->variants[v].payloadTypes;
    if (fields.empty())
      continue;
    auto *active = llvm::BasicBlock::Create(ir.getContext(), "work.active", fn);
    select->addCase(ir.getInt32(v), active);
    ir.SetInsertPoint(active);
    auto *units = count;
    for (size_t i = 0; i < fields.size(); ++i)
      units = ir.CreateAdd(
          units, exact(fields[i],
                       payloadFieldAddress(ir, layout, storage, v, i), heap));
    total->addIncoming(units, ir.GetInsertBlock());
    ir.CreateBr(done);
  }
  ir.SetInsertPoint(done);
  return total;
}
// What the evaluator does before it enters a body, in its order: the
// receiver's check, a construction it refuses, the call depth.
void ProceduralWork::admit(const SemanticType *type) {
  if (type && address.kind == MirBodyKind::Function)
    budget.debit(0, 0, exact(*type, self), ReceiverBudget);
  if (plan.refusesConstruction(address)) {
    budget.refuseCall(body.entry, 0,
                      ConstantEvaluationFailure::UnsupportedExpression);
    ir.SetInsertPoint(
        llvm::BasicBlock::Create(ir.getContext(), "constructor.unreachable",
                                 ir.GetInsertBlock()->getParent()));
  }
  budget.enter(body.entry);
}
void emitProceduralGate(Session &session, llvm::Function &gate,
                        llvm::Function &inner, MirBodyAddress address,
                        const MirBody &body, const FunctionAbi &abi,
                        const SemanticType *receiver) {
  llvm::IRBuilder<> ir(
      llvm::BasicBlock::Create(session.context(), "entry", &gate));
  llvm::Value *request = nullptr, *self = nullptr;
  std::vector<llvm::Value *> arguments;
  for (size_t i = 0; i < abi.parameters.size(); ++i) {
    auto *argument = gate.getArg(i);
    arguments.push_back(argument);
    if (abi.parameters[i].channel == AbiChannel::FailureDestination)
      request = argument;
    else if (abi.parameters[i].channel == AbiChannel::Receiver)
      self = argument;
  }
  if (!request || arguments.size() != gate.arg_size())
    throw std::logic_error("invalid procedural gate");
  std::vector<llvm::Value *> values(body.values.size() + 1);
  Places places(session, ir, body, values, {});
  ProceduralWork(session, ir, request, address, body, places, self, values)
      .admit(receiver);
  ProceduralFrame(ir, request, session.procedural()->frame(address))
      .reserveFrame();
  auto *result = ir.CreateCall(&inner, arguments);
  abi.applyTo(*result);
  // boundProceduralFrames gives the frame back here.
  ir.CreateRet(result);
}
void ProceduralWork::enter(const FunctionAbi &abi,
                           std::span<const ParameterLane> parameters,
                           const SemanticType *type) {
  if (address.kind == MirBodyKind::Destructor ||
      (type && address.kind == MirBodyKind::Function))
    receiver = ir.CreateLoad(ir.getInt64Ty(), slot(0));
  // A macro's body is only reached through its gate, which did this.
  if (!plan.isMacro())
    admit(type);
  // The evaluator refuses some bodies as it enters them, before any
  // argument (ProceduralLowering::refusesEntry).
  if (plan.refusesEntry(address)) {
    budget.refuseCall(body.entry, 0,
                      ConstantEvaluationFailure::UnsupportedType);
    ir.SetInsertPoint(
        llvm::BasicBlock::Create(ir.getContext(), "entry.unreachable",
                                 ir.GetInsertBlock()->getParent()));
  }
  auto *fn = ir.GetInsertBlock()->getParent();
  llvm::Value *units = ir.getInt64(0);
  for (size_t i = 0; i < abi.parameters.size(); ++i) {
    auto &arg = abi.parameters[i];
    if (arg.channel != AbiChannel::Argument)
      continue;
    auto &lane = parameters[arg.sourceIndex];
    if (lane.type.kind == SemanticType::Reference) {
      auto *binding = ir.CreateAlloca(ir.getInt64Ty());
      ir.CreateStore(ir.CreateLoad(ir.getInt64Ty(), slot(2 + arg.sourceIndex)),
                     binding);
      bindings[lane.binding] = binding;
      if (plan.erasedObject(lane.type.arguments.at(0))) {
        llvm::Value *args[] = {
            ir.getInt64(static_cast<uint64_t>(Storage::ErasedNodes)),
            ir.CreateLoad(ir.getInt64Ty(), binding)};
        units = ir.CreateAdd(
            units, budget.service(0, args, nullptr, nullptr, body.entry, 0));
        continue;
      }
    }
    units = ir.CreateAdd(units, exact(lane.type, fn->getArg(i)));
  }
  budget.debit(body.entry, 0, units, ArgumentBudget);
  if (plan.refusesPackBinding(address)) {
    budget.refuseCall(body.entry, 0,
                      ConstantEvaluationFailure::UnsupportedType);
    ir.SetInsertPoint(llvm::BasicBlock::Create(
        ir.getContext(), "pack.unreachable", ir.GetInsertBlock()->getParent()));
  }
  // The ABI expands each lane. The abstract machine then binds the
  // concrete trailing pack once under its original declaration.
  auto count = std::ranges::count_if(
      parameters, [](auto &lane) { return lane.packElement.has_value(); });
  if (count)
    budget.debit(body.entry, 0, static_cast<size_t>(count), FieldBudget);
  block = body.entry;
  op = 0;
  // Every stored reference carrier starts unpublished; its publication
  // below or by a stored Borrow replaces the mark with the referent's path.
  if (address.kind == MirBodyKind::Constructor) {
    storedFields = ir.CreateAlloca(ir.getInt64Ty());
    ir.CreateStore(ir.getInt64(0), storedFields);
    const auto *ctor = plan.mir().findConstructorInstance(address.owner);
    const auto &owner = *plan.mir().findClassInstance(ctor->owner);
    for (const auto &field : owner.declaredFields)
      if (field.type.kind == SemanticType::Reference)
        ir.CreateStore(
            ir.getInt64(unpublishedPath),
            ir.CreateStructGEP(
                session.layouts().proceduralReference(),
                ir.CreateStructGEP(
                    session.layouts().get(owner.type).storage, self,
                    session.layouts().fieldIndex(owner.type, field.symbol)),
                1));
  }
  for (const auto &loan : body.loans)
    if (loan.entry) {
      MirOperand source{};
      source.place = loan.source;
      auto *selected = designate(source);
      budget.debit(block, 0, ir.CreateAnd(selected, ir.getInt64(UINT32_MAX)),
                   ValueBudget);
      loans[loan.id] = selected;
      // The evaluator reads the loan's source whole (readLocation), which
      // imports what a constant's copy holds there.
      // A reference names its referent.
      if (const auto &type = body.findPlace(loan.source)->type; chargesReads(
              type.kind == SemanticType::Reference && type.arguments.size() == 1
                  ? type.arguments.front()
                  : type)) {
        auto *where = memory.address(loan.source);
        if (type.kind == SemanticType::Reference)
          chargeIndirectRead(ir.CreateLoad(ir.getPtrTy(), where),
                             type.arguments.front());
        else
          chargeIndirectRead(where, type);
      }
      // A constructor's entry Stored loan publishes its referent's address
      // into the reference field before any row runs; its carrier takes
      // the referent's path with it, as a stored Borrow's does.
      if (loan.kind == MirLoanKind::Stored && loan.storedField)
        storeFieldPath(block, 0, loan.storedField, selected);
    }
}
// A constructor stores each field once, and the evaluator charges each
// store as the fields its receiver already holds plus one, in the order the
// stores run (writePlace and publishStoredField): an entry publication
// comes first whatever the field's place in the layout. The count is the
// frame's, so it follows whichever path the body takes.
void ProceduralWork::chargeFieldStore(MirBlockId at, MirInstructionId row) {
  auto *count = ir.CreateAdd(ir.CreateLoad(ir.getInt64Ty(), storedFields),
                             ir.getInt64(1));
  budget.debit(at, row, count, FieldBudget);
  ir.CreateStore(count, storedFields);
}
// Publishes a constructor's stored reference field: charges it as the
// evaluator's field store and writes the referent's path into its carrier.
// Every physical reference field is published so, by a stored Borrow or an
// entry Stored loan, and a carrier never holds a path word the host did
// not issue.
void ProceduralWork::storeFieldPath(MirBlockId at, MirInstructionId row,
                                    SymbolId field, llvm::Value *selected) {
  if (address.kind != MirBodyKind::Constructor)
    return;
  const auto *ctor = plan.mir().findConstructorInstance(address.owner);
  const auto &owner = *plan.mir().findClassInstance(ctor->owner);
  const auto declared =
      std::ranges::find_if(owner.declaredFields, [&](const auto &candidate) {
        return candidate.symbol == field;
      });
  if (declared == owner.declaredFields.end() ||
      declared->type.kind != SemanticType::Reference)
    return;
  const auto index = session.layouts().fieldIndex(owner.type, field);
  budget.debit(at, row, 1, ValueBudget);
  chargeFieldStore(at, row);
  auto *ptr = ir.CreateStructGEP(session.layouts().get(owner.type).storage,
                                 self, index);
  ir.CreateStore(
      selected,
      ir.CreateStructGEP(session.layouts().proceduralReference(), ptr, 1));
}
// A carrier's path word is one the host issued, never a mark left by a
// constructor that did not publish the field: that stops the request.
void ProceduralWork::unpublished(llvm::Value *word) {
  auto *fn = ir.GetInsertBlock()->getParent();
  auto *stop = llvm::BasicBlock::Create(ir.getContext(), "carrier.stop", fn);
  auto *next = llvm::BasicBlock::Create(ir.getContext(), "carrier.ok", fn);
  ir.CreateCondBr(ir.CreateICmpEQ(word, ir.getInt64(unpublishedPath)), stop,
                  next);
  ir.SetInsertPoint(stop);
  llvm::Value *args[] = {
      ir.getInt64(static_cast<uint64_t>(Storage::Unpublished)), ir.getInt64(0),
      ir.getInt64(0)};
  budget.service(0, args, nullptr, nullptr, block, op);
  ir.CreateBr(next);
  ir.SetInsertPoint(next);
}
// Every reference, borrow and address a body forms goes through here. Its
// path names the object completely: the root (a capture node for a local
// that can change generation, the caller's capture through a reference),
// every selection up to it, and the shape of every array it selects an
// element of, so the host gives two ways of forming one address one
// designator, charged alike.
llvm::Value *ProceduralWork::designate(const MirOperand &arg) {
  return path(arg, true, true, nullptr, true);
}
// Locating an inherited path is a single bulk check. Additional
// projections and reads each consume one step per selection.
llvm::Value *ProceduralWork::path(const MirOperand &arg, bool locate,
                                  bool retain, llvm::Value **selected,
                                  bool capture) {
  const auto selectLimit = ValueBudget;
  const auto inheritLimit = PathBudget;
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  llvm::Value *base = ir.getInt64(0);
  auto value = [&](MirValueId id) {
    if (auto found = values.find(id); found != values.end())
      base = found->second;
  };
  auto loan = [&](MirLoanId id) {
    if (auto found = loans.find(id); found != loans.end())
      base = found->second;
  };
  size_t length = 0;
  if (place) {
    switch (place->root) {
    case MirPlaceRootKind::Loan:
      loan(place->loan);
      break;
    case MirPlaceRootKind::Value:
      value(place->value);
      break;
    case MirPlaceRootKind::This:
      if (receiver)
        base = receiver;
      break;
    case MirPlaceRootKind::Binding:
      if (auto found = bindings.find(place->binding); found != bindings.end())
        base = ir.CreateLoad(ir.getInt64Ty(), found->second);
      else if (capture && plan.isMacro())
        base = captureLocal(*place, base, arg.kind != MirOperandKind::Address);
      break;
    case MirPlaceRootKind::Symbol: {
      auto *seen = slot(plan.storageSlot(place->symbol));
      auto *step = plan.mir().programInitializationPlan().findStepForSymbol(
          place->symbol);
      auto count = [](auto &visit, const ConstantValue &v) -> size_t {
        size_t units = 1;
        if (auto *node = std::get_if<ConstantAggregateValue>(&v)) {
          for (auto &item : node->value->elements)
            units += visit(visit, item);
          for (auto &item : node->value->fields)
            units += visit(visit, item.value);
        }
        return units;
      };
      // The first use allocates the constant in the request: the host
      // charges it and its heap units (Storage::ConstantUse).
      auto *first = ir.CreateIsNull(ir.CreateLoad(ir.getInt64Ty(), seen));
      auto *function = ir.GetInsertBlock()->getParent();
      auto *use =
          llvm::BasicBlock::Create(ir.getContext(), "constant.first", function);
      auto *used =
          llvm::BasicBlock::Create(ir.getContext(), "constant.used", function);
      ir.CreateCondBr(first, use, used);
      ir.SetInsertPoint(use);
      llvm::Value *args[] = {
          ir.getInt64(static_cast<uint64_t>(macro_abi::Storage::ConstantUse)),
          ir.getInt64(procedural::valueUnits(*step->dataConstant)),
          ir.getInt64(count(count, *step->dataConstant))};
      budget.service(0, args, ir.getInt64(0), nullptr, block, op);
      ir.CreateStore(ir.getInt64(1), seen);
      ir.CreateBr(used);
      ir.SetInsertPoint(used);
      if (const auto &holders = plan.addressHolders(place->symbol);
          !holders.empty())
        fillAddresses(holders);
      break;
    }
    case MirPlaceRootKind::Temporary:
      break;
    }
  } else if (arg.kind == MirOperandKind::Loan)
    loan(arg.loan);
  else if (arg.kind == MirOperandKind::Value)
    value(arg.value);
  auto *count = ir.CreateAnd(base, ir.getInt64(UINT32_MAX));
  if (locate)
    budget.debit(block, op, count, inheritLimit);
  size_t charged = 0;
  // A reference's or reference parameter's path carries the capture that
  // names the root the array belongs to.
  const bool shapes =
      capture && retain && plan.isMacro() && place &&
      arg.kind != MirOperandKind::Address &&
      ((place->root == MirPlaceRootKind::Binding &&
        (bindings.contains(place->binding) ||
         tracked.contains(place->binding))) ||
       (place->root == MirPlaceRootKind::Loan && loans.contains(place->loan)));
  if (place)
    for (size_t i = 0; i < place->projections.size(); ++i) {
      auto &p = place->projections[i];
      if (p.kind == MirProjectionKind::Field && plan.referenceField(p.field)) {
        // A field selects the reference shell. Dereferencing it switches
        // to the original path, not the field inside the carrier.
        auto *shell = memory.addressPrefix(place->id, i + 1);
        // The evaluator locates through the field by reading it, importing
        // the reference a constant's copy holds.
        if (locate && i + 1 < place->projections.size())
          if (const auto *field = prefixType(*place, i + 1))
            chargeIndirectRead(shell, *field);
        if (i + 1 < place->projections.size()) {
          if (place->projections[++i].kind != MirProjectionKind::Dereference)
            throw BackendUnsupportedError(
                "invalid stored reference projection");
        }
        if (locate) {
          budget.debit(block, op, i + 1 - charged, selectLimit);
          charged = i + 1;
          budget.debit(block, op, ir.CreateAdd(count, ir.getInt64(length + 1)),
                       selectLimit);
        }
        base = ir.CreateLoad(
            ir.getInt64Ty(),
            ir.CreateStructGEP(session.layouts().proceduralReference(), shell,
                               1));
        unpublished(base);
        count = ir.CreateAnd(base, ir.getInt64(UINT32_MAX));
        if (locate)
          budget.debit(block, op, ir.CreateAdd(count, ir.getInt64(1)),
                       inheritLimit);
        length = 0;
        continue;
      }
      if (i == 0 && rawFront(*place) && capture && retain && plan.isMacro() &&
          place->root == MirPlaceRootKind::Value) {
        // A reference to a pointer's referent: the evaluator locates the
        // pointer's object (the dereference's own step), and the reference
        // designates that object as the address does. Its later accesses
        // charge the object's path; forming the reference charges none.
        if (locate) {
          budget.debit(block, op, i + 1 - charged, selectLimit);
          charged = i + 1;
        }
        const auto &pointer = body.findValue(place->value)->info.type;
        llvm::Value *args[] = {
            ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
            referentPointer(*place, 0, false, designatorMembers),
            ir.getInt64(plan.regionKey(pointer.arguments.at(0)))};
        // designatorMembers: the parts below the referent a write locates,
        // which the host charges once the pointer's allocation resolves
        // (resolveCharges), where the evaluator selects them.
        // The high word has one meaning, the members below the referent
        // (Storage::Resolve). This Resolve is separate from rawPart's and
        // read()'s, which fill it themselves; here only designatorMembers
        // does, so it never combines two counts.
        const uint64_t word =
            1 | resolveDesignator | (forming ? resolveForming : 0);
        if (word >> 32)
          throw std::logic_error(
              "procedural designator resolve already carries members");
        llvm::Value *access = ir.getInt64(word);
        if (designatorMembers)
          access = ir.CreateOr(access,
                               ir.CreateOr(ir.CreateShl(designatorMembers, 32),
                                           ir.getInt64(resolveCharges)));
        // A write's negative member index below an ended referent fails at
        // the index (resolveNegative), as a read's does.
        if (designatorNegative)
          access =
              ir.CreateOr(access, ir.CreateSelect(designatorNegative,
                                                  ir.getInt64(resolveNegative),
                                                  ir.getInt64(0)));
        budget.service(0, args, access, nullptr, block, op);
        base = budget.textAnswer();
        count = ir.CreateAnd(base, ir.getInt64(UINT32_MAX));
        length = 0;
        // The access forming the reference's address resolves again
        // without charging. read() marked a borrowed referent already; every
        // other designation in the instruction (a receiver and an argument)
        // forms its own address and needs its own mark.
        if (auto marked = std::ranges::find(markedReferents, place->id);
            marked != markedReferents.end())
          markedReferents.erase(marked);
        else
          ++preResolved;
        continue;
      }
      // The evaluator locates through a raw pointer by reading the pointer,
      // importing what a constant's copy holds there (a stored reference
      // field is read above; a reference binding names its referent).
      if (locate &&
          (p.kind == MirProjectionKind::RawDereference ||
           p.kind == MirProjectionKind::RawIndex) &&
          !(i == 0 && place->root == MirPlaceRootKind::Value)) {
        if (const auto *pointer = prefixType(*place, i);
            pointer && chargesReads(*pointer))
          chargeIndirectRead(memory.addressPrefix(place->id, i), *pointer);
      }
      if (p.kind != MirProjectionKind::Dereference &&
          p.kind != MirProjectionKind::RawDereference &&
          p.kind != MirProjectionKind::RawIndex)
        ++length;
      if (!retain)
        continue;
      if (p.kind == MirProjectionKind::Field)
        base = budget.project(block, op, base, plan.fieldCount(p.field),
                              plan.fieldPosition(p.field) + 1);
      else if (p.kind == MirProjectionKind::Index &&
               place->root != MirPlaceRootKind::Symbol) {
        // A write through the resulting loan will rebuild this exact
        // array instance. A field symbol alone may be shared across sizes.
        auto prefix = std::ranges::find_if(body.places, [&](auto &candidate) {
          return procedural::samePrefixRoot(candidate, *place) &&
                 std::equal(candidate.projections.begin(),
                            candidate.projections.end(),
                            place->projections.data(), &p);
        });
        if (prefix == body.places.end() ||
            prefix->type.kind != SemanticType::Array)
          throw BackendUnsupportedError("missing fixed array projection");
        base = budget.project(block, op, base, prefix->type.arrayLength);
        if (shapes)
          recordShape(*place, i, prefix->type, base);
      } else if (p.kind == MirProjectionKind::Index ||
                 p.kind == MirProjectionKind::PackElement)
        base = ir.CreateAdd(base, ir.getInt64(1));
    }
  // A part of a pointer's referent: borrowed, named by a loan, or read
  // (read() resolves it). The host charges the parts once the pointer
  // resolves.
  const bool below = place && locate && !retain && plan.isMacro() &&
                     charged == 0 && place->projections.size() > 1 &&
                     rawFront(*place);
  const bool rawPart = below && (arg.kind == MirOperandKind::BorrowRead ||
                                 arg.kind == MirOperandKind::BorrowWrite ||
                                 arg.kind == MirOperandKind::Loan);
  // An index guard reads its place as a copy does (the evaluator's
  // readPlace).
  const bool rawRead = below && (arg.kind == MirOperandKind::Copy ||
                                 arg.kind == MirOperandKind::Move || guardRead);
  if (place && locate && place->projections.size() > charged)
    budget.debit(block, op,
                 rawPart || rawRead ? 1 : place->projections.size() - charged,
                 selectLimit);
  if (rawPart) {
    // The evaluator charges the dereference's own step and resolves the
    // pointer, where a released allocation, a destroyed owned object or an
    // index past the array fails; then it selects the parts (the host
    // charges them), finds a retired object, and reads the part, charging
    // the referent's own path. A borrow instruction's designation charges
    // that path itself.
    const auto &pointer = body.findValue(place->value)->info.type;
    // The referent's path waits for read()'s moved check, unless an index
    // below the referent may fail first (past its array), as the evaluator
    // charges the path before it finds the element missing.
    const bool defer =
        !designating &&
        std::none_of(place->projections.begin() + 1, place->projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Index;
                     });
    // aux >> 32: the members below the referent, the single count the
    // host charges (resolveCharges) or refunds (procedural_lowering.h).
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
        referentPointer(*place, place->projections.size() - 1, true),
        ir.getInt64(plan.regionKey(pointer.arguments.at(0)))};
    auto *referentAddress = budget.service(
        0, args,
        ir.CreateOr(ir.getInt64(uint64_t(place->projections.size() - 1) << 32 |
                                resolveCharges | uint64_t(designating)),
                    ir.CreateSelect(negativeBelow(*place),
                                    ir.getInt64(1 | resolveNegative),
                                    ir.getInt64(defer ? resolveDeferPath : 0))),
        nullptr, block, op);
    // read() then checks the part against moved parts of the root, as the
    // evaluator reads a passed reference's referent, which fails only
    // inside a moved part, and charges the referent's path after that.
    borrowedPart = {place, defer};
    // A reference to an element of a fixed array below the pointer records
    // the array's shape, as a reference to a local's element does, so an
    // address formed through it is that element and charges the array's
    // path from its root.
    // One dereference, the place's first part: its resolve's answer is
    // the referent every later part is addressed from.
    const bool shapesBelow =
        (arg.kind == MirOperandKind::BorrowRead ||
         arg.kind == MirOperandKind::BorrowWrite) &&
        std::none_of(place->projections.begin() + 1, place->projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Dereference ||
                              part.kind == MirProjectionKind::RawDereference;
                     });
    if (shapesBelow &&
        place->projections.back().kind == MirProjectionKind::Index)
      if (const auto *array = procedural::addressedArray(body, *place))
        branchPast(
            pastArrays(*place), [](const MirPlace &) {},
            [&] {
              // The element's designator path: the referent's, as a designator
              // resolve records it (charging nothing), then each part below it.
              llvm::Value *designator[] = {
                  ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
                  referentPointer(*place),
                  ir.getInt64(plan.regionKey(pointer.arguments.at(0)))};
              budget.service(0, designator, ir.getInt64(1 | resolveDesignator),
                             nullptr, block, op);
              llvm::Value *element = budget.textAnswer();
              for (size_t at = 1; at < place->projections.size(); ++at) {
                const auto &part = place->projections[at];
                if (part.kind == MirProjectionKind::Field) {
                  element = budget.project(block, op, element,
                                           plan.fieldCount(part.field),
                                           plan.fieldPosition(part.field) + 1);
                  continue;
                }
                const auto prefix =
                    std::ranges::find_if(body.places, [&](auto &c) {
                      return c.root == place->root && c.value == place->value &&
                             c.projections.size() == at &&
                             std::equal(c.projections.begin(),
                                        c.projections.end(),
                                        place->projections.begin());
                    });
                if (prefix == body.places.end() ||
                    prefix->type.kind != SemanticType::Array)
                  return;
                element = budget.project(block, op, element,
                                         prefix->type.arrayLength);
              }
              recordShape(*place, place->projections.size() - 1, array->type,
                          element, referentAddress);
            });
  }
  if (selected)
    *selected = base;
  return retain ? base : ir.CreateAdd(count, ir.getInt64(length));
}
llvm::Value *ProceduralWork::negativeRaw(const MirInstruction &row) {
  llvm::Value *negative = ir.getFalse();
  auto add = [&](const MirOperand &arg) {
    if (const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
        place && place->root == MirPlaceRootKind::Value && rawFront(*place))
      negative = ir.CreateOr(negative, negativeBelow(*place));
  };
  for (const auto &arg : row.operands)
    add(arg);
  if (row.receiver)
    add(*row.receiver);
  return negative;
}
// Whether a signed index below a raw place's pointer is negative.
llvm::Value *ProceduralWork::negativeBelow(const MirPlace &place) {
  llvm::Value *negative = ir.getFalse();
  for (size_t i = 1; i < place.projections.size(); ++i)
    if (const auto &part = place.projections[i];
        part.kind == MirProjectionKind::Index && part.index) {
      const auto domain =
          constantIntegerDomain(body.findValue(part.index)->info.type);
      if (domain && domain->signedValue)
        negative =
            ir.CreateOr(negative, ir.CreateIsNeg(operands.at(part.index)));
    }
  return negative;
}
bool ProceduralWork::rawFront(const MirPlace &place) {
  return place.root == MirPlaceRootKind::Value && !place.projections.empty() &&
         (place.projections.front().kind == MirProjectionKind::RawDereference ||
          place.projections.front().kind == MirProjectionKind::RawIndex);
}
// The pointer a raw place's first projection reads: p, or for p[i] the
// element pointer, formed as the access itself forms it (Storage::Advance).
llvm::Value *ProceduralWork::referentPointer(const MirPlace &place,
                                             uint64_t members, bool charges,
                                             llvm::Value *located) {
  auto *pointer = ir.CreatePtrToInt(operands.at(place.value), ir.getInt64Ty());
  const auto &front = place.projections.front();
  if (front.kind != MirProjectionKind::RawIndex)
    return pointer;
  auto *offset = front.index           ? operands.at(front.index)
                 : front.constantIndex ? ir.getInt64(*front.constantIndex)
                                       : nullptr;
  if (!offset)
    throw std::logic_error("procedural raw index lost its MIR index");
  const auto domain =
      front.index
          ? constantIntegerDomain(body.findValue(front.index)->info.type)
          : std::nullopt;
  const bool isSigned = domain && domain->signedValue;
  llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(Storage::Advance)),
                         pointer,
                         ir.CreateIntCast(offset, ir.getInt64Ty(), isSigned)};
  // located: the parts below the referent a write locates, not yet
  // charged (advanceCharges): the evaluator fails a null or released
  // pointer at the index, before it selects them, and a dead local's after
  // them; the designator's Storage::Resolve charges them once the pointer
  // resolves (resolveCharges).
  llvm::Value *aux =
      ir.getInt64(members << 32 | (charges ? advanceCharges : 0) |
                  (forming ? advanceForming : 0) | (4 + 2 * isSigned));
  if (located) {
    if (members || charges || forming)
      throw std::logic_error("procedural index carries two member counts");
    aux = ir.CreateOr(aux, ir.CreateOr(ir.CreateShl(located, 32),
                                       ir.getInt64(advanceCharges)));
  }
  // A negative index below the element fails there, even when the
  // referent has ended (advanceNegative).
  aux = ir.CreateOr(aux, ir.CreateSelect(negativeBelow(place),
                                         ir.getInt64(advanceNegative),
                                         ir.getInt64(0)));
  return budget.service(0, args, aux, nullptr, block, op);
}
std::vector<std::pair<llvm::Value *, const MirPlace *>>
ProceduralWork::pastArrays(const MirPlace &place, bool belowPointer) {
  auto prefix = [&](size_t length) {
    return std::ranges::find_if(body.places, [&](auto &candidate) {
      return candidate.root == place.root &&
             candidate.binding == place.binding &&
             candidate.loan == place.loan && candidate.value == place.value &&
             candidate.temporary == place.temporary &&
             candidate.symbol == place.symbol &&
             candidate.projections.size() == length &&
             std::equal(candidate.projections.begin(),
                        candidate.projections.end(), place.projections.begin());
    });
  };
  // The local's own parts, or a reference parameter's referent: never past
  // an owner's dereference.
  size_t at = 0;
  // Or the parts of a pointer's referent below its dereference.
  if (belowPointer) {
    if (!rawFront(place))
      return {};
    at = 1;
  } else if (!place.projections.empty() &&
             place.projections.front().kind == MirProjectionKind::Dereference) {
    auto root = prefix(0);
    if (root == body.places.end() || root->type.kind != SemanticType::Reference)
      return {};
    at = 1;
  }
  std::vector<std::pair<llvm::Value *, const MirPlace *>> past;
  for (; at < place.projections.size(); ++at) {
    const auto &part = place.projections[at];
    if (part.kind == MirProjectionKind::Dereference ||
        part.kind == MirProjectionKind::RawDereference)
      break;
    if (part.kind != MirProjectionKind::Index || !part.index)
      continue;
    auto array = prefix(at);
    if (array == body.places.end() || array->type.kind != SemanticType::Array)
      continue;
    const auto domain =
        constantIntegerDomain(body.findValue(part.index)->info.type);
    const bool signedIndex = domain && domain->signedValue;
    auto *wide =
        ir.CreateIntCast(operands.at(part.index), ir.getInt64Ty(), signedIndex);
    // A negative index fails while locating, before any check.
    auto *beyond = ir.CreateICmpUGE(wide, ir.getInt64(array->type.arrayLength));
    if (signedIndex)
      beyond = ir.CreateAnd(beyond, ir.CreateNot(ir.CreateIsNeg(wide)));
    past.emplace_back(beyond, &*array);
  }
  return past;
}
void ProceduralWork::branchPast(
    const std::vector<std::pair<llvm::Value *, const MirPlace *>> &past,
    const std::function<void(const MirPlace &)> &beyond,
    const std::function<void()> &inside) {
  if (past.empty()) {
    inside();
    return;
  }
  auto *fn = ir.GetInsertBlock()->getParent();
  auto *done = llvm::BasicBlock::Create(ir.getContext(), "past.checked", fn);
  for (const auto &[test, array] : past) {
    auto *outside = llvm::BasicBlock::Create(ir.getContext(), "past.end", fn);
    auto *within = llvm::BasicBlock::Create(ir.getContext(), "past.in", fn);
    ir.CreateCondBr(test, outside, within);
    ir.SetInsertPoint(outside);
    beyond(*array);
    ir.CreateBr(done);
    ir.SetInsertPoint(within);
  }
  inside();
  ir.CreateBr(done);
  ir.SetInsertPoint(done);
}
llvm::Value *ProceduralWork::projectionCost(const MirOperand &arg,
                                            llvm::Value *work) {
  // A negative index fails conversion while locating the slot. The
  // ordinary checked GEP rejects it, without projecting a value first.
  if (const auto *place = arg.place ? body.findPlace(arg.place) : nullptr)
    for (const auto &projection : place->projections)
      if (projection.kind == MirProjectionKind::Index && projection.index) {
        const auto domain =
            constantIntegerDomain(body.findValue(projection.index)->info.type);
        if (domain && domain->signedValue) {
          auto *index = operands.at(projection.index);
          work = ir.CreateSelect(ir.CreateIsNeg(index), ir.getInt64(0), work);
        }
      }
  return work;
}
// Whether the elements a reference on the place is read from lie inside
// their arrays: nullptr when no index precedes the last dereference, and
// nullopt when an array's length is unknown.
std::optional<llvm::Value *>
ProceduralWork::variantWithin(const MirPlace *place) {
  if (!place)
    return nullptr;
  size_t referent = 0;
  for (size_t i = 0; i < place->projections.size(); ++i)
    if (place->projections[i].kind == MirProjectionKind::Dereference)
      referent = i + 1;
  llvm::Value *within = nullptr;
  for (size_t i = 0; i < referent; ++i) {
    const auto &part = place->projections[i];
    if (part.kind != MirProjectionKind::Index)
      continue;
    const auto array = std::ranges::find_if(body.places, [&](auto &candidate) {
      return candidate.root == place->root &&
             candidate.binding == place->binding &&
             candidate.loan == place->loan && candidate.value == place->value &&
             candidate.temporary == place->temporary &&
             candidate.symbol == place->symbol &&
             candidate.projections.size() == i &&
             std::equal(candidate.projections.begin(),
                        candidate.projections.end(),
                        place->projections.begin());
    });
    if (array == body.places.end() || array->type.kind != SemanticType::Array)
      return std::nullopt;
    llvm::Value *inside = nullptr;
    if (part.index) {
      const auto domain =
          constantIntegerDomain(body.findValue(part.index)->info.type);
      const bool signedIndex = domain && domain->signedValue;
      auto *wide = ir.CreateIntCast(operands.at(part.index), ir.getInt64Ty(),
                                    signedIndex);
      // A negative index is never below the length as an unsigned word.
      inside = ir.CreateICmpULT(wide, ir.getInt64(array->type.arrayLength));
    } else if (part.constantIndex) {
      inside = ir.getInt1(*part.constantIndex < array->type.arrayLength);
    } else {
      return std::nullopt;
    }
    within = within ? ir.CreateAnd(within, inside) : inside;
  }
  return within;
}
// The variant check of an access through a designator: the host
// re-validates the path and, given the referent's address, the variant of
// each payload enum on it. A reference read from an element outside its
// array is not formed: the access fails at that index first, as the
// evaluator's locate does, so the check is skipped there.
void ProceduralWork::checkVariant(llvm::Value *selected, const MirPlace *named,
                                  llvm::Value *fallback) {
  auto check = [&](bool indexed) {
    auto *at = variantAddress(named, indexed);
    if (!at)
      at = fallback;
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckPath)), selected,
        at ? ir.CreatePtrToInt(at, ir.getInt64Ty()) : ir.getInt64(0)};
    budget.service(0, args, nullptr, nullptr, block, op);
  };
  const auto within =
      plan.checksVariants() ? variantWithin(named) : std::nullopt;
  if (!within || !*within) {
    check(false);
    return;
  }
  auto *fn = ir.GetInsertBlock()->getParent();
  auto *inside = llvm::BasicBlock::Create(ir.getContext(), "variant.in", fn);
  auto *done = llvm::BasicBlock::Create(ir.getContext(), "variant.done", fn);
  ir.CreateCondBr(*within, inside, done);
  ir.SetInsertPoint(inside);
  check(true);
  ir.CreateBr(done);
  ir.SetInsertPoint(done);
}
llvm::Value *ProceduralWork::variantAddress(const MirPlace *place,
                                            bool indexed) {
  if (!plan.checksVariants() || !place ||
      (place->root != MirPlaceRootKind::Binding &&
       place->root != MirPlaceRootKind::Loan &&
       place->root != MirPlaceRootKind::This &&
       place->root != MirPlaceRootKind::Value))
    return nullptr;
  // A value naming a place (a payload field's borrow) is its address.
  if (place->root == MirPlaceRootKind::Value && !place->projections.empty())
    return nullptr;
  // The referent of the last reference on the place (a reference binding,
  // a loan, the receiver, or a reference field), and its parts down to the
  // first index: they lie inside the variants the path selects. An index
  // may select past its array, so the parts below it are not formed. The
  // address is only a key the host looks up among the enums it registered;
  // it never reads or writes through it.
  size_t referent = 0;
  for (size_t i = 0; i < place->projections.size(); ++i) {
    const auto kind = place->projections[i].kind;
    if (kind == MirProjectionKind::RawDereference ||
        kind == MirProjectionKind::RawIndex ||
        kind == MirProjectionKind::PackElement)
      return nullptr;
    if (kind == MirProjectionKind::Dereference)
      referent = i + 1;
  }
  // A reference read from an element: forming it reads the element, so
  // only once its indexes are known to lie inside their arrays
  // (variantWithin).
  for (size_t i = 0; i < referent; ++i)
    if (place->projections[i].kind == MirProjectionKind::Index && !indexed)
      return nullptr;
  size_t end = referent;
  while (end < place->projections.size() &&
         place->projections[end].kind != MirProjectionKind::Index)
    ++end;
  if (end == place->projections.size() &&
      place->type.kind == SemanticType::Reference)
    return ir.CreateLoad(ir.getPtrTy(), memory.address(place->id));
  // A local's own parts hold no variant a designator selects.
  if (!referent && place->root == MirPlaceRootKind::Binding)
    return nullptr;
  return end == place->projections.size()
             ? memory.address(place->id)
             : memory.addressPrefix(place->id, end);
}
void ProceduralWork::read(const MirOperand &arg) {
  llvm::Value *selected = nullptr;
  borrowedPart = {};
  auto *work = path(arg, arg.kind != MirOperandKind::Value, false, &selected);
  // A borrowed or loaned part of a pointer's referent (path()): it fails
  // only inside a moved part or as one (movedWrite | enclosingArray: the
  // moved part covering it, restoring nothing), then charges the
  // referent's path its resolve deferred. The access that forms the
  // borrow's address resolves again as before.
  if (const auto [part, deferred] = std::exchange(borrowedPart, {}); part) {
    // An index past its fixed array below the referent: the evaluator
    // reads the part (readPlace) and charges the read before it finds the
    // element missing, which the address below then reports. The resolve
    // has charged the referent's path (an index below never defers it),
    // except a borrow instruction's, whose designation charges it and is
    // never reached: charge it here (a resolve with no flags charges only
    // the path).
    branchPast(
        pastArrays(*part, true),
        [&](const MirPlace &) {
          if (designating) {
            const auto &pointer = body.findValue(part->value)->info.type;
            llvm::Value *args[] = {
                ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
                referentPointer(*part),
                ir.getInt64(plan.regionKey(pointer.arguments.at(0)))};
            budget.service(0, args, ir.getInt64(0), nullptr, block, op);
          }
          budget.debit(block, op, projectionCost(arg, work), ValueBudget);
        },
        [] {});
    ++preResolved;
    auto *member = memory.address(part->id);
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
        ir.CreatePtrToInt(member, ir.getInt64Ty()),
        ir.getInt64(session.layouts().get(part->type).size | movedWrite |
                    macro_abi::enclosingArray |
                    (deferred ? movedChargesPath : 0))};
    budget.service(0, args, referentPointer(*part), nullptr, block, op);
  }
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  const bool value = arg.kind == MirOperandKind::Copy ||
                     arg.kind == MirOperandKind::Move || guardRead;
  const bool borrow = arg.kind == MirOperandKind::BorrowRead ||
                      arg.kind == MirOperandKind::BorrowWrite;
  // The parts inside the local itself, before any owner dereference.
  std::span<const std::ranges::range_value_t<decltype(place->projections)>>
      owned;
  bool reachesOwned = false;
  if (place) {
    owned = place->projections;
    if (auto it = std::ranges::find_if(owned,
                                       [](const auto &part) {
                                         return part.kind ==
                                                MirProjectionKind::Dereference;
                                       });
        it != owned.end()) {
      owned = owned.first(it - owned.begin());
      reachesOwned = true;
    }
  }
  if (place && (value || borrow) && place->root == MirPlaceRootKind::Binding &&
      ((value && std::ranges::any_of(place->projections,
                                     [](const auto &part) {
                                       return part.kind ==
                                              MirProjectionKind::Index;
                                     })) ||
       // A field or element of a local whose lifetime can end, or an
       // object an owner inside it holds: the evaluator finds the retired
       // root after locating the part, before reading or borrowing it.
       // A borrow of the whole local reads it whole (readPlace), too.
       (borrow && tracked.contains(place->binding) &&
        place->projections.empty()) ||
       (tracked.contains(place->binding) && !place->projections.empty() &&
        std::ranges::all_of(owned,
                            [](const auto &part) {
                              return part.kind == MirProjectionKind::Field ||
                                     part.kind == MirProjectionKind::Index;
                            }))) &&
      (plan.elementKey(place->type) || tracked.contains(place->binding))) {
    auto check = [&](MirPlaceId checked, uint64_t size) {
      llvm::Value *args[] = {
          ir.getInt64(static_cast<uint64_t>(Storage::CheckValue)),
          ir.CreatePtrToInt(memory.address(checked), ir.getInt64Ty()),
          ir.getInt64(plan.elementKey(place->type))};
      budget.root(rootWords(session, ir, memory, *place))
          .service(0, args, ir.getInt64(size), nullptr, block, op);
    };
    // A borrow reads the place whole as a copy does (the evaluator's
    // readPlace): both fail over a moved part of the local.
    const uint64_t size = (value || borrow) && !reachesOwned
                              ? session.layouts().get(place->type).size
                              : 0;
    // An index past its fixed array: the evaluator checks the local and
    // the moved parts enclosing the array, charges the read, and only then
    // finds the element missing. Check the array, not the missing element,
    // whose address the load forms (and rejects) after the charge.
    branchPast(
        value ? pastArrays(*place)
              : std::vector<std::pair<llvm::Value *, const MirPlace *>>{},
        [&](const MirPlace &array) {
          // Through a reference the read checks liveness only, as below.
          check(array.id, (size ? session.layouts().get(array.type).size : 0) |
                              macro_abi::enclosingArray);
        },
        [&] { check(arg.place, size); });
  }
  // A member of a record reached through a raw pointer. As the evaluator
  // locates it: the dereference's own step (path()), the pointer, where a
  // released allocation, a destroyed owned object or an index past the
  // array fails, the parts (the host charges them), a retired or stale
  // object, and then the read of the member, charging the referent's own
  // path. The accesses below resolve again without charging.
  if (place && place->root == MirPlaceRootKind::Value && value &&
      place->projections.size() > 1 && rawFront(*place)) {
    const auto &pointee =
        body.findValue(place->value)->info.type.arguments.at(0);
    // aux >> 32: the members below the referent, the single count the
    // host charges (resolveCharges) or refunds (procedural_lowering.h).
    const auto members = uint64_t(place->projections.size() - 1);
    // A negative index below the referent fails while locating, so the
    // read never charges the referent's path (aux 1).
    auto *negative = negativeBelow(*place);
    const auto resolve = [&](bool defer) {
      llvm::Value *args[] = {
          ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
          referentPointer(*place, members, true),
          ir.getInt64(plan.regionKey(pointee))};
      budget.service(
          0, args,
          ir.CreateOr(
              ir.getInt64(members << 32 | resolveCharges),
              ir.CreateSelect(negative, ir.getInt64(1 | resolveNegative),
                              ir.getInt64(defer ? resolveDeferPath : 0))),
          nullptr, block, op);
    };
    // An index past its fixed array below the referent: the evaluator
    // charges the read, the referent's path included, before it finds the
    // element missing, which the address below then reports (no
    // CheckMoved follows, so the resolve charges the path itself).
    branchPast(
        pastArrays(*place, true),
        [&](const MirPlace &) {
          resolve(false);
          budget.debit(block, op, projectionCost(arg, work), ValueBudget);
        },
        [&] { resolve(true); });
    // Select the member, then check its own bytes against moved parts of
    // the root, and charge the referent's own path its resolve deferred
    // (none after a negative index, which charges no path).
    ++preResolved;
    auto *member = memory.address(place->id);
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
        ir.CreatePtrToInt(member, ir.getInt64Ty()),
        ir.CreateSelect(negative,
                        ir.getInt64(session.layouts().get(place->type).size),
                        ir.getInt64(session.layouts().get(place->type).size |
                                    movedChargesPath))};
    budget.service(0, args, referentPointer(*place), nullptr, block, op);
    ++preResolved;
    // A member moved out through the pointer: the evaluator locates it
    // again to retire it, checking it again; after() charges the retire
    // (Storage::CheckMoved, movedRetire).
    if (arg.kind == MirOperandKind::Move && plan.isMacro() &&
        procedural::rawMember(*place)) {
      llvm::Value *again[] = {
          args[0], args[1],
          ir.getInt64(session.layouts().get(place->type).size)};
      auto *referent = referentPointer(*place);
      budget.service(0, again, referent, nullptr, block, op);
      retiredReferents.emplace_back(place->id, referent);
    }
  }
  // A borrow of a pointer's referent, or a loan naming it: the evaluator
  // resolves the pointer while locating the operand, so a dead or stale
  // referent fails first, then reads the referent, charging its own path.
  // The access that forms the borrow's address resolves again uncharged.
  if (place && place->root == MirPlaceRootKind::Value &&
      (arg.kind == MirOperandKind::BorrowRead ||
       arg.kind == MirOperandKind::BorrowWrite ||
       arg.kind == MirOperandKind::Loan) &&
      place->projections.size() == 1 && rawFront(*place)) {
    const auto &pointee =
        body.findValue(place->value)->info.type.arguments.at(0);
    if (!macro_abi::resolveSizeFits(session.layouts().get(pointee).size))
      throw BackendUnsupportedError("procedural access too large");
    llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
                           referentPointer(*place),
                           ir.getInt64(plan.regionKey(pointee))};
    budget.service(0, args,
                   ir.getInt64(session.layouts().get(pointee).size << 1),
                   nullptr, block, op);
    ++preResolved;
    markedReferents.push_back(place->id);
  }
  // A loan names the place it borrows.
  const auto *named = place ? place
                      : arg.kind == MirOperandKind::Loan &&
                              body.findLoan(arg.loan) &&
                              body.findLoan(arg.loan)->source
                          ? body.findPlace(body.findLoan(arg.loan)->source)
                          : nullptr;
  // A place below the receiver reads the receiver's designator, whose path
  // may cross a payload node.
  const bool referent =
      procedural::readsDesignator(body, arg) ||
      (plan.checksVariants() && procedural::readsReceiver(body, arg));
  // The evaluator re-validates a designator when it locates the place,
  // before it charges for reading the value. A literal zero has neither a
  // captured path nor an erased handle.
  if (referent && !(llvm::isa<llvm::ConstantInt>(selected) &&
                    llvm::cast<llvm::ConstantInt>(selected)->isZero())) {
    // With the referent's address, the host also checks that every payload
    // enum on the path still holds the variant the path selects. A
    // reference value is its referent's address.
    llvm::Value *value = nullptr;
    if (!named && plan.checksVariants() && arg.kind == MirOperandKind::Value &&
        arg.type.kind == SemanticType::Reference &&
        arg.value < operands.size() && operands[arg.value] &&
        operands[arg.value]->getType()->isPointerTy())
      value = operands[arg.value];
    checkVariant(selected, named, value);
  }
  // A place read or borrowed through a loan or a dereference (t->u, *t,
  // q.u through a reference parameter), which a pointer may have moved a
  // part of out (Storage::Vacate): the evaluator reads the place whole and
  // finds the part retired in the object holding it, before charging the
  // value. No designator (aux 0): the host finds the object by address.
  // A loan passed on needs its referent live, not every member of it
  // (readLocation's partlyMoved): it fails only inside or as a moved part
  // (movedWrite | enclosingArray: covered only, restoring nothing).
  const bool loaned = arg.kind == MirOperandKind::Loan;
  if (place && plan.isMacro() && plan.movesFields() &&
      (value || borrow || loaned) &&
      procedural::throughReference(body, *place)) {
    const uint64_t size = session.layouts().get(place->type).size;
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
        ir.CreatePtrToInt(memory.address(place->id), ir.getInt64Ty()),
        ir.getInt64(loaned ? size | movedWrite | macro_abi::enclosingArray
                           : size)};
    budget.service(0, args, ir.getInt64(0), nullptr, block, op);
  }
  // A value that designates its referent (a reference value): the
  // evaluator re-reads the referent whole (readLocation), so a part moved
  // out of it fails here, wherever the referent lies (aux 0).
  if (plan.isMacro() && plan.movesFields() &&
      arg.kind == MirOperandKind::Value &&
      arg.type.kind == SemanticType::Reference &&
      arg.type.arguments.size() == 1 && arg.value < operands.size() &&
      operands[arg.value] && operands[arg.value]->getType()->isPointerTy()) {
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
        ir.CreatePtrToInt(operands[arg.value], ir.getInt64Ty()),
        ir.getInt64(session.layouts().get(arg.type.arguments.front()).size)};
    budget.service(0, args, ir.getInt64(0), nullptr, block, op);
  }
  budget.debit(block, op, projectionCost(arg, work), ValueBudget);
}

// An assignment through a raw pointer, in the evaluator's order
// (mir_constant_evaluator.cpp, MirInstructionKind::Assign): its operands,
// then for a compound assignment a read of the destination as a load reads
// it (readPlace) and the operation, then the write (writePlace). The write
// locates the destination (one step for the dereference, whose pointer
// must resolve, and one for each part below it), checks that no moved part
// encloses the written place, charges one step for each node of the whole
// path (the referent's designator, then the parts) as it descends, and
// rebuilds every enclosing aggregate (Storage::Rebuild, before the store).
// An index past its array fails where the descent reaches it.
static bool belowReferent(const MirPlace &target) {
  return target.projections.size() > 1 &&
         (target.projections.front().kind ==
              MirProjectionKind::RawDereference ||
          target.projections.front().kind == MirProjectionKind::RawIndex);
}
static bool rawDestination(const MirPlace &target) {
  return !target.projections.empty() &&
         (target.projections.front().kind ==
              MirProjectionKind::RawDereference ||
          target.projections.front().kind == MirProjectionKind::RawIndex);
}
void ProceduralWork::readThrough(const MirInstruction &row) {
  const auto &target = *body.findPlace(*row.destination);
  if (!rawDestination(target)) {
    budget.debit(block, op, 1, ValueBudget);
    return;
  }
  if (belowReferent(target) &&
      (target.root != MirPlaceRootKind::Value ||
       !std::all_of(target.projections.begin() + 1, target.projections.end(),
                    [](const auto &part) {
                      return part.kind == MirProjectionKind::Field ||
                             part.kind == MirProjectionKind::Index;
                    })))
    throw BackendUnsupportedError(
        "procedural write below a pointer's referent through another "
        "indirection");
  through = &row;
  if (row.operation == MirOperation::Assign)
    return;
  // The operands' accesses come first in instruction(); the compound read
  // of the destination follows them.
  auto pending = std::exchange(preResolved, 0);
  if (belowReferent(target)) {
    MirOperand dest{};
    dest.kind = MirOperandKind::Copy;
    dest.place = target.id;
    dest.type = target.type;
    read(dest);
  } else {
    // The whole referent, resolved and charged as its load would be.
    budget.debit(block, op, 1, ValueBudget);
    readsDestination = true;
    static_cast<void>(memory.address(target.id));
    readsDestination = false;
    preResolved = 1;
  }
  preResolved += pending;
}
void ProceduralWork::borrowPayload(llvm::Value *address, uint64_t size) {
  if (!payloadBorrow)
    throw std::logic_error("unplanned procedural payload borrow");
  const auto &row = *payloadBorrow;
  payloadBorrow = nullptr;
  const auto *payload = plan.mir().findPayloadEnum(mirInstructionEnumType(row));
  if (!payload || !row.enumVariant || !row.payloadIndex ||
      *row.payloadIndex > UINT16_MAX || *row.enumVariant >= UINT16_MAX)
    throw std::logic_error("unverified procedural payload borrow");
  if (!size)
    throw std::logic_error("unverified procedural payload borrow");
  auto &entry = ir.GetInsertBlock()->getParent()->getEntryBlock();
  auto *words = llvm::IRBuilder<>(&entry, entry.begin())
                    .CreateAlloca(llvm::ArrayType::get(ir.getInt64Ty(), 2));
  ir.CreateStore(ir.CreatePtrToInt(address, ir.getInt64Ty()), words);
  ir.CreateStore(ir.getInt64(size),
                 ir.CreateConstGEP1_64(ir.getInt64Ty(), words, 1));
  // Only a unit that can replace the enum while the field is borrowed
  // registers the node (its accesses check the variant).
  auto *borrowed = budget.project(
      block, op, payloadHeld,
      payload->variants.at(*row.enumVariant).payloadTypes.size(),
      ((*row.enumVariant + 1) << 16 | *row.payloadIndex) + 1,
      plan.checksVariants() ? ir.CreatePtrToInt(words, ir.getInt64Ty())
                            : nullptr);
  values[*row.result] = borrowed;
  if (row.loan)
    loans[*row.loan] = borrowed;
}
void ProceduralWork::beforeDestination() {
  if (!through)
    return;
  writeThrough(*std::exchange(through, nullptr));
}
void ProceduralWork::writeThrough(const MirInstruction &row) {
  const auto &target = *body.findPlace(*row.destination);
  // Every earlier access of this instruction was formed already.
  if (preResolved)
    throw std::logic_error("unbalanced procedural pointer resolution");
  if (!belowReferent(target)) {
    // The whole referent: the store resolves it (Storage::ResolveWrite),
    // charging its path and rebuilding what encloses it.
    budget.debit(block, op, 1, ValueBudget);
    return;
  }
  MirOperand dest{};
  dest.kind = MirOperandKind::Copy;
  dest.place = target.id;
  dest.type = target.type;
  // Locate: the dereference's step and one for each part below it. The
  // evaluator resolves the pointer between them, and fails a released
  // allocation after the dereference's step only: the host charges the
  // parts after that check (resolveCharges), so a budget that ends at the
  // dereference stops where the evaluator's does; an ended or moved local
  // it finds only when it writes.
  // A negative index fails while it is located: only the parts up to it.
  const uint64_t parts = target.projections.size() - 1;
  llvm::Value *located = ir.getInt64(parts);
  llvm::Value *negative = ir.getFalse();
  for (size_t i = parts; i >= 1; --i)
    if (const auto &part = target.projections[i];
        part.kind == MirProjectionKind::Index && part.index)
      if (const auto domain =
              constantIntegerDomain(body.findValue(part.index)->info.type);
          domain && domain->signedValue) {
        auto *below = ir.CreateIsNeg(operands.at(part.index));
        located = ir.CreateSelect(below, ir.getInt64(i), located);
        negative = ir.CreateOr(negative, below);
      }
  budget.debit(block, op, 1, ValueBudget);
  designatorMembers = located;
  designatorNegative = negative;
  auto *selected = path(dest, false, true, nullptr, true);
  designatorMembers = nullptr;
  designatorNegative = nullptr;
  auto *length = ir.CreateAnd(selected, ir.getInt64(UINT32_MAX));
  auto *pointer = operands.at(target.value);
  auto checkMoved = [&](llvm::Value *address, uint64_t word) {
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
        ir.CreatePtrToInt(address, ir.getInt64Ty()), ir.getInt64(word)};
    budget.service(0, args, ir.CreatePtrToInt(pointer, ir.getInt64Ty()),
                   nullptr, block, op);
  };
  branchPast(
      pastArrays(target, true),
      [&](const MirPlace &array) {
        // Only a moved part enclosing the array (or the array itself)
        // fails; the descent then stops at the missing element, which the
        // store's address reports.
        preResolved = 1;
        auto *at = memory.address(array.id);
        checkMoved(at, session.layouts().get(array.type).size |
                           macro_abi::movedWrite | macro_abi::enclosingArray);
        budget.debit(
            block, op,
            ir.CreateSub(length, ir.getInt64(parts - array.projections.size())),
            ValueBudget);
      },
      [&] {
        preResolved = 1;
        auto *at = memory.address(target.id);
        checkMoved(at, session.layouts().get(target.type).size |
                           macro_abi::movedWrite);
        budget.debit(block, op, projectionCost(dest, length), ValueBudget);
      });
  // The store's own address resolves without charging again.
  preResolved = 1;
  pendingWrite = selected;
}
// A checked destination must exist before the evaluator would pay for
// rebuilding the enclosing aggregates. Never charge after committing a write.
void ProceduralWork::beforeStore() {
  if (pendingWrite) {
    llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(Storage::Rebuild)),
                           pendingWrite};
    budget.service(0, args, nullptr, nullptr, block, op);
    pendingWrite = nullptr;
  }
}
// Allocation writes measure the entire updated value. A fixed leaf
// changes neither count. For dynamic subtrees, use the change in live
// nodes and text bytes, including any change of active variant.
void ProceduralWork::ownerWrite(llvm::Value *target, llvm::Value *source,
                                const SemanticType &type) {
  if (!plan.hasOwners())
    return;
  if (type.kind != SemanticType::StringView &&
      type.kind != SemanticType::Array && !addressValue(plan.mir(), type)) {
    budget.storage(Storage::UpdateOwner, block, op, target);
    return;
  }
  auto *base = budget.storage(Storage::FindOwner, block, op, target);
  auto *fn = ir.GetInsertBlock()->getParent();
  auto *measure = llvm::BasicBlock::Create(ir.getContext(), "owner.update", fn);
  auto *done = llvm::BasicBlock::Create(ir.getContext(), "owner.updated", fn);
  ir.CreateCondBr(ir.CreateIsNull(base), done, measure);
  ir.SetInsertPoint(measure);
  if (!addressValue(plan.mir(), type)) {
    auto &entry = fn->getEntryBlock();
    auto *slot = llvm::IRBuilder<>(&entry, entry.begin())
                     .CreateAlloca(source->getType());
    ir.CreateStore(source, slot);
    source = slot;
  }
  auto delta = [&](bool heap) {
    measuring = true;
    auto *old = exact(type, target, heap);
    auto *next = exact(type, source, heap);
    measuring = false;
    return ir.CreateSub(next, old);
  };
  llvm::Value *args[] = {
      ir.getInt64(static_cast<uint64_t>(Storage::UpdateOwner)),
      ir.CreatePtrToInt(base, ir.getInt64Ty()), delta(true)};
  budget.service(0, args, delta(false), nullptr, block, op);
  ir.CreateBr(done);
  ir.SetInsertPoint(done);
}

void ProceduralWork::before(MirBlockId id, const MirInstruction &row) {
  if (pendingWrite || through || payloadBorrow)
    throw std::logic_error("missing procedural assignment charge");
  block = id;
  op = row.id;
  // A payload extraction from a pointer's referent, or a member of it,
  // charges the referent's own path where the evaluator projects it again
  // (PayloadExtract below).
  const auto *extracted = row.operation == MirOperation::PayloadExtract &&
                                  !row.operands.empty() &&
                                  row.operands.front().place
                              ? body.findPlace(row.operands.front().place)
                              : nullptr;
  // An admitted call that only reads its receiver below a pointer's
  // referent (no function target, see Call below) is read by the call's own
  // access, which charges the referent's path (resolveRaw). A call with a
  // function target designates its receiver through path() instead, and
  // the call's access resolves it again without charging (preResolved):
  // marking it here too would leave the path uncharged at both.
  designating =
      row.kind == MirInstructionKind::Borrow ||
      (row.kind == MirInstructionKind::Call && row.receiver &&
       !row.functionTarget && plan.localAccess(row)) ||
      (extracted && plan.isMacro() && procedural::referentPart(*extracted));
  // An index guard is an address of its place too, but it reads the place
  // (the evaluator's readPlace): only an address that registers storage is
  // formed, so a guard's resolves check the referent's lifetime and variants.
  forming =
      procedural::registersStorage(body, row) && row.operands.size() == 1 &&
      row.operands.front().place &&
      procedural::derivedAddress(*body.findPlace(row.operands.front().place));
  preResolved = 0;
  markedReferents.clear();
  retiredReferents.clear();
  budget.charge(block, op);
  if (!plan.isMacro())
    return;
  // The evaluator checks an instruction's type right after its own step,
  // before any operand: an unstorable one charges nothing more (refusal).
  if (plan.unstorable(row))
    return;

  if (procedural::indexGuard(body, row)) {
    guardRead = true;
    read(row.operands.front());
    guardRead = false;
    return;
  }
  if (row.operation == MirOperation::AddressOf) {
    auto *formed = designate(row.operands.front());
    ir.CreateStore(formed, slot(1));
    // An element's address is charged where the host forms it.
    if (!procedural::addressedArray(
            body, *body.findPlace(row.operands.front().place)))
      budget.debit(block, op, 1, AddressBudget);
    return;
  }
  if (row.kind == MirInstructionKind::Drop && !plan.cleanup(address, row)) {
    // A passive drop locates its obligation's place, then retires its
    // destination as a move does, charging a projected place's path.
    for (const auto &event : row.lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop && event.source)
        if (auto *obligation = body.findDropObligation(event.source);
            obligation &&
            !body.findPlace(obligation->place)->projections.empty()) {
          MirOperand held{};
          held.place = obligation->place;
          path(held, true);
        }
    if (row.destination &&
        !body.findPlace(*row.destination)->projections.empty()) {
      MirOperand dest{};
      dest.place = *row.destination;
      auto *length = path(dest, true);
      budget.debit(block, op,
                   ir.CreateSelect(ir.CreateIsNull(length), ir.getInt64(0),
                                   ir.CreateAdd(length, ir.getInt64(1))),
                   PathBudget);
    }
  }
  if (row.kind == MirInstructionKind::CleanupBeforeAssign) {
    MirOperand dest{};
    dest.place = *row.destination;
    // A part of a pointer's referent: its cleanup projects from the
    // referent's designator, as the evaluator's location extends the
    // pointer's. Locating it checks no lifetime (the cleanup does).
    const bool part = belowReferent(*body.findPlace(dest.place));
    const bool was = std::exchange(forming, forming || part);
    auto *selected = path(dest, true, true, nullptr, part);
    forming = was;
    ir.CreateStore(selected, slot(1));
    auto *length = ir.CreateAnd(selected, ir.getInt64(UINT32_MAX));
    if (!row.replacementCleanup->requiresActiveCleanup)
      budget.debit(block, op, length, ValueBudget);
  }
  for (auto &arg : row.operands) {
    // A borrow with no result whose loan operand has no place takes only
    // that loan's provenance: the evaluator reads and charges nothing for
    // it, so the loan's place may already have been moved out.
    if (procedural::provenanceOnly(row, arg))
      continue;
    read(arg);
  }
  if (row.kind == MirInstructionKind::Assign && row.destination &&
      !plan.localAccess(row)) {
    MirOperand dest{};
    dest.place = *row.destination;
    auto *selected = path(dest, true, true);
    // A write through a reference into a payload enum's variant fails, as
    // a read does, once the enum holds another variant. With no address the
    // host refuses a path through a payload node.
    if (plan.checksVariants() && (procedural::readsDesignator(body, dest) ||
                                  procedural::readsReceiver(body, dest))) {
      checkVariant(selected, body.findPlace(dest.place));
    }
    // A named field or element write into a registered local: the evaluator
    // checks the local holds a value outside any moved part before rebuilding
    // it.
    if (const auto *target = body.findPlace(dest.place);
        target->root == MirPlaceRootKind::Binding &&
        tracked.contains(target->binding) && !target->projections.empty() &&
        std::ranges::all_of(target->projections, [](const auto &part) {
          return part.kind == MirProjectionKind::Field ||
                 part.kind == MirProjectionKind::Index;
        }))
      // An index past its array: the evaluator finds the local or an
      // enclosing moved part before it finds the element missing.
      branchPast(
          pastArrays(*target),
          [&](const MirPlace &array) {
            budget.root(rootWords(session, ir, memory, *target))
                .storage(Storage::CheckWrite, block, op,
                         memory.address(array.id),
                         session.layouts().get(array.type).size |
                             macro_abi::enclosingArray);
          },
          [&] {
            budget.root(rootWords(session, ir, memory, *target))
                .storage(Storage::CheckWrite, block, op,
                         memory.address(target->id),
                         session.layouts().get(target->type).size);
          });
    // A named write into a member of a unique owner's object restores the
    // moved parts it covers (the host finds the object by address).
    else if (procedural::heapMember(body, *target, true) ||
             (plan.movesFields() &&
              procedural::throughReference(body, *target)))
      budget.storage(Storage::CheckWrite, block, op, memory.address(target->id),
                     session.layouts().get(target->type).size);
    if (!llvm::isa<llvm::ConstantInt>(selected) ||
        !llvm::cast<llvm::ConstantInt>(selected)->isZero()) {
      auto *length = ir.CreateAnd(selected, ir.getInt64(UINT32_MAX));
      budget.debit(block, op, projectionCost(dest, length), ValueBudget);
      pendingWrite = selected;
    }
  }
  // The evaluator's write of the destination. A call input passes its value
  // to the call and writes no destination.
  if (plan.localAccess(row) && row.destination &&
      row.kind == MirInstructionKind::Assign)
    readThrough(row);
  else if (plan.localAccess(row) && row.destination &&
           row.kind != MirInstructionKind::CleanupBeforeAssign &&
           row.kind != MirInstructionKind::Initialize &&
           row.kind != MirInstructionKind::CallInput)
    budget.debit(block, op, 1, ValueBudget);
  if (row.intrinsic == IntrinsicKind::UniqueOwnerSwap) {
    // Resolve both mutable paths before rebuilding either container.
    auto *left = path(row.operands.at(0), true, true);
    auto *right = path(row.operands.at(1), true, true);
    // Then write each in turn: rebuild what encloses it and, inside an
    // owned allocation, measure that allocation again, as any assignment
    // does, before the second write begins.
    for (size_t side = 0; side < 2; ++side) {
      auto *selected = side ? right : left;
      budget.debit(block, op, ir.CreateAnd(selected, ir.getInt64(UINT32_MAX)),
                   ValueBudget);
      pendingWrite = selected;
      beforeStore();
      const auto &operand = row.operands.at(side);
      auto *target = memory.selected(operand);
      ownerWrite(target, target, body.findPlace(operand.place)->type);
    }
  }
  if (row.intrinsic == IntrinsicKind::TextViewNarrow) {
    // The evaluator locates and reads the view, then writes the narrowed
    // view back to the same place: one step for each selection down to it
    // and, for each object it lies in, one for each of that object's fields
    // as it is rebuilt (Storage::Rebuild). A local view has no path and so
    // nothing to rebuild; a member of an object does.
    budget.debit(block, op, path(row.operands.at(0), true), ValueBudget);
    auto *selected = path(row.operands.at(0), false, true);
    budget.debit(block, op, ir.CreateAnd(selected, ir.getInt64(UINT32_MAX)),
                 ValueBudget);
    pendingWrite = selected;
    beforeStore();
  }
  if (row.intrinsic == IntrinsicKind::ObjectSize ||
      row.intrinsic == IntrinsicKind::ObjectAlignment)
    budget.observeLayout(plan.layout(*row.objectLayoutType).observation);
  if (row.operation == MirOperation::PayloadExtract) {
    auto &arg = row.operands.front();
    const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    // A pointer's referent (*p or p[i]), or a member of it: the extraction
    // projects the referent's path again below the pointer the operand read
    // resolved. The host answers the referent's designator, whose path
    // extends the enum's (Storage::Resolve), and checks a whole referent; a
    // member's parts are checked where path() resolves them.
    llvm::Value *referent = nullptr;
    const bool whole = place && place->projections.size() == 1;
    if (place && plan.isMacro() && procedural::referentPart(*place)) {
      const auto &pointee =
          body.findValue(place->value)->info.type.arguments.at(0);
      if (whole &&
          !macro_abi::resolveSizeFits(session.layouts().get(pointee).size))
        throw BackendUnsupportedError("procedural access too large");
      llvm::Value *args[] = {
          ir.getInt64(static_cast<uint64_t>(Storage::Resolve)),
          referentPointer(*place, 0, false),
          ir.getInt64(plan.regionKey(pointee))};
      budget.service(
          0, args,
          ir.getInt64(1 | resolveDesignator |
                      (whole ? session.layouts().get(pointee).size << 1 : 0)),
          nullptr, block, op);
      referent = budget.textAnswer();
      // A whole referent's own address resolves again without charging.
      if (whole)
        ++preResolved;
    }
    auto *length = path(arg, true);
    if (referent)
      length =
          ir.CreateAdd(length, ir.CreateAnd(referent, ir.getInt64(UINT32_MAX)));
    auto *field = ir.CreateAdd(length, ir.getInt64(1));
    budget.debit(block, op, length, ValueBudget);
    budget.debit(block, op, field, ValueBudget);
    if (row.payloadExtractionKind == PayloadExtractionKind::BorrowValue) {
      // The borrowed field's path extends the enum's own with its variant's
      // payload node, so a write through it rebuilds that node and every
      // aggregate enclosing the enum, as the evaluator's does. The node is
      // formed once the enum's address is known (borrowPayload).
      // Designating the referent locates the dereference again.
      if (referent && whole)
        budget.debit(block, op, 1, ValueBudget);
      payloadHeld = referent && whole ? referent : designate(arg);
      // A member's designator projects the referent's path once more.
      if (referent && !whole)
        budget.debit(block, op, ir.CreateAnd(referent, ir.getInt64(UINT32_MAX)),
                     ValueBudget);
      payloadBorrow = &row;
    }
  }
  if (row.kind == MirInstructionKind::Initialize && row.destination) {
    auto &target = *body.findPlace(*row.destination);
    if (target.type.kind == SemanticType::Reference &&
        target.projections.empty()) {
      auto *length = designate(row.operands.front());
      auto &binding = bindings[target.binding];
      if (!binding) {
        auto &entry = ir.GetInsertBlock()->getParent()->getEntryBlock();
        binding = llvm::IRBuilder<>(&entry, entry.begin())
                      .CreateAlloca(ir.getInt64Ty());
      }
      ir.CreateStore(length, binding);
    }
  }
  if (row.result && (row.kind == MirInstructionKind::Load ||
                     row.kind == MirInstructionKind::Move ||
                     row.kind == MirInstructionKind::CallInput)) {
    const bool borrowed = procedural::forwardsPlace(row);
    if (borrowed || (row.info.type.kind == SemanticType::Reference &&
                     row.operands.front().place))
      values[*row.result] = designate(row.operands.front());
  }
  if (plan.refusal(row)) {
    // The evaluator makes the array's elements up to the first class.
    if (row.intrinsic == IntrinsicKind::DefaultTypeParameterConstruction) {
      const auto *type = &row.info.type;
      budget.debit(block, op, 1, ValueBudget);
      for (; type->kind == SemanticType::Array;
           type = &type->arguments.front()) {
        budget.debit(block, op, type->arrayLength, FieldBudget);
        budget.debit(block, op, 1, ValueBudget);
      }
    }
    return;
  }
  if (row.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
      !row.objectAllocation && row.operands.empty())
    budget.debit(block, op, 1, ValueBudget);
  if (row.receiver && !row.functionTarget)
    read(*row.receiver);
  if (row.functionTarget || row.constructorTarget) {
    auto &params = row.functionTarget
                       ? plan.mir()
                             .findFunctionInstance(*row.functionTarget)
                             ->parameterTypes
                       : plan.mir()
                             .findConstructorInstance(*row.constructorTarget)
                             ->parameterTypes;
    for (size_t i = 0; i < params.size(); ++i)
      if (params[i].kind == SemanticType::Reference)
        ir.CreateStore(designate(row.operands.at(i)), slot(2 + i));
    if (row.receiver) {
      read(*row.receiver);
      ir.CreateStore(designate(*row.receiver), slot(0));
    }
  }
}
void ProceduralWork::after(MirBlockId id, const MirInstruction &row,
                           llvm::Value *result, llvm::Value *field) {
  if (row.functionTarget &&
      plan.mir().findFunctionInstance(*row.functionTarget)->returnType.kind ==
          SemanticType::Reference) {
    auto *length = ir.CreateLoad(ir.getInt64Ty(), slot(1));
    if (row.result)
      values[*row.result] = length;
    if (row.loan)
      loans[*row.loan] = length;
  }
  if (row.intrinsic == IntrinsicKind::EraseReference ||
      row.intrinsic == IntrinsicKind::RestoreReference) {
    const bool erase = row.intrinsic == IntrinsicKind::EraseReference;
    auto *origin = path(row.operands.front(), true, true);
    llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(
                               erase ? Storage::Erase : Storage::Restore)),
                           origin, ir.getInt64(plan.referentTag(row))};
    auto *nodes =
        erase ? exact(row.parameterTypes.front().arguments.front(), result)
              : nullptr;
    auto *selected = budget.service(0, args, nodes, nullptr, id, row.id);
    values[*row.result] = selected;
    loans[*row.loan] = selected;
  }
  if (row.intrinsic == IntrinsicKind::RawBorrow ||
      row.intrinsic == IntrinsicKind::RawBorrowMut ||
      row.intrinsic == IntrinsicKind::ObjectBorrowOwned ||
      row.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut) {
    auto *selected = ir.CreateLoad(ir.getInt64Ty(), slot(1));
    values[*row.result] = selected;
    loans[*row.loan] = selected;
  }
  // Only a successful checked borrow publishes the selected path.
  if (row.kind == MirInstructionKind::Borrow && row.loan) {
    auto *selected = designate(row.operands.front());
    loans[*row.loan] = selected;
    auto *loan = body.findLoan(*row.loan);
    if (address.kind == MirBodyKind::Constructor &&
        loan->kind == MirLoanKind::Stored && loan->storedField) {
      storeFieldPath(id, row.id, loan->storedField, selected);
    }
  }
  if (row.intrinsic == IntrinsicKind::UniqueOwnerBorrow ||
      row.intrinsic == IntrinsicKind::UniqueOwnerBorrowMut)
    budget.storage(Storage::CheckOwner, id, row.id, result);
  if (row.intrinsic == IntrinsicKind::AllocateUniqueOwner) {
    auto &element = row.info.type.arguments.front();
    measuring = true;
    auto *nodes = exact(element, result);
    auto *amount = exact(element, result, true);
    measuring = false;
    budget.debit(id, row.id, nodes, ValueBudget);
    llvm::Value *args[] = {
        ir.getInt64(static_cast<uint64_t>(Storage::CommitOwner)),
        ir.CreatePtrToInt(result, ir.getInt64Ty()), amount};
    budget.service(0, args, nodes, nullptr, id, row.id);
  }
  const bool defaulted =
      row.intrinsic == IntrinsicKind::DefaultTypeParameterConstruction;
  if (defaulted)
    budget.debit(id, row.id, 1, ValueBudget);
  if (row.operation == MirOperation::Aggregate ||
      (defaulted && row.info.type.kind == SemanticType::Array)) {
    auto chargeArray = [&](auto &visit, const SemanticType &type,
                           size_t supplied) -> void {
      budget.debit(id, row.id, type.arrayLength, FieldBudget);
      auto missing = type.arrayLength - supplied;
      if (!missing)
        return;
      auto &element = type.arguments.front();
      if (element.kind != SemanticType::Array) {
        budget.debit(id, row.id, missing, ValueBudget);
        return;
      }
      auto *entry = ir.GetInsertBlock();
      auto *fn = entry->getParent();
      auto *loop =
          llvm::BasicBlock::Create(ir.getContext(), "work.default", fn);
      auto *done = llvm::BasicBlock::Create(ir.getContext(), "work.filled", fn);
      ir.CreateBr(loop);
      ir.SetInsertPoint(loop);
      auto *index = ir.CreatePHI(ir.getInt64Ty(), 2);
      index->addIncoming(ir.getInt64(0), entry);
      budget.debit(id, row.id, 1, ValueBudget);
      visit(visit, element, 0);
      auto *next = ir.CreateAdd(index, ir.getInt64(1));
      index->addIncoming(next, ir.GetInsertBlock());
      ir.CreateCondBr(ir.CreateICmpULT(next, ir.getInt64(missing)), loop, done);
      ir.SetInsertPoint(done);
    };
    chargeArray(chargeArray, row.info.type, row.operands.size());
  }
  if (row.operation == MirOperation::PayloadConstruct)
    budget.debit(id, row.id, exact(row.info.type, result), ValueBudget);
  if (field) {
    auto &target = *body.findPlace(*row.destination);
    budget.debit(id, row.id, exact(target.type, field), ValueBudget);
    if (storedFields)
      chargeFieldStore(id, row.id);
    else
      budget.debit(id, row.id, row.constructorInitializer, FieldBudget);
  }
  for (auto &arg : row.operands)
    if (arg.kind == MirOperandKind::Move) {
      auto *length = path(arg, true);
      if (row.operation == MirOperation::PayloadExtract)
        continue;
      // A member moved out through a pointer: the evaluator locates it
      // again to retire it, selecting the members below the referent (one
      // step each, after the dereference's step path() charged), then
      // retirePlace charges the moved part's whole path, the referent's
      // own (none for a heap object's) with those members, plus one, in
      // ONE charge: a budget short of it stops before any of it. The host
      // adds the referent's path to the count (movedRetire).
      //
      // A refused row (refusal()) fails at its refusal edge before any
      // operand, and before() reads none: it retires nothing, and what
      // follows is lowered into the unreachable block past that edge. A
      // refused aggregate reads its operands first, so it still retires.
      const auto *place = body.findPlace(arg.place);
      auto referent =
          std::ranges::find(retiredReferents, arg.place,
                            &std::pair<MirPlaceId, llvm::Value *>::first);
      if (plan.isMacro() && place && procedural::rawMember(*place) &&
          (referent != retiredReferents.end() || !plan.refusal(row))) {
        const uint64_t members = place->projections.size() - 1;
        if (members + 1 > macro_abi::movedRetireCountMask)
          throw BackendUnsupportedError("procedural moved member too deep");
        budget.debit(id, row.id, members, ValueBudget);
        if (referent == retiredReferents.end())
          throw std::logic_error("procedural retire without its read");
        llvm::Value *args[] = {
            ir.getInt64(static_cast<uint64_t>(Storage::CheckMoved)),
            ir.getInt64(0),
            ir.getInt64(macro_abi::movedChargesPath | macro_abi::movedRetire |
                        (members + 1) << macro_abi::movedRetireShift)};
        budget.service(0, args, referent->second, nullptr, id, row.id);
        retiredReferents.erase(referent);
        continue;
      }
      auto *next = ir.CreateAdd(length, ir.getInt64(1));
      if (!receiver ||
          body.findPlace(arg.place)->root != MirPlaceRootKind::This)
        next = ir.CreateSelect(ir.CreateIsNull(length), ir.getInt64(0), next);
      budget.debit(id, row.id, next, PathBudget);
    }
  // The evaluator converts an aggregate's elements once its operands and
  // length are charged; a refused one fails there (refusesAggregate).
  if (plan.refusesAggregate(row)) {
    budget.refuseCall(id, row.id, ConstantEvaluationFailure::UnsupportedType);
    ir.SetInsertPoint(
        llvm::BasicBlock::Create(ir.getContext(), "aggregate.refused",
                                 ir.GetInsertBlock()->getParent()));
  }
}
void ProceduralWork::finish(const MirBlock &bb) {
  block = bb.id;
  op = 0;
  // A terminator's read of a pointer's referent: its access charges the
  // referent's own path (resolveRaw), as the evaluator reads it.
  designating = plan.isMacro() && procedural::terminalRawRead(body, bb);
  preResolved = 0;
  budget.charge(block, op);
  if (!plan.isMacro())
    return;
  // The evaluator fails at a place it cannot hold; only the failing edge is
  // emitted, and the terminator with it.
  if (const auto failure = plan.refusesTerminator(body, bb)) {
    budget.refuseCall(block, op, *failure);
    return;
  }
  const auto &term = bb.terminator;
  if (term.value) {
    read(*term.value);
    if (term.kind == MirTerminatorKind::Return &&
        body.returnType.kind == SemanticType::Reference)
      ir.CreateStore(path(*term.value, true, true), slot(1));
  }
  if (term.kind == MirTerminatorKind::Return &&
      address.kind == MirBodyKind::Constructor) {
    auto &ctor = *plan.mir().findConstructorInstance(address.owner);
    budget.debit(block, op,
                 exact(plan.mir().findClassInstance(ctor.owner)->type, self),
                 ValueBudget);
  }
}
void ProceduralFrame::charge(MirBlockId block, MirInstructionId op) {
  // The existing LLVM path exposes precisely which operations can
  // report an intervening error. Extend a dominating dispatch only on
  // its unshared success edge, before any call, store or other effect.
  auto *here = ir.GetInsertBlock();
  if (op && here == dispatchEnd && dispatchCall &&
      dispatchCall->getArgOperand(4) == ir.getInt64(block) &&
      std::ranges::none_of(*here, [](llvm::Instruction &i) {
        return i.mayHaveSideEffects() || llvm::isa<llvm::CallBase>(i);
      })) {
    auto count = llvm::cast<llvm::ConstantInt>(dispatchCall->getArgOperand(1))
                     ->getZExtValue();
    auto first = llvm::cast<llvm::ConstantInt>(dispatchCall->getArgOperand(5))
                     ->getZExtValue();
    if (first + count == op) {
      dispatchCall->setArgOperand(1, ir.getInt64(count + 1));
      return;
    }
  }
  account(block, op, ir.getInt64(1), DispatchBudget);
}
// Entry checks depth before any nested call. The final permitted caller
// can still push its site so the rejected callee reports the whole chain.
void ProceduralFrame::push(MirBlockId block, MirInstructionId op, bool macro,
                           uint64_t tag) {
  Request req{ir, request};
  auto *depth = req.read(Depth);
  Request caller{
      ir, ir.CreateGEP(ir.getInt64Ty(),
                       req.at(macro ? unsigned(SyntaxWords) : unsigned(Trace)),
                       ir.CreateMul(depth, ir.getInt64(3)))};
  caller.set(0, owner);
  caller.set(1, block | tag);
  caller.set(2, op);
  req.write(Depth, ir.CreateAdd(depth, ir.getInt64(1)));
}
// As in the evaluator, a cleanup is one call level below its caller
// whatever subobject it reaches: the objects a recipe selects are data,
// bounded by the recipe itself, not calls. Only a source call can fail
// inside another body; the trace keeps its single drop site.
void ProceduralFrame::beginCleanup(MirBlockId block, MirInstructionId op,
                                   bool macro) {
  Request req{ir, request};
  debit(block, op, 1, ValueBudget);
  stopIf(ir.CreateICmpUGE(ir.CreateAdd(req.read(Depth), ir.getInt64(1)),
                          req.read(DepthLimit)),
         block, op, CleanupDepthBudget);
  if (macro) {
    // This checked level counts even when there is no source destructor.
    // The first unused caller slot is in bounds after the depth check.
    // Its owner is private high-water evidence, never a live trace entry.
    Request marker{ir,
                   ir.CreateGEP(ir.getInt64Ty(), req.at(SyntaxWords),
                                ir.CreateMul(req.read(Depth), ir.getInt64(3)))};
    marker.set(0, owner);
  }
}
// Keep the number of selections in the low word. The high word names
// the sequence of enclosing aggregate sizes, used only for a write.
llvm::Value *ProceduralFrame::project(MirBlockId block, MirInstructionId op,
                                      llvm::Value *base, size_t count,
                                      size_t selector, llvm::Value *aux) {
  // The node's width charges a rebuild; its selector (a field's position, a
  // payload's variant and field, none for an array's elements) tells which
  // part it names, so two parts at one address are different objects.
  if (count > UINT32_MAX || selector >= UINT32_MAX)
    throw BackendUnsupportedError("procedural path node exceeds packet");
  llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(Storage::Project)),
                         base, ir.getInt64(count | uint64_t(selector) << 32)};
  return service(0, args, aux, nullptr, block, op);
}
llvm::Value *ProceduralFrame::replacementPath() {
  auto *scratch =
      ir.CreateIntToPtr(Request{ir, request}.read(Scratch), ir.getPtrTy());
  return ir.CreateLoad(ir.getInt64Ty(),
                       ir.CreateConstGEP1_64(ir.getInt64Ty(), scratch, 1));
}
void ProceduralFrame::setReplacementPath(llvm::Value *path) {
  auto *scratch =
      ir.CreateIntToPtr(Request{ir, request}.read(Scratch), ir.getPtrTy());
  ir.CreateStore(path, ir.CreateConstGEP1_64(ir.getInt64Ty(), scratch, 1));
}
void ProceduralFrame::pushDestructor(MirBlockId block, MirInstructionId op,
                                     size_t level, llvm::Value *path) {
  Request req{ir, request};
  // Reading a projected receiver charges once per field. Constant
  // destruction diagnoses a failed read before entering the source body.
  auto *length = ir.CreateAnd(path, ir.getInt64(UINT32_MAX));
  if (level || !llvm::isa<llvm::ConstantInt>(length) ||
      !llvm::cast<llvm::ConstantInt>(length)->isZero()) {
    auto *steps = req.read(Steps);
    auto *limit = req.read(StepLimit);
    auto *failed = llvm::BasicBlock::Create(ir.getContext(), "drop.unavailable",
                                            ir.GetInsertBlock()->getParent());
    auto *ready = llvm::BasicBlock::Create(ir.getContext(), "drop.ready",
                                           ir.GetInsertBlock()->getParent());
    ir.CreateCondBr(ir.CreateICmpULT(ir.CreateSub(limit, steps), length),
                    failed, ready);
    ir.SetInsertPoint(failed);
    req.write(Steps, limit);
    locate(block, op, ConstantEvaluationFailure::ResourceLimit);
    req.set(Detail, CleanupPathBudget);
    req.set(Site, level);
    ir.CreateRet(ir.getFalse());
    ir.SetInsertPoint(ready);
    req.write(Steps, ir.CreateAdd(steps, length));
  }
  ir.CreateStore(path, ir.CreateIntToPtr(req.read(Scratch), ir.getPtrTy()));
  // The cleanup's own level: instruction zero marks it, and its block word
  // carries the recipe level of the destructor (the decoder checks that a
  // destructor is reached there), so repeated calls through a recursive
  // destructor cannot coalesce into one edge.
  if (block > UINT32_MAX || level > UINT32_MAX)
    throw std::logic_error("procedural cleanup marker out of range");
  push(block, 0, true, uint64_t(level) << 32);
  push(block, op, true);
}
void ProceduralFrame::pop() {
  Request req{ir, request};
  req.write(Depth, ir.CreateSub(req.read(Depth), ir.getInt64(1)));
}

llvm::Value *ProceduralFrame::storage(macro_abi::Storage kind, MirBlockId block,
                                      MirInstructionId op, llvm::Value *value,
                                      uint64_t type, llvm::Value *aux) {
  llvm::Value *args[] = {ir.getInt64(static_cast<uint64_t>(kind)),
                         value ? ir.CreatePtrToInt(value, ir.getInt64Ty())
                               : ir.getInt64(0),
                         ir.getInt64(type)};
  llvm::Value *length = aux;
  if (kind == macro_abi::Storage::Local || kind == macro_abi::Storage::Static ||
      kind == macro_abi::Storage::Derive) {
    auto *scratch =
        ir.CreateIntToPtr(Request{ir, request}.read(Scratch), ir.getPtrTy());
    length = ir.CreateLoad(ir.getInt64Ty(),
                           ir.CreateConstGEP1_64(ir.getInt64Ty(), scratch, 1));
  }
  auto *answer = service(0, args, length, nullptr, block, op);
  if (kind == Storage::Read) {
    // Like a reference return, publish the path only after the storage
    // service has checked the address, access and projection budget.
    Request req{ir, request};
    auto *scratch = ir.CreateIntToPtr(req.read(Scratch), ir.getPtrTy());
    ir.CreateStore(req.read(TextSize),
                   ir.CreateConstGEP1_64(ir.getInt64Ty(), scratch, 1));
  }
  return ir.CreateIntToPtr(answer, ir.getPtrTy());
}
llvm::Value *ProceduralFrame::textAnswer() {
  return Request{ir, request}.read(TextSize);
}
// Every service call stores the same packet words, calls the worker and tests
// its status, and a macro can have tens of thousands of them. One internal
// function per shape holds that code. The calls differ only in its arguments:
// request, text size, three operands, the site or the place a failed storage
// service is recorded at, and a rooted place's token and base.
static llvm::Function *serviceFunction(llvm::Module &module, bool storage,
                                       bool rooted) {
  const llvm::StringRef name = !storage ? "gti.service"
                               : rooted ? "gti.storage.rooted"
                                        : "gti.storage";
  if (auto *found = module.getFunction(name))
    return found;
  auto &context = module.getContext();
  llvm::IRBuilder<> ir(context);
  constexpr unsigned operands = 2, place = operands + 3;
  const unsigned root = place + (storage ? 3 : 1);
  std::vector<llvm::Type *> types{ir.getPtrTy()};
  types.resize(root + (rooted ? 2 : 0), ir.getInt64Ty());
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(ir.getInt1Ty(), types, false),
      llvm::GlobalValue::InternalLinkage, name, module);
  const auto argument = [&](unsigned at) -> llvm::Value * {
    return function->getArg(at);
  };
  ir.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", function));
  Request req{ir, argument(0)};
  req.write(ServiceSite, storage ? ir.getInt64(0) : argument(place));
  req.write(TextSize, argument(1));
  for (unsigned i = 0; i < 3; ++i)
    req.write(First + i, argument(operands + i));
  req.write(RootToken, rooted ? argument(root) : ir.getInt64(0));
  req.write(RootBase, rooted ? argument(root + 1) : ir.getInt64(0));
  auto *status = ir.CreateCall(
      llvm::FunctionType::get(ir.getInt32Ty(), {ir.getPtrTy(), ir.getInt64Ty()},
                              false),
      ir.CreateIntToPtr(req.read(Callback), ir.getPtrTy()),
      {argument(0), ir.getInt64(SyntaxWords)});
  auto *ok = llvm::BasicBlock::Create(context, "ok", function);
  auto *failed = llvm::BasicBlock::Create(context, "failed", function);
  ir.CreateCondBr(ir.CreateICmpEQ(status, ir.getInt32(Success)), ok, failed);
  ir.SetInsertPoint(ok);
  ir.CreateRet(ir.getTrue());
  ir.SetInsertPoint(failed);
  if (storage) {
    req.write(Owner, argument(place));
    req.write(Block, argument(place + 1));
    req.write(Instruction, argument(place + 2));
  }
  ir.CreateRet(ir.getFalse());
  return function;
}
llvm::Value *ProceduralFrame::service(MirInstructionId site,
                                      std::span<llvm::Value *> args,
                                      llvm::Value *textSize,
                                      llvm::Type *textResult, MirBlockId block,
                                      MirInstructionId op) {
  const auto [token, base] = std::exchange(rootWords, {});
  const bool rooted = token || base;
  if (site && rooted)
    throw std::logic_error("a syntax service names no root");
  auto *body = ir.GetInsertBlock()->getParent();
  auto *zero = ir.getInt64(0);
  std::vector<llvm::Value *> values{request, textSize ? textSize : zero};
  for (unsigned i = 0; i < 3; ++i)
    values.push_back(i < args.size() ? args[i] : zero);
  if (site)
    values.push_back(ir.getInt64(site));
  else
    values.insert(values.end(),
                  {ir.getInt64(owner), ir.getInt64(block), ir.getInt64(op)});
  if (rooted)
    values.insert(values.end(),
                  {token ? token : zero,
                   base ? ir.CreatePtrToInt(base, ir.getInt64Ty()) : zero});
  auto *success =
      ir.CreateCall(serviceFunction(*body->getParent(), !site, rooted), values);
  auto *ok = llvm::BasicBlock::Create(ir.getContext(), "service.ok", body);
  ir.CreateCondBr(success, ok, stopped());
  ir.SetInsertPoint(ok);
  Request req{ir, request};
  auto *answer = req.read(Answer);
  if (textResult) {
    auto *view =
        ir.CreateInsertValue(llvm::PoisonValue::get(textResult),
                             ir.CreateIntToPtr(answer, ir.getPtrTy()), 0);
    return ir.CreateInsertValue(view, req.read(TextSize), 1);
  }
  return answer;
}

std::pair<llvm::Value *, llvm::Value *> rootWords(Session &session,
                                                  llvm::IRBuilder<> &ir,
                                                  Places &memory,
                                                  const MirPlace &place) {
  uint64_t id = 0;
  if (place.root == MirPlaceRootKind::Binding)
    id = place.binding;
  else if (place.root == MirPlaceRootKind::Symbol)
    id = place.symbol;
  // A parameter pack element is its own object, registered by address as
  // before; so is a root this body has no exact storage for. A name a
  // destructuring introduces is its binding's: found by address, a later
  // object of the frame at that address would inherit its root.
  if (!id || id > UINT32_MAX || !memory.heldStorage(place) ||
      (!place.projections.empty() &&
       place.projections.front().kind == MirProjectionKind::PackElement))
    return {};
  auto [base, type] = memory.rootOf(place);
  if (!base)
    return {};
  const uint64_t size = session.layouts().get(type).size;
  if (size >= (uint64_t{1} << 30))
    throw BackendUnsupportedError("unsupported procedural local size");
  return {
      ir.getInt64(
          id | size << 32 |
          (place.root == MirPlaceRootKind::Symbol ? macro_abi::rootSymbol : 0)),
      base};
}
std::pair<llvm::Value *, llvm::Value *>
addressRootWords(Session &session, llvm::IRBuilder<> &ir, Places &memory,
                 const MirPlace &place) {
  auto words = rootWords(session, ir, memory, place);
  if (!words.first && place.root == MirPlaceRootKind::This)
    return {ir.getInt64(macro_abi::rootReceiver), nullptr};
  // Through a loan the address is in the loan's referent, which the host
  // finds by its capture, owner or region slot, never by this frame.
  if (!words.first && place.root == MirPlaceRootKind::Loan)
    return {ir.getInt64(macro_abi::rootBorrowed), nullptr};
  if (words.first &&
      memory.rootOf(place).second.kind == SemanticType::Reference)
    words.first =
        ir.CreateOr(words.first, ir.getInt64(macro_abi::rootBorrowed));
  return words;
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
  const bool hosted =
      plan.isMacro() && plan.scratchSize() > macro_abi::stackScratchWords;
  auto *scratchGiven = hosted ? block("scratch") : nullptr;
  Request req{ir, entry->getArg(0)};
  ir.CreateCondBr(
      ir.CreateAnd(
          ir.CreateIsNotNull(req.base),
          plan.isMacro()
              ? ir.CreateICmpUGE(entry->getArg(1), ir.getInt64(SyntaxWords))
              : ir.CreateICmpEQ(entry->getArg(1), ir.getInt64(Words))),
      header, invalid);
  ir.SetInsertPoint(header);
  auto *input = req.read(Input);
  auto *arg = ir.CreateTrunc(input, ir.getInt32Ty());
  auto *canonical = ir.CreateICmpEQ(input, ir.CreateSExt(arg, ir.getInt64Ty()));
  if (plan.isMacro()) {
    canonical = ir.CreateAnd(ir.CreateIsNotNull(input),
                             ir.CreateIsNotNull(req.read(Callback)));
    auto *depth = req.read(DepthLimit);
    auto *size = ir.CreateAdd(ir.getInt64(SyntaxWords),
                              ir.CreateMul(depth, ir.getInt64(3)));
    canonical = ir.CreateAnd(
        canonical, ir.CreateICmpULE(depth, ir.getInt64(maxSyntaxDepth())));
    canonical =
        ir.CreateAnd(canonical, ir.CreateICmpEQ(size, entry->getArg(1)));
    for (auto word : {RequestIdentity, Generation})
      canonical = ir.CreateAnd(canonical, ir.CreateIsNotNull(req.read(word)));
    arg = req.at(Input);
  }
  ir.CreateCondBr(
      ir.CreateAnd(
          canonical,
          ir.CreateICmpEQ(
              req.read(Version),
              ir.getInt64(plan.isMacro() ? entryVersion(hosted) : version))),
      hosted ? scratchGiven : invoke, invalid);
  if (hosted) {
    // The host's block: present, and at least this entry's scratch words.
    ir.SetInsertPoint(scratchGiven);
    auto *counted = block("scratch.count");
    ir.CreateCondBr(ir.CreateIsNotNull(req.read(Scratch)), counted, invalid);
    ir.SetInsertPoint(counted);
    auto *words = ir.CreateLoad(
        ir.getInt64Ty(), ir.CreateIntToPtr(req.read(Scratch), ir.getPtrTy()));
    ir.CreateCondBr(ir.CreateICmpUGE(words, ir.getInt64(plan.scratchSize())),
                    invoke, invalid);
  }
  ir.SetInsertPoint(invalid);
  ir.CreateRet(ir.getInt32(Invalid));
  ir.SetInsertPoint(invoke);
  for (unsigned word = Steps; word < Trace; ++word)
    req.set(word, 0);
  if (plan.isMacro())
    req.write(Invocations, ir.CreateAdd(req.read(Invocations), ir.getInt64(1)));
  auto *storage = plan.isMacro() ? ir.getInt64Ty() : ir.getInt32Ty();
  auto *result = ir.CreateAlloca(storage);
  if (plan.isMacro()) {
    // Small scratch is a zeroed stack array; larger scratch is the host's
    // zeroed block, after its count word.
    llvm::Value *slots = nullptr;
    if (hosted) {
      slots = ir.CreateConstGEP1_64(
          ir.getInt64Ty(), ir.CreateIntToPtr(req.read(Scratch), ir.getPtrTy()),
          1);
    } else {
      slots = ir.CreateAlloca(ir.getInt64Ty(), ir.getInt64(plan.scratchSize()));
      for (size_t i = 0; i < plan.scratchSize(); ++i)
        ir.CreateStore(ir.getInt64(0),
                       ir.CreateConstGEP1_64(ir.getInt64Ty(), slots, i));
    }
    req.set(NativeLayout, 0);
    req.set(StackBytes, 0);
    req.write(Scratch, ir.CreatePtrToInt(slots, ir.getInt64Ty()));
  }
  auto *call = ir.CreateCall(helper, {result, req.base, arg});
  if (plan.isMacro())
    req.set(Scratch, 0);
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
namespace {
// llvm.memcpy may call the C library, by size and target. Every copy here has
// a fixed size, so ask for the form that is always expanded in place.
// From this size a copy or a zero fill runs in one internal loop. Written out
// in line, its code and the time to generate it grow with the object's size.
constexpr uint64_t loopBytes = 256;
// gti.copy(target, source, size) or, without `copy`, gti.clear(target, null,
// size). It also makes the copies whose two places may overlap, such as one
// member of a union assigned to another. So, like memmove, it runs downwards
// when the target lies above the source. It also copies padding, as memcpy
// does. No service reads padding, and no reply holds an object's bytes.
llvm::Function *bulkLoop(llvm::Module &module, bool copy) {
  const llvm::StringRef name = copy ? "gti.copy" : "gti.clear";
  if (auto *found = module.getFunction(name))
    return found;
  auto &context = module.getContext();
  llvm::IRBuilder<> ir(context);
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(ir.getVoidTy(),
                              {ir.getPtrTy(), ir.getPtrTy(), ir.getInt64Ty()},
                              false),
      llvm::GlobalValue::InternalLinkage, name, module);
  auto *target = function->getArg(0), *source = function->getArg(1),
       *size = function->getArg(2);
  const auto block = [&](const char *label) {
    return llvm::BasicBlock::Create(context, label, function);
  };
  const auto move = [&](llvm::Value *at, unsigned step) {
    auto *unit = ir.getIntNTy(step * 8);
    llvm::Value *value = llvm::ConstantInt::get(unit, 0);
    if (copy)
      value = ir.CreateAlignedLoad(
          unit, ir.CreateGEP(ir.getInt8Ty(), source, at), llvm::Align(1));
    ir.CreateAlignedStore(value, ir.CreateGEP(ir.getInt8Ty(), target, at),
                          llvm::Align(1));
  };
  // Moves units of `step` bytes while `more`, from offset `from` on (upwards)
  // or below it (downwards). Returns the offset it stops at.
  const auto run = [&](llvm::Value *from, unsigned step, bool up) {
    auto *before = ir.GetInsertBlock();
    auto *test = block("test"), *body = block("body"), *done = block("done");
    ir.CreateBr(test);
    ir.SetInsertPoint(test);
    auto *at = ir.CreatePHI(ir.getInt64Ty(), 2);
    at->addIncoming(from, before);
    auto *width = ir.getInt64(step);
    auto *next = up ? ir.CreateAdd(at, width) : ir.CreateSub(at, width);
    ir.CreateCondBr(up ? ir.CreateICmpULE(next, size)
                       : ir.CreateICmpUGE(at, width),
                    body, done);
    ir.SetInsertPoint(body);
    move(up ? static_cast<llvm::Value *>(at) : next, step);
    ir.CreateBr(test);
    at->addIncoming(next, body);
    ir.SetInsertPoint(done);
    return at;
  };
  ir.SetInsertPoint(block("entry"));
  if (copy) {
    auto *up = block("up"), *down = block("down");
    ir.CreateCondBr(ir.CreateICmpULE(target, source), up, down);
    // Whole words first in either direction, then the bytes that are left.
    ir.SetInsertPoint(down);
    run(run(size, 8, false), 1, false);
    ir.CreateRetVoid();
    ir.SetInsertPoint(up);
  }
  run(run(ir.getInt64(0), 8, true), 1, true);
  ir.CreateRetVoid();
  return function;
}
// Whether an object is loaded only to be stored.
bool onlyStored(const llvm::LoadInst &load) {
  return load.isSimple() && !load.use_empty() &&
         llvm::all_of(load.users(), [&](const llvm::User *user) {
           const auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
           return store && store->isSimple() &&
                  store->getValueOperand() == &load;
         });
}
// Whether its first store follows with nothing written between, so that the
// store can read the object where the load did.
bool storedAtOnce(const llvm::LoadInst &load) {
  for (const auto *next = load.getNextNode(); next; next = next->getNextNode())
    if (next->mayWriteToMemory())
      return load.hasOneUse() && *load.user_begin() == next;
  return false;
}
// The image may not call memcpy, memmove or memset, so every copy of a fixed
// size is either expanded in line or, if large, made by the loop above. So are
// zero fills and whole objects loaded only to be stored. LLVM has no memmove
// that it must expand in line, so the loop makes those of every size.
void expandCopies(llvm::Function &function) {
  auto &module = *function.getParent();
  const auto &layout = module.getDataLayout();
  std::vector<llvm::Instruction *> work;
  for (auto &block : function)
    for (auto &op : block)
      if (llvm::isa<llvm::MemCpyInst, llvm::MemMoveInst, llvm::StoreInst,
                    llvm::LoadInst>(op))
        work.push_back(&op);
  // Whole-object stores and then their loads, erased once `work` is done.
  std::vector<llvm::Instruction *> moved;
  llvm::IRBuilder<> ir(module.getContext());
  const auto loop = [&](llvm::Value *target, llvm::Value *source,
                        uint64_t size) {
    ir.CreateCall(
        bulkLoop(module, source != nullptr),
        {target,
         source ? source : llvm::ConstantPointerNull::get(ir.getPtrTy()),
         ir.getInt64(size)});
  };
  for (auto *op : work) {
    ir.SetInsertPoint(op);
    if (auto *copy = llvm::dyn_cast<llvm::MemTransferInst>(op)) {
      const bool overlaps = llvm::isa<llvm::MemMoveInst>(copy);
      const auto *length = llvm::dyn_cast<llvm::ConstantInt>(copy->getLength());
      if (!length)
        continue;
      if ((overlaps || length->getZExtValue() >= loopBytes) &&
          !copy->isVolatile())
        loop(copy->getRawDest(), copy->getRawSource(), length->getZExtValue());
      else if (!overlaps && !copy->isForceInlined())
        ir.CreateMemCpyInline(copy->getRawDest(), copy->getDestAlign(),
                              copy->getRawSource(), copy->getSourceAlign(),
                              copy->getLength(), copy->isVolatile());
      else
        continue;
      copy->eraseFromParent();
      continue;
    }
    auto *type = llvm::getLoadStoreType(op);
    if (!type->isAggregateType() || layout.getTypeStoreSize(type) < loopBytes)
      continue;
    const uint64_t size = layout.getTypeStoreSize(type);
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(op)) {
      const auto *value =
          llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
      if (!value || !value->isNullValue() || !store->isSimple())
        continue;
      loop(store->getPointerOperand(), nullptr, size);
      store->eraseFromParent();
    } else if (auto *load = llvm::cast<llvm::LoadInst>(op); onlyStored(*load)) {
      // The value is the object as it was at the load, also if a store comes
      // later: then it waits in a slot of its own.
      auto *source = load->getPointerOperand();
      if (!storedAtOnce(*load)) {
        auto &entry = load->getFunction()->getEntryBlock();
        llvm::IRBuilder<> top(&entry, entry.getFirstInsertionPt());
        auto *slot = top.CreateAlloca(type, nullptr, "moved");
        slot->setAlignment(layout.getPrefTypeAlign(type));
        loop(slot, source, size);
        source = slot;
      }
      for (auto *user : load->users()) {
        ir.SetInsertPoint(llvm::cast<llvm::StoreInst>(user));
        loop(llvm::getPointerOperand(user), source, size);
        moved.push_back(llvm::cast<llvm::StoreInst>(user));
      }
      moved.push_back(load);
    }
  }
  for (auto *op : moved)
    op->eraseFromParent();
}
// A procedural host image imports nothing, so code generation may use only
// what every supported target expands inline. Anything else is refused on
// every host, not only on the one whose target would call the C library
// (trunc, floor, fmod, memcpy, ...) or the compiler's (__divti3, ...). The
// emitted object's symbol table is still checked after this.
//
// The backend's lowering also creates these, and no macro reaches them:
// - memmove copies failure channels. A procedural body has one channel, its
//   caller's request, and copying it to itself emits nothing. A block with an
//   active failure only returns (Bodies::emit), so no cleanup terminator is
//   lowered. Drops run in destroyProcedural, not in the generated cleanup
//   functions, whose copies follow a runtime service call in any case.
// - trunc belongs to the checked float conversions, which avoid it in a
//   procedural session (scalar.cpp).
// - memcpy of a run-time length belongs to a range relocation, which is a
//   storage service here (ProceduralLowering::storageCall).
// Every other declaration is a runtime service or a C function, an import.
void requireInline(const llvm::Module &module) {
  for (const auto &function : module) {
    if (function.isDeclaration() && !function.use_empty())
      switch (function.getIntrinsicID()) {
      case llvm::Intrinsic::sadd_with_overflow:
      case llvm::Intrinsic::ssub_with_overflow:
      case llvm::Intrinsic::smul_with_overflow:
      case llvm::Intrinsic::uadd_with_overflow:
      case llvm::Intrinsic::usub_with_overflow:
      case llvm::Intrinsic::umul_with_overflow:
        if (function.getArg(0)->getType()->getIntegerBitWidth() <= 64)
          break;
        [[fallthrough]];
      default:
        throw BackendUnsupportedError("procedural host may import " +
                                      function.getName().str());
      // Memory operations LLVM must expand, unlike llvm.memcpy and llvm.memset.
      case llvm::Intrinsic::memcpy_inline:
      case llvm::Intrinsic::memset_inline:
      // One instruction on every target, or none.
      case llvm::Intrinsic::trap:
      case llvm::Intrinsic::assume:
        break;
      }
    for (const auto &block : function)
      for (const auto &op : block) {
        auto *integer = llvm::dyn_cast<llvm::IntegerType>(op.getType());
        const bool wide = integer && integer->getBitWidth() > 64;
        switch (op.getOpcode()) {
        case llvm::Instruction::Mul:
        case llvm::Instruction::SDiv:
        case llvm::Instruction::UDiv:
        case llvm::Instruction::SRem:
        case llvm::Instruction::URem:
        case llvm::Instruction::Shl:
        case llvm::Instruction::LShr:
        case llvm::Instruction::AShr:
        case llvm::Instruction::FPToSI:
        case llvm::Instruction::FPToUI:
          if (!wide)
            break;
          [[fallthrough]];
        case llvm::Instruction::FRem:
          throw BackendUnsupportedError(
              std::string("procedural host may import a library routine for ") +
              op.getOpcodeName());
        case llvm::Instruction::SIToFP:
        case llvm::Instruction::UIToFP:
          if (op.getOperand(0)->getType()->getIntegerBitWidth() > 64)
            throw BackendUnsupportedError(
                "procedural host may import a wide integer conversion");
          break;
        default:
          break;
        }
      }
  }
}
} // namespace
// A macro image holds no constant's address: a constant whose value holds
// addresses has zero there, and the request fills its own copy in
// (ProceduralWork::fillAddresses). Only text may be addressed.
void checkMacroImage(const llvm::Module &module) {
  for (const auto &global : module.globals()) {
    if (!global.hasInitializer())
      continue;
    std::vector<const llvm::Constant *> pending{global.getInitializer()};
    while (!pending.empty()) {
      const auto *item = pending.back();
      pending.pop_back();
      if (const auto *target = llvm::dyn_cast<llvm::GlobalValue>(item)) {
        if (!target->getName().starts_with("gti.text"))
          throw ProceduralImageDefect("its image holds the address of " +
                                      target->getName().str());
        continue;
      }
      for (const auto &operand : item->operands())
        if (const auto *constant = llvm::dyn_cast<llvm::Constant>(operand))
          pending.push_back(constant);
    }
  }
}
std::string proceduralImageDefectReport(std::string_view macro,
                                        std::string_view defect) {
  return "internal compiler error: native code for the procedural macro '" +
         std::string(macro) + "' is defective: " + std::string(defect);
}
ProceduralObject ProceduralObject::emit(const ProceduralLowering &plan,
                                        std::string *ir) {
  native_llvm::Session session(plan);
  native_llvm::checkProceduralSizes(session);
  native_llvm::lowerProceduralProgram(session);
  // Before the frames are counted: a large object that waits for its store
  // takes a stack slot, and the loops are calls.
  for (auto &function : session.module())
    expandCopies(function);
  native_llvm::boundProceduralFrames(session);
  native_llvm::emitEntry(session);
  // The entry runs on the stack the host adds to the limit, so it is not
  // counted.
  expandCopies(*session.module().getFunction(plan.symbol()));
  for (const auto &global : session.module().globals())
    if (!plan.isMacro() || !global.isConstant() ||
        !global.hasPrivateLinkage() || !global.hasInitializer() ||
        (!global.getName().starts_with("gti.constant.") &&
         (!global.getName().starts_with("gti.text") ||
          !global.getValueType()->isArrayTy() ||
          !global.getValueType()->getArrayElementType()->isIntegerTy(8))))
      throw BackendUnsupportedError("unexpected procedural module data");
  if (!session.module().alias_empty())
    throw BackendUnsupportedError("unexpected procedural module storage");
  requireInline(session.module());
  // Of the module as it is emitted. Session::emitObject runs LLVM's verifier on
  // it as well, for macros in every mode.
  if (plan.isMacro())
    checkMacroImage(session.module());
  auto artifact = session.emitObject(ir);
  if (artifact.objects.size() != 1)
    throw std::logic_error("expected one procedural host object");
  auto &bytes = artifact.objects.front();
  verifyCompiledScalarObject(bytes, plan.host(), {plan.symbol()}, {});
  return ProceduralObject(plan, std::move(bytes));
}
} // namespace lang
