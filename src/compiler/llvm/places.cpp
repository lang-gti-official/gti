#include "places.h"
#include "placement.h"

#include <algorithm>
#include <llvm/Analysis/ValueTracking.h>

namespace lang::native_llvm {

Places::Places(Session &session, llvm::IRBuilder<> &ir, const MirBody &body,
               std::vector<llvm::Value *> &values, Scalars::Guard guard,
               const MirLambdaInstance *lambda,
               std::span<const ConcretePackParameter> packs)
    : session(session), ir(ir), body(body), values(values),
      guard(std::move(guard)), lambda(lambda), loans(body.loans.size() + 1),
      loanTypes(body.loans.size() + 1), selectedValues(body.values.size() + 1) {
  for (const auto &pack : packs) {
    if (!pack.binding || pack.type.kind != SemanticType::TypePack ||
        !pack.type.concretePack ||
        !packParameters.emplace(pack.binding, pack.type).second)
      throw std::logic_error(
          "LLVM parameter map contains an invalid concrete pack");
  }
}

Places::Key Places::key(const MirPlace &place) {
  return {place.root,
          place.root == MirPlaceRootKind::Binding     ? place.binding
          : place.root == MirPlaceRootKind::Temporary ? place.temporary
          : place.root == MirPlaceRootKind::Symbol    ? place.symbol
          : place.root == MirPlaceRootKind::Loan      ? place.loan
                                                      : place.value,
          place.root == MirPlaceRootKind::Binding  ? place.symbol
          : place.root == MirPlaceRootKind::Symbol ? place.capture
                                                   : 0};
}
llvm::Value *Places::slot(llvm::Type *type) {
  llvm::IRBuilder<> entry(
      &ir.GetInsertBlock()->getParent()->getEntryBlock(),
      ir.GetInsertBlock()->getParent()->getEntryBlock().begin());
  return entry.CreateAlloca(type);
}
std::optional<std::size_t> Places::packElement(const MirPlace &place) const {
  if (place.root != MirPlaceRootKind::Binding || place.projections.empty() ||
      place.projections.front().kind != MirProjectionKind::PackElement ||
      !place.projections.front().constantIndex)
    return std::nullopt;
  const auto found = packParameters.find(place.binding);
  if (found == packParameters.end())
    return std::nullopt;
  const auto index =
      static_cast<std::size_t>(*place.projections.front().constantIndex);
  if (index >= found->second.arguments.size())
    throw std::logic_error(
        "LLVM PackElement projection exceeds its concrete parameter pack");
  const auto root = std::find_if(
      body.places.begin(), body.places.end(), [&](const MirPlace &candidate) {
        return candidate.root == MirPlaceRootKind::Binding &&
               candidate.binding == place.binding &&
               candidate.projections.empty() && candidate.type == found->second;
      });
  if (root == body.places.end())
    throw std::logic_error(
        "LLVM PackElement projection lost its exact parameter root");
  return index;
}
llvm::GlobalVariable *Places::enumeratorStorage(const MirPlace &place) {
  const auto *symbol = session.program().findSymbol(place.symbol);
  const auto *declaration =
      symbol && symbol->kind == SymbolKind::Enumerator &&
              place.access == AccessMode::ReadOnly && place.projections.empty()
          ? session.program().findEnumDeclaration(place.type)
          : nullptr;
  if (!declaration || declaration->payload ||
      !session.mir().findIntegralEnum(place.type))
    return nullptr;
  const auto enumerator = std::find_if(
      declaration->enumerators.begin(), declaration->enumerators.end(),
      [&](const auto &candidate) { return candidate.name == symbol->name; });
  auto *storage = llvm::dyn_cast<llvm::IntegerType>(
      session.layouts().get(place.type).storage);
  if (enumerator == declaration->enumerators.end() || !storage)
    return nullptr;
  const auto name = "__gti_native_v1_enumerator" + std::to_string(place.symbol);
  if (auto *existing = session.module().getNamedGlobal(name))
    return existing;
  auto *global = new llvm::GlobalVariable(
      session.module(), storage, true, llvm::GlobalValue::InternalLinkage,
      integerConstant(storage, enumerator->value.negative,
                      enumerator->value.magnitude),
      name);
  global->setAlignment(
      llvm::Align(session.layouts().get(place.type).alignment));
  return global;
}
void Places::allocate(
    const std::map<SymbolId, llvm::GlobalVariable *> &globals) {
  for (const auto &place : body.places) {
    if (roots.contains(key(place)))
      continue;
    if (!place.projections.empty())
      continue;
    if (place.root != MirPlaceRootKind::Binding &&
        place.root != MirPlaceRootKind::Temporary &&
        place.root != MirPlaceRootKind::Symbol)
      continue;
    if (place.root == MirPlaceRootKind::Binding &&
        place.type.kind == SemanticType::TypePack) {
      const auto pack = packParameters.find(place.binding);
      if (!place.projections.empty() || pack == packParameters.end() ||
          pack->second != place.type)
        throw BackendUnsupportedError(
            "LLVM TypePack storage requires an exact concrete parameter map");
      continue;
    }
    if (place.root == MirPlaceRootKind::Symbol && place.capture != 0) {
      if (body.kind != MirBodyKind::Lambda || !lambda ||
          place.capture > lambda->captureTypes.size() ||
          place.capture > lambda->captureSymbols.size() ||
          lambda->captureSymbols[place.capture - 1] != place.symbol)
        throw std::logic_error(
            "LLVM capture place lost its exact lambda owner");
      continue;
    }
    if (place.root == MirPlaceRootKind::Symbol &&
        !globals.contains(place.symbol)) {
      // A place rooted at an integral enumerator designates that named
      // constant; it is read-only storage holding the enumerator's value.
      auto *constant = enumeratorStorage(place);
      if (!constant)
        throw BackendUnsupportedError(
            "LLVM symbol place requires declared global storage");
      roots.try_emplace(key(place), Root{constant, place.type});
      continue;
    }
    auto *storage = globals.contains(place.symbol) &&
                            (place.root == MirPlaceRootKind::Symbol ||
                             body.kind == MirBodyKind::Module)
                        ? globals.at(place.symbol)
                        : slot(session.layouts().get(place.type).storage);
    roots.try_emplace(key(place), Root{storage, place.type});
  }
  for (const auto &loan : body.loans) {
    loans.at(loan.id) = slot(session.layouts().pointer());
    if (const auto *source = body.findPlace(loan.source)) {
      loanTypes.at(loan.id) = source->type.kind == SemanticType::Reference
                                  ? source->type.arguments.at(0)
                                  : source->type;
    }
  }
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.result &&
          instruction.operation == MirOperation::PayloadExtract &&
          instruction.payloadExtractionKind &&
          isReferencePayloadBinding(*instruction.payloadExtractionKind))
        selectedValues.at(*instruction.result) = true;
      if (instruction.loan &&
          (instruction.kind == MirInstructionKind::Call ||
           instruction.kind == MirInstructionKind::CallBody ||
           instruction.kind == MirInstructionKind::Construct ||
           instruction.kind == MirInstructionKind::Borrow))
        loanTypes.at(*instruction.loan) = instruction.info.type;
    }
}
llvm::Value *Places::load(llvm::Value *address, const SemanticType &type) {
  if (addressValue(session.mir(), type))
    return address;
  // A value-form type is loaded from storage, so the operand must be an
  // address. Emitting a load from an already-loaded aggregate produces a
  // module LLVM rejects only after the whole program is generated, which
  // hides the operation that lost its address.
  if (!address || !address->getType()->isPointerTy())
    throw std::logic_error(
        "LLVM load of a value-form type requires an address operand, kind " +
        std::to_string(static_cast<int>(type.kind)));
  auto *value = ir.CreateLoad(session.layouts().get(type).storage, address);
  return type == SemanticType::Bool ? ir.CreateTrunc(value, ir.getInt1Ty())
                                    : value;
}
void Places::store(llvm::Value *value, llvm::Value *address,
                   const SemanticType &type) {
  if (addressValue(session.mir(), type)) {
    if (needsHierarchyTransfer(session.mir(), type))
      throw BackendUnsupportedError(
          "LLVM hierarchy storage requires its exact fresh destination, not "
          "object-byte transport");
    if (value == address)
      return;
    const auto layout = session.layouts().get(type);
    const llvm::MaybeAlign alignment(layout.alignment);
    // The value of an address-form type is its source's address. Two members
    // of one union can hold the record at different offsets, so unless both
    // are locals of their own, the source and the target may overlap.
    const auto *source = llvm::getUnderlyingObject(value);
    const auto *target = llvm::getUnderlyingObject(address);
    const bool distinct = source != target &&
                          llvm::isa<llvm::AllocaInst>(source) &&
                          llvm::isa<llvm::AllocaInst>(target);
    if (session.procedural()) {
      // The private host library cannot acquire a libc dependency when
      // LLVM selects a copy for a fixed-size aggregate. ProceduralObject::emit
      // expands the overlapping copies, which LLVM cannot be told to.
      if (distinct)
        ir.CreateMemCpyInline(address, alignment, value, alignment,
                              ir.getInt64(layout.size));
      else
        ir.CreateMemMove(address, alignment, value, alignment, layout.size);
      return;
    }
    if (distinct)
      ir.CreateMemCpy(address, alignment, value, alignment, layout.size);
    else
      ir.CreateMemMove(address, alignment, value, alignment, layout.size);
    return;
  }
  if (type == SemanticType::Bool)
    value = ir.CreateZExt(value, ir.getInt8Ty());
  ir.CreateStore(value, address);
}
llvm::Value *Places::rootStorage(const MirPlace &place) const {
  const auto found = roots.find(key(place));
  return found == roots.end()   ? nullptr
         : found->second.formed ? found->second.formed()
                                : found->second.address;
}
llvm::Value *Places::heldStorage(const MirPlace &place) const {
  if (auto *storage = rootStorage(place))
    return storage;
  if (place.root != MirPlaceRootKind::Binding || !place.symbol)
    return nullptr;
  MirPlace binding = place;
  binding.symbol = 0;
  return rootStorage(binding);
}
void Places::rebaseConstant(SymbolId symbol,
                            std::function<llvm::Value *()> copy) {
  for (auto &[key, root] : roots)
    if (std::get<0>(key) == MirPlaceRootKind::Symbol &&
        std::get<1>(key) == symbol && std::get<2>(key) == 0)
      root.formed = copy;
}
std::pair<llvm::Value *, SemanticType> Places::rootOf(const MirPlace &place) {
  auto selected = root(place);
  return {selected.address, selected.type};
}
llvm::Value *Places::loanStorage(MirLoanId id) const {
  return id < loans.size() ? loans[id] : nullptr;
}
llvm::Value *Places::temporary(const SemanticType &type) {
  return slot(session.layouts().get(type).storage);
}
void Places::receiver(llvm::Value *address, const SemanticType &type) {
  receiverAddress = address;
  receiverType = type;
  if (body.kind != MirBodyKind::FieldInitializers)
    return;
  const auto &owner = session.layouts().instance(type);
  for (const auto &place : body.places)
    if (place.root == MirPlaceRootKind::Binding && place.projections.empty())
      for (const auto &field : owner.declaredFields)
        if (field.symbol == place.symbol)
          roots.insert_or_assign(
              key(place),
              Root{ir.CreateStructGEP(
                       session.layouts().get(type).storage, address,
                       session.layouts().fieldIndex(type, field.symbol)),
                   field.type});
}
llvm::Value *Places::loan(MirLoanId id) {
  // A closure's entry loan of one of its captures is held by the closure
  // environment for the whole call, and no ABI lane publishes it. Its
  // address is the capture slot, or the referent a borrowing capture holds;
  // neither changes during the call.
  if (const auto *record = body.findLoan(id);
      record && record->entry && record->kind == MirLoanKind::Parameter &&
      record->carriers.empty())
    if (const auto *source = body.findPlace(record->source);
        source && source->root == MirPlaceRootKind::Symbol &&
        source->capture != 0 && source->projections.empty()) {
      if (isMarkable(id))
        throw std::logic_error("LLVM marked loan read from its capture");
      auto *slot = address(source->id);
      return source->type.kind == SemanticType::Reference
                 ? load(slot, source->type)
                 : slot;
    }
  auto *address = ir.CreateLoad(session.layouts().pointer(), loans.at(id));
  if (isMarkable(id)) {
    if (!markedLoan)
      throw std::logic_error("LLVM markable loan slot without its marker test");
    markedLoan(ir.CreateIsNull(address));
  }
  return address;
}
void Places::publish(MirLoanId id, llvm::Value *address) {
  ir.CreateStore(address, loans.at(id));
}
void Places::markable(MirLoanId id) {
  if (!session.procedural())
    throw std::logic_error("LLVM loan marker outside a procedural unit");
  if (markableLoans.size() <= id)
    markableLoans.resize(id + 1);
  markableLoans[id] = true;
}
void Places::parameter(const ParameterLane &lane, llvm::Value *argument,
                       bool indirect) {
  if (lane.packElement) {
    const auto pack = packParameters.find(lane.binding);
    if (pack == packParameters.end() ||
        *lane.packElement >= pack->second.arguments.size() ||
        pack->second.arguments[*lane.packElement] != lane.type)
      throw std::logic_error(
          "LLVM ABI lane disagrees with its concrete parameter pack");
    if (!lane.materialized)
      return;
    Root root{nullptr, lane.type};
    if (addressValue(session.mir(), lane.type) && indirect) {
      root.address = argument;
    } else {
      root.address = slot(session.layouts().get(lane.type).storage);
      store(indirect ? load(argument, lane.type) : argument, root.address,
            lane.type);
    }
    if (!packElements.emplace(std::pair(lane.binding, *lane.packElement), root)
             .second)
      throw std::logic_error("LLVM concrete pack ABI lane is duplicated");
    for (const auto &entry : body.loans) {
      if (!entry.entry || entry.kind == MirLoanKind::Stored ||
          std::find(entry.carriers.begin(), entry.carriers.end(),
                    lane.binding) == entry.carriers.end())
        continue;
      const auto *source = body.findPlace(entry.source);
      if (source && packElement(*source) == lane.packElement)
        publish(entry.id, argument);
    }
    return;
  }
  for (const auto &place : body.places) {
    if (place.root != MirPlaceRootKind::Binding ||
        place.binding != lane.binding || !place.projections.empty())
      continue;
    if (place.type != lane.type)
      throw std::logic_error(
          "LLVM ABI lane disagrees with its parameter place");
    auto &target = roots.at(key(place));
    if (addressValue(session.mir(), place.type) && indirect)
      target.address = argument;
    else
      store(indirect ? load(argument, place.type) : argument, target.address,
            place.type);
  }
  for (const auto &entry : body.loans)
    if (entry.entry && entry.kind != MirLoanKind::Stored &&
        std::find(entry.carriers.begin(), entry.carriers.end(), lane.binding) !=
            entry.carriers.end())
      publish(entry.id, argument);
}
Places::Root Places::root(const MirPlace &place) {
  if (auto found = roots.find(key(place)); found != roots.end()) {
    if (found->second.formed)
      return {found->second.formed(), found->second.type};
    return found->second;
  }
  // A destructuring declaration's element place carries the introduced name in
  // `symbol` while the binding's own storage root carries none. For a
  // binding-rooted place the binding is the storage identity, so fall back to
  // it instead of treating the introduced name as separate storage. The exact
  // key above still wins, so a named root keeps its own storage.
  if (place.root == MirPlaceRootKind::Binding && place.symbol != 0) {
    MirPlace storage = place;
    storage.symbol = 0;
    if (auto found = roots.find(key(storage)); found != roots.end())
      return found->second;
  }
  if (place.root == MirPlaceRootKind::Symbol && place.capture != 0) {
    if (body.kind != MirBodyKind::Lambda || !lambda || !receiverAddress ||
        receiverType != lambda->type ||
        place.capture > lambda->captureTypes.size() ||
        place.capture > lambda->captureSymbols.size() ||
        lambda->captureSymbols[place.capture - 1] != place.symbol)
      throw std::logic_error(
          "LLVM capture access lost its exact closure environment");
    const auto index =
        session.layouts().captureIndex(receiverType, place.capture);
    return {ir.CreateStructGEP(session.layouts().get(receiverType).storage,
                               receiverAddress, index),
            lambda->captureTypes[index]};
  }
  if (place.root == MirPlaceRootKind::Loan)
    return {loan(place.loan), loanTypes.at(place.loan)};
  if (place.root == MirPlaceRootKind::This && receiverAddress)
    return {receiverAddress, receiverType};
  if (place.root == MirPlaceRootKind::Value) {
    const auto &type = body.findValue(place.value)->info.type;
    auto *value = values.at(place.value);
    if (!value)
      throw std::logic_error("LLVM place root has no dominating value");
    // A place-category Load is still a loaded value (notably a raw pointer).
    // Reference-binding extractions carry the selected referent address.
    if (selectedValues.at(place.value))
      return {value, type};
    return {arrayValue(value, type), type};
  }
  throw BackendUnsupportedError("LLVM place root has no admitted storage");
}
llvm::Value *Places::arrayValue(llvm::Value *value, const SemanticType &type) {
  if (addressValue(session.mir(), type))
    return value;
  auto *address = slot(value->getType());
  ir.CreateStore(value, address);
  return address;
}
llvm::Value *Places::advance(llvm::Value *address, const SemanticType &pointee,
                             llvm::Value *offset, bool signedOffset,
                             bool subtract) {
  offset = ir.CreateIntCast(offset, ir.getInt64Ty(), signedOffset);
  if (subtract)
    offset = ir.CreateNeg(offset);
  return ir.CreateGEP(session.layouts().get(pointee).storage, address, offset);
}
llvm::Value *Places::difference(llvm::Value *left, llvm::Value *right,
                                const SemanticType &pointee) {
  if (!session.layouts().get(pointee).size)
    throw BackendUnsupportedError(
        "LLVM pointer difference requires nonzero element storage");
  auto *bytes = ir.CreateSub(ir.CreatePtrToInt(left, ir.getInt64Ty()),
                             ir.CreatePtrToInt(right, ir.getInt64Ty()));
  return ir.CreateSDiv(bytes, ir.getInt64(session.layouts().get(pointee).size));
}
llvm::Value *Places::index(llvm::Value *address, const SemanticType &type,
                           llvm::Value *offset, bool checked) {
  // The procedural index invariant (places.h): every runtime index is
  // tested here, checked or not, and the test goes to proceduralIndex.
  const auto test = [&](llvm::Value *outside, DefinedFailureOutcome outcome) {
    if (session.procedural()) {
      if (!proceduralIndex)
        throw std::logic_error("LLVM procedural index without its bound rule");
      proceduralIndex(outside, outcome);
    } else if (checked) {
      guard(outside, outcome);
    }
  };
  if (type.kind == SemanticType::Array) {
    test(ir.CreateICmpUGE(offset, llvm::ConstantInt::get(offset->getType(),
                                                         type.arrayLength)),
         {DefinedFailureCode::IndexOutOfBounds,
          DefinedFailureDetail::FixedArray});
    return ir.CreateGEP(session.layouts().get(type).storage, address,
                        {ir.getInt64(0), offset});
  }
  if (type.kind == SemanticType::StringView) {
    auto *view = load(address, type);
    test(ir.CreateICmpUGE(offset, ir.CreateExtractValue(view, 1)),
         {DefinedFailureCode::IndexOutOfBounds,
          DefinedFailureDetail::StringView});
    return ir.CreateGEP(ir.getInt8Ty(), ir.CreateExtractValue(view, 0), offset);
  }
  throw BackendUnsupportedError(
      "LLVM checked indexing requires an array or text view");
}
llvm::Value *Places::address(MirPlaceId id) {
  return addressPrefix(id, body.findPlace(id)->projections.size());
}
llvm::Value *Places::addressPrefix(MirPlaceId id, size_t count) {
  const auto &place = *body.findPlace(id);
  const auto element = packElement(place);
  if (count > place.projections.size() || (element && !count))
    throw std::logic_error("missing LLVM place prefix");
  const Root selected =
      element ? packElements.at({place.binding, *element}) : root(place);
  auto address = selected.address;
  auto type = selected.type;
  const auto projections =
      std::span(place.projections).first(count).subspan(element ? 1 : 0);
  for (const auto &projection : projections) {
    switch (projection.kind) {
    case MirProjectionKind::PackElement:
      throw std::logic_error(
          "LLVM nested PackElement projection escaped parameter mapping");
    case MirProjectionKind::Field: {
      const auto &owner = session.layouts().instance(type);
      SemanticType selectedFieldType = SemanticType::Unknown;
      if (owner.unionLayout) {
        const MirClassFieldInfo *selected = nullptr;
        for (const auto &field : owner.declaredFields)
          if (field.symbol == projection.field) {
            if (selected)
              throw BackendUnsupportedError(
                  "LLVM union projection has an ambiguous field identity");
            selected = &field;
          }
        if (!selected)
          throw BackendUnsupportedError(
              "LLVM union projection requires its exact declared field");
        selectedFieldType = selected->type;
      } else {
        const auto field =
            session.layouts().fieldSubobject(type, projection.field);
        address = baseAddress(address, type, field.owner);
        address =
            ir.CreateStructGEP(session.layouts().get(field.owner.type).storage,
                               address, field.index);
        selectedFieldType = field.type;
      }
      type = selectedFieldType;
      break;
    }
    case MirProjectionKind::Base: {
      const auto &owner = session.layouts().instance(type);
      const auto index =
          session.layouts().baseIndex(type, projection.selection);
      address = ir.CreateStructGEP(session.layouts().get(type).storage, address,
                                   index);
      type = owner.bases.at(index).type;
      break;
    }
    case MirProjectionKind::Dereference:
    case MirProjectionKind::RawDereference:
      address = load(address, type);
      if (projection.kind == MirProjectionKind::RawDereference &&
          session.procedural()) {
        if (!resolveRaw)
          throw std::logic_error("missing checked procedural pointer");
        address = resolveRaw(address, type.arguments.at(0), nullptr, false);
      }
      {
        auto element = type.arguments.at(0);
        type = std::move(element);
      }
      break;
    case MirProjectionKind::Index:
    case MirProjectionKind::RawIndex: {
      auto *offset = projection.index ? values.at(projection.index)
                     : projection.constantIndex
                         ? ir.getInt64(*projection.constantIndex)
                         : nullptr;
      if (!offset)
        throw std::logic_error("LLVM projection lost its evaluated MIR index");
      const auto domain = projection.index
                              ? constantIntegerDomain(
                                    body.findValue(projection.index)->info.type)
                              : std::nullopt;
      offset = ir.CreateIntCast(offset, ir.getInt64Ty(),
                                domain && domain->signedValue);
      if (projection.kind == MirProjectionKind::RawIndex) {
        if (session.procedural()) {
          if (!resolveRaw)
            throw std::logic_error("missing checked procedural index");
          address = resolveRaw(load(address, type), type.arguments.at(0),
                               offset, domain && domain->signedValue);
        } else
          address =
              ir.CreateGEP(session.layouts().get(type.arguments.at(0)).storage,
                           load(address, type), offset);
      } else {
        address = index(address, type, offset, true);
      }
      auto element = type.kind == SemanticType::StringView
                         ? SemanticType::Char
                         : type.arguments.at(0);
      type = std::move(element);
      break;
    }
    default:
      throw BackendUnsupportedError(
          "LLVM class/pack/base projection is not implemented");
    }
  }
  if (place.capture != 0 && type != place.type)
    throw std::logic_error(
        "LLVM capture projection disagrees with its sealed result type");
  return address;
}
llvm::Value *Places::selected(const MirOperand &operand) {
  llvm::Value *result = nullptr;
  SemanticType source = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  if (operand.place) {
    const auto *place = body.findPlace(operand.place);
    if (!place)
      throw std::logic_error("LLVM selected address lost its sealed place");
    result = address(operand.place);
    source = place->type;
    access = place->access;
    if (source.kind == SemanticType::Reference)
      result = load(result, source);
  } else if (operand.loan) {
    const auto *record = body.findLoan(operand.loan);
    if (!record)
      throw std::logic_error("LLVM selected address lost its sealed loan");
    // An opaque stored entry loan is self-sourced at its carrier binding and
    // is never published, so its slot holds no address and its recorded type
    // is the carrier rather than the designated referent. Such an operand
    // carries provenance only; its consumer must supply the exact runtime
    // address source. Fail closed instead of reading an unpublished slot.
    if (record->kind == MirLoanKind::Stored && record->entry &&
        record->source != 0 && record->protectsSource(record->source) &&
        body.findPlace(record->source) &&
        body.findPlace(record->source)->type != operand.type)
      throw BackendUnsupportedError(
          "LLVM provenance-only carrier loan operand has no selected runtime "
          "address source");
    result = loan(operand.loan);
    source = loanTypes.at(operand.loan);
    access = record->access;
  } else if (operand.value) {
    const auto *value = body.findValue(operand.value);
    if (!value)
      throw std::logic_error("LLVM selected address lost its sealed value");
    result = values.at(operand.value);
    source = value->info.type;
    access = value->info.access;
  } else {
    throw std::logic_error("LLVM selected address has no verified source");
  }
  if (!result)
    throw std::logic_error("LLVM selected address has no dominating value");
  if (source.kind == SemanticType::Reference) {
    access = source.referenceAccess;
    auto referent = source.arguments.at(0);
    source = std::move(referent);
  }
  auto target = operand.type;
  const bool mutableTarget = operand.kind == MirOperandKind::BorrowWrite ||
                             (target.kind == SemanticType::Reference &&
                              target.referenceAccess == AccessMode::Mutable);
  if (target.kind == SemanticType::Reference) {
    auto referent = target.arguments.at(0);
    target = std::move(referent);
  }
  if (source.kind == SemanticType::Class ||
      target.kind == SemanticType::Class) {
    if (source.kind != SemanticType::Class ||
        target.kind != SemanticType::Class ||
        (mutableTarget && access != AccessMode::Mutable))
      throw BackendUnsupportedError(
          "LLVM class reference adjustment has incompatible type or access");
    result = baseAddress(result, source,
                         session.layouts().baseSubobject(
                             source, target, "places.referenceAdjustment"));
  }
  return result;
}

llvm::Value *Places::baseAddress(llvm::Value *address, SemanticType source,
                                 const BaseSubobjectLayout &path) {
  for (const auto index : path.indices) {
    address = ir.CreateStructGEP(session.layouts().get(source).storage, address,
                                 index);
    source = session.layouts().instance(source).bases.at(index).type;
  }
  if (source != path.type)
    throw std::logic_error("LLVM base projection lost its sealed target");
  return address;
}

} // namespace lang::native_llvm
