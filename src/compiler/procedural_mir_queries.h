#pragma once
// Queries over verified MIR shared by the procedural lowering plan, the
// interpreter profile and the LLVM backend. It depends on MIR alone: the
// backend must not reach the syntax arena or the AST through it.
#include "gti/mir.h"
#include <algorithm>
#include <optional>

namespace lang::procedural {
inline constexpr char outsideProfile[] =
    "This operation is outside the procedural constant-execution profile.";
// The evaluator's own words when it enters a body it cannot run
// (mir_constant_evaluator.cpp, call): a cleanup of a type it cannot hold,
// and a loan of such a place or one bound to a carrier's cleanup.
inline constexpr char unheldCleanup[] =
    "Constant MIR cannot execute this cleanup type.";
inline constexpr char unheldLoan[] =
    "Constant MIR only admits checked loans to supported values, without "
    "cleanup-bound reference carriers.";
inline constexpr char wrongRestoration[] =
    "Constant restoration requires the exact original referent type.";
inline constexpr char unavailableDestructor[] =
    "Constant destruction requires an available source body.";
// The width of the path node a cleanup recipe selects `child` through, as
// native cleanup projects it: the variant's payload of a payload enum, a
// fixed array's elements, or a class's declared fields. A unique owner's
// pointee is reached through the owner, not projected (nullopt).
inline std::optional<std::size_t> cleanupNodeWidth(const MirProgram &mir,
                                                   const MirDropType &item,
                                                   const MirDropType &child) {
  if (item.fixedArray || item.type.kind == SemanticType::Enum) {
    if (const auto *payload = mir.findPayloadEnum(item.type))
      return payload->variants.at(child.payloadVariant.value())
          .payloadTypes.size();
    return item.type.arrayLength;
  }
  if (item.type.kind == SemanticType::UniqueOwner)
    return std::nullopt;
  return mir.findClassInstance(item.classInstance.value())
      ->declaredFields.size();
}
// Whether a source destructor `depth` recipe levels down (1 is `item`) can be
// reached through a non-empty path: the edge into it is a projection, not a
// unique owner's pointee, whose path restarts at zero. `projected` says the
// same of the edge into `item` (the destroyed place's own path).
inline bool destructorOnPath(const MirProgram &mir, const MirDropType &item,
                             std::size_t depth, bool projected) {
  if (!item.requiresActiveCleanup || !depth)
    return false;
  if (depth == 1)
    return projected && item.destructor.has_value();
  return std::ranges::any_of(item.aggregate, [&](const MirDropType &child) {
    return destructorOnPath(mir, child, depth - 1,
                            cleanupNodeWidth(mir, item, child).has_value());
  });
}
// The widest node any cleanup under `item` selects through.
inline std::size_t widestCleanupNode(const MirProgram &mir,
                                     const MirDropType &item) {
  std::size_t widest = 0;
  for (const auto &child : item.aggregate)
    widest = std::max({widest, cleanupNodeWidth(mir, item, child).value_or(0),
                       widestCleanupNode(mir, child)});
  return widest;
}
// A staged signature may be reachable but not callable at compile time.
// Its arguments still execute before the call reports RuntimeOnlyCall.
inline bool runtimeOnly(const MirFunctionInstance &fn, bool macro) {
  return fn.definitionKind != MirDefinitionKind::Source ||
         (!fn.constexprFunction && !(macro && fn.proceduralFunction)) ||
         fn.linkage != LanguageLinkage::Gti;
}
// The same for a constructor that is not constexpr. Its class can still name
// it on a path that the evaluation doesn't take.
inline bool runtimeOnly(const MirConstructorInstance &constructor) {
  return constructor.definitionKind != MirDefinitionKind::Source &&
         !constructor.constexprConstructor && !constructor.generatedDefault;
}
// Compile-time construction needs a complete verified initialization
// schedule. The interpreter additionally records declaration-backed text
// values. Native execution checks the same schedule on entry.
template <class Publish>
bool constructorSchedule(const MirConstructorInstance *constructor,
                         const MirClassInstance *owner, Publish publish) {
  // Every field must be initialized by this verified body. Declaration-owned
  // defaults require their own selected field-initializer execution schedule.
  if (constructor->initializers.size() != owner->declaredFields.size())
    return false;
  for (const auto &field : owner->declaredFields) {
    const auto count = std::count_if(
        constructor->initializers.begin(), constructor->initializers.end(),
        [&](const MirConstructorInitializer &initializer) {
          return initializer.kind == ConstructorInitializerTargetKind::Field &&
                 initializer.field == field.symbol &&
                 !initializer.generatedDefault &&
                 initializer.storesReference ==
                     (field.type.kind == SemanticType::Reference) &&
                 !initializer.constructorTarget;
        });
    if (count != 1)
      return false;
    // The declaration inventory is not an executable initialization. Some
    // existing constructor families still use a different MIR schedule;
    // refuse this profile before executing unless its exact field write is
    // represented. Never turn an unsupported schedule into a false
    // uninitialized-constant error after partially running the constructor.
    std::size_t writes = 0;
    for (const auto &block : constructor->body.blocks) {
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Initialize ||
            instruction.constructorInitializer == 0 || !instruction.destination)
          continue;
        const auto *place =
            constructor->body.findPlace(*instruction.destination);
        if (place && place->root == MirPlaceRootKind::This &&
            place->projections.size() == 1 &&
            place->projections[0].kind == MirProjectionKind::Field &&
            place->projections[0].field == field.symbol)
          ++writes;
      }
    }
    if (writes == 0 && field.type.kind == SemanticType::Reference) {
      // A stored-reference field is bound by exactly one Stored loan, the
      // sealed field-publication contract native lowering also follows.
      if (std::count_if(constructor->body.loans.begin(),
                        constructor->body.loans.end(),
                        [&](const MirLoan &loan) {
                          return loan.kind == MirLoanKind::Stored &&
                                 loan.storedField == field.symbol;
                        }) != 1)
        return false;
      continue;
    }
    if (writes == 0) {
      // A text field publishes through the constructor record rather than
      // an explicit Initialize, as the backend expects. Its exact initial
      // value is still one SSA value of this body; write it at completion.
      const auto initializer = std::find_if(
          constructor->initializers.begin(), constructor->initializers.end(),
          [&](const MirConstructorInitializer &candidate) {
            return candidate.kind == ConstructorInitializerTargetKind::Field &&
                   candidate.field == field.symbol;
          });
      const bool text =
          initializer->targetType.kind == SemanticType::StringView ||
          initializer->targetType.kind == SemanticType::CString;
      const auto value =
          text && initializer->arguments.size() == 1
              ? std::find_if(constructor->body.values.begin(),
                             constructor->body.values.end(),
                             [&](const MirValue &candidate) {
                               return candidate.sourceValue ==
                                          initializer->arguments.front() &&
                                      (candidate.info.type ==
                                           initializer->targetType ||
                                       (initializer->targetType.kind ==
                                            SemanticType::CString &&
                                        candidate.info.type.kind ==
                                            SemanticType::NullPtr));
                             })
              : constructor->body.values.end();
      if (value == constructor->body.values.end())
        return false;
      publish(field.symbol, value->id, initializer->targetType);
      continue;
    }
    if (writes != 1)
      return false;
  }
  return true;
}
// A capability on a statically resolved method describes receiver use,
// including consumption. It does not by itself imply indirect dispatch.
inline bool directInvocation(const MirInstruction &op) {
  if (!op.callableInvocation)
    return true;
  const auto kind = *op.callableInvocation;
  return (kind == CallableInvocationCapability::Read ||
          kind == CallableInvocationCapability::Mutable ||
          kind == CallableInvocationCapability::Once) &&
         op.kind == MirInstructionKind::Call && op.functionTarget &&
         op.dispatch == CallDispatch::Static;
}
// Whether `prefix` names the same root as `place`, as the place an earlier
// part of `place` selects from. A name a destructuring declaration
// introduces is a part of its binding: the binding's own place, which carries
// no name, is its prefix (as Places::root finds its storage).
inline bool samePrefixRoot(const MirPlace &prefix, const MirPlace &place) {
  return prefix.root == place.root && prefix.binding == place.binding &&
         (prefix.symbol == place.symbol ||
          (place.root == MirPlaceRootKind::Binding && prefix.symbol == 0)) &&
         prefix.loan == place.loan && prefix.value == place.value &&
         prefix.temporary == place.temporary;
}
// Admission and lowering must agree on the exact array that an element
// address designates: the place without its final index, wherever that
// array is (a local, a field, an element, an owner's object or a loan's
// referent). A symbol root must refer to read-only storage.
inline const MirPlace *addressedArray(const MirBody &body,
                                      const MirPlace &place) {
  if (place.projections.empty() ||
      place.projections.back().kind != MirProjectionKind::Index ||
      (place.root == MirPlaceRootKind::Symbol &&
       place.access != AccessMode::ReadOnly) ||
      place.root == MirPlaceRootKind::Temporary)
    return nullptr;
  const auto length = place.projections.size() - 1;
  auto base = std::ranges::find_if(body.places, [&](const auto &p) {
    return samePrefixRoot(p, place) && p.projections.size() == length &&
           std::equal(p.projections.begin(), p.projections.end(),
                      place.projections.begin()) &&
           p.type.kind == SemanticType::Array && p.type.arguments.size() == 1 &&
           p.type.arguments.front() == place.type;
  });
  return base == body.places.end() ? nullptr : &*base;
}
// The procedural index invariant's failure sites (Places::proceduralIndex,
// places.h): an operand that forms an element address from a runtime index
// or reads a loan's slot may fail InvalidOperands where it is used.
inline bool locatesByIndexOrLoan(const MirBody &body, MirPlaceId id) {
  const auto *place = id ? body.findPlace(id) : nullptr;
  return place && (place->root == MirPlaceRootKind::Loan ||
                   std::ranges::any_of(place->projections, [](const auto &p) {
                     return (p.kind == MirProjectionKind::Index ||
                             p.kind == MirProjectionKind::RawIndex) &&
                            p.index;
                   }));
}
inline bool locatesByIndexOrLoan(const MirBody &body, const MirOperand &arg) {
  return arg.loan || locatesByIndexOrLoan(body, arg.place);
}
inline bool locatesByIndexOrLoan(const MirBody &body,
                                 const MirInstruction &op) {
  return std::ranges::any_of(op.operands,
                             [&](const auto &arg) {
                               return locatesByIndexOrLoan(body, arg);
                             }) ||
         (op.receiver && locatesByIndexOrLoan(body, *op.receiver)) ||
         (op.destination && locatesByIndexOrLoan(body, *op.destination)) ||
         (op.kind == MirInstructionKind::Borrow && op.loan);
}
inline bool locatesByIndexOrLoan(const MirBody &body,
                                 const MirTerminator &term) {
  const auto any = [&](const auto &args) {
    return std::ranges::any_of(
        args, [&](const auto &arg) { return locatesByIndexOrLoan(body, arg); });
  };
  return (term.value && locatesByIndexOrLoan(body, *term.value)) ||
         any(term.targetArguments) || any(term.elseArguments) ||
         std::ranges::any_of(term.switchTargets, [&](const auto &target) {
           return any(target.arguments);
         });
}
// An array element, or a part of one: a place a move retires by its
// path, whose cleanup the evaluator charges once and skips. A field path
// without an element is tracked by the emitter's moved-field flags.
inline bool elementPart(const MirPlace &place) {
  return std::ranges::any_of(place.projections, [](const auto &part) {
    return part.kind == MirProjectionKind::Index;
  });
}
// Canonical MIR uses an unconsumed address to check an index before
// evaluating the next index or argument. It never escapes as a pointer.
inline const MirPlace *indexGuard(const MirBody &body,
                                  const MirInstruction &op) {
  if (op.kind != MirInstructionKind::Compute ||
      op.operation != MirOperation::AddressOf || !op.result ||
      !body.usesOf(*op.result).empty() || op.operands.size() != 1 ||
      op.operands.front().kind != MirOperandKind::Address)
    return nullptr;
  auto *place = body.findPlace(op.operands.front().place);
  return place && !place->projections.empty() &&
                 place->projections.back().kind == MirProjectionKind::Index
             ? place
             : nullptr;
}
// A pointer's referent or a part of it: *p or p[i], then members and
// elements below it.
inline bool referentPart(const MirPlace &place) {
  return place.root == MirPlaceRootKind::Value && !place.projections.empty() &&
         (place.projections.front().kind == MirProjectionKind::RawDereference ||
          place.projections.front().kind == MirProjectionKind::RawIndex) &&
         std::all_of(place.projections.begin() + 1, place.projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Field ||
                              part.kind == MirProjectionKind::Index;
                     });
}
// A terminator that reads a pointer's referent or a part of it, as a
// switch on *p, p[i], p->e or p->w[k] does: the pointer resolves at the
// terminator's own step.
inline bool terminalRawRead(const MirBody &body, const MirBlock &block) {
  const auto &value = block.terminator.value;
  const auto *place =
      value && value->place ? body.findPlace(value->place) : nullptr;
  return place && referentPart(*place);
}
// Marks a Storage::Local formed by a source address-of, whose path operand
// is the designator it was formed through.
inline constexpr std::uint64_t formedDesignator = std::uint64_t{1} << 62;
// An address operand whose own projections select an element or field of
// the object they start from (after the last dereference, if any).
inline bool designatesSubobject(const MirBody &body, const MirOperand &arg) {
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  if (!place)
    return false;
  bool selected = false;
  for (const auto &part : place->projections)
    if (part.kind == MirProjectionKind::Dereference ||
        part.kind == MirProjectionKind::RawDereference)
      selected = false;
    else if (part.kind == MirProjectionKind::Field ||
             part.kind == MirProjectionKind::Index)
      selected = true;
  return selected;
}
// The only instructions that register a host storage cell (Storage::Local
// or Static). A frame containing one releases its cells on return
// (Storage::Leave), so a later frame never reuses a cell it registered.
// The address of a part of a pointer's referent: the pointer's own
// dereference or index, then the fields and elements it selects. The host
// forms it from the referent's designator (Storage::Derive).
inline bool derivedAddress(const MirPlace &place) {
  return place.root == MirPlaceRootKind::Value && !place.projections.empty() &&
         (place.projections.front().kind == MirProjectionKind::RawDereference ||
          place.projections.front().kind == MirProjectionKind::RawIndex) &&
         std::all_of(place.projections.begin() + 1, place.projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Field ||
                              part.kind == MirProjectionKind::Index;
                     });
}
// A part of an object named through a loan (`t->u` borrows `*t`) or a
// unique owner's dereference (`(*t).u`), by fields only. The evaluator
// retires a member moved out of a heap object in its allocation, as it does
// a local's part, and a named write there restores it: the host finds the
// heap object by address (a loan of a local finds none). With `whole`, the
// referent itself too, whose write restores every moved member.
inline bool heapMember(const MirBody &body, const MirPlace &place,
                       bool whole = false) {
  auto from = place.projections.begin();
  if (place.root == MirPlaceRootKind::Binding) {
    if (place.projections.empty() ||
        from->kind != MirProjectionKind::Dereference ||
        !std::ranges::any_of(body.places, [&](const MirPlace &root) {
          return root.root == MirPlaceRootKind::Binding &&
                 root.binding == place.binding && root.projections.empty() &&
                 root.type.kind == SemanticType::UniqueOwner;
        }))
      return false;
    ++from;
  } else if (place.root != MirPlaceRootKind::Loan)
    return false;
  return (whole || from != place.projections.end()) &&
         std::all_of(from, place.projections.end(), [](const auto &part) {
           return part.kind == MirProjectionKind::Field;
         });
}
// A place reached through a loan or a dereference (t->u, *t, q.u through
// a reference parameter or a local reference), or a heap object's member:
// the object holding it, found by address, may have a part moved out
// through a pointer.
inline bool throughReference(const MirBody &body, const MirPlace &place) {
  return heapMember(body, place, true) ||
         place.root == MirPlaceRootKind::Loan ||
         (place.root == MirPlaceRootKind::Binding &&
          std::ranges::any_of(place.projections, [](const auto &part) {
            return part.kind == MirProjectionKind::Dereference;
          }));
}
// A member of a pointer's referent by fields only (`p->u`): moved out, it
// is retired in the object the pointer names, wherever that lives.
inline bool rawMember(const MirPlace &place) {
  return place.root == MirPlaceRootKind::Value &&
         place.projections.size() > 1 &&
         place.projections.front().kind == MirProjectionKind::RawDereference &&
         std::all_of(place.projections.begin() + 1, place.projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Field;
                     });
}
inline bool registersStorage(const MirBody &body, const MirInstruction &op) {
  return op.operation == MirOperation::AddressOf && !indexGuard(body, op);
}
// A borrow with no result whose loan operand has no place takes only that
// loan's provenance: the evaluator reads nothing for the operand and takes
// the parent loan's access.
inline bool provenanceOnly(const MirInstruction &row, const MirOperand &arg) {
  return row.kind == MirInstructionKind::Borrow && !row.result &&
         arg.kind == MirOperandKind::Loan && arg.place == 0;
}
// A call input whose result designates its operand's place rather than a
// copy of it: a borrow, or a receiver the call takes in place (a moved one,
// or a retained one such as `std::move(this.f).m()`, which is the owner's
// place itself, so what the call moves out of it is retired there).
inline bool forwardsPlace(const MirInstruction &row) {
  return row.kind == MirInstructionKind::CallInput &&
         (row.callInputKind == HirCallInputKind::ReadBorrow ||
          row.callInputKind == HirCallInputKind::MutableBorrow ||
          row.callInputKind == HirCallInputKind::ReadTemporaryBorrow ||
          row.callInputKind == HirCallInputKind::MutableTemporaryBorrow ||
          (row.callInputRole == MirCallInputRole::Receiver &&
           (row.callInputKind == HirCallInputKind::MoveValue ||
            row.callInputKind == HirCallInputKind::RetainedReceiver)));
}
// A use through a reference, loan or dereference re-validates the
// designator it reads (Storage::CheckPath). The worker may report a stale
// designator only at an instruction for which this holds.
inline bool readsDesignator(const MirBody &body, const MirOperand &arg) {
  if (arg.kind == MirOperandKind::Loan ||
      arg.type.kind == SemanticType::Reference)
    return true;
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  return place && std::ranges::any_of(place->projections, [](const auto &part) {
           return part.kind == MirProjectionKind::Dereference ||
                  part.kind == MirProjectionKind::RawDereference;
         });
}
// A place rooted at a method's receiver reads the receiver's designator:
// the evaluator projects the receiver's path to reach it.
inline bool readsReceiver(const MirBody &body, const MirOperand &arg) {
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  return place && place->root == MirPlaceRootKind::This;
}
inline bool readsReceiver(const MirBody &body, const MirInstruction &op) {
  auto rooted = [&](const MirOperand &arg) { return readsReceiver(body, arg); };
  if (op.destination) {
    MirOperand written{};
    written.place = *op.destination;
    if (rooted(written))
      return true;
  }
  return (op.receiver && rooted(*op.receiver)) ||
         std::ranges::any_of(op.operands, rooted);
}
// Forming a reference from a vacant local fails where it is formed.
inline bool checksDesignator(const MirBody &body, const MirInstruction &op) {
  auto checks = [&](const MirOperand &arg) {
    return arg.kind == MirOperandKind::BorrowRead ||
           arg.kind == MirOperandKind::BorrowWrite ||
           readsDesignator(body, arg);
  };
  return (op.receiver && checks(*op.receiver)) ||
         std::ranges::any_of(op.operands, checks);
}
// The data constant a program storage symbol holds, if it has one.
inline const ConstantValue *dataConstant(const MirProgram &program,
                                         SymbolId symbol) {
  const auto *step =
      program.programInitializationPlan().findStepForSymbol(symbol);
  return step && step->dataConstant ? &*step->dataConstant : nullptr;
}
// The constants a constant's value addresses, transitively (the constant
// itself only through a cycle), in depth-first post order: each after the
// constants it addresses.
inline std::vector<SymbolId> addressedConstants(const MirProgram &program,
                                                SymbolId symbol) {
  std::vector<SymbolId> order;
  std::vector<SymbolId> seen{symbol};
  auto visit = [&](auto &self, SymbolId from) -> void {
    const auto *value = dataConstant(program, from);
    if (!value)
      return;
    for (const auto target : constantAddressDependencies(*value)) {
      if (std::ranges::find(seen, target) != seen.end())
        continue;
      seen.push_back(target);
      self(self, target);
      order.push_back(target);
    }
  };
  visit(visit, symbol);
  return order;
}
// What the evaluator charges to import a part of a constant's value as it
// reads it (transferConstant): one step for each aggregate node, and the
// path length plus one for each address (importAddress), before the first
// use of the constant the address names.
inline std::uint64_t importCost(const ConstantValue &value) {
  const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
  if (!aggregate || !aggregate->value)
    return 0;
  const auto &node = *aggregate->value;
  // A reference is formed with one more step (formReference).
  if (node.kind == ConstantAggregateKind::StaticAddress)
    return 2 + (node.staticAddress ? node.staticAddress->path.size() : 0) +
           (node.exactType && node.exactType->kind == SemanticType::Reference);
  std::uint64_t cost = 1;
  for (const auto &element : node.elements)
    cost += importCost(element);
  for (const auto &field : node.fields)
    cost += importCost(field.value);
  return cost;
}
// What the first use of a constant charges in a request (the evaluator's
// storageLocation, as path() charges it): one step and its value's nodes.
inline std::uint64_t valueNodes(const ConstantValue &value) {
  std::uint64_t units = 1;
  if (const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
      aggregate && aggregate->value) {
    for (const auto &element : aggregate->value->elements)
      units += valueNodes(element);
    for (const auto &field : aggregate->value->fields)
      units += valueNodes(field.value);
  }
  return units;
}
inline std::uint64_t firstUseCost(const ConstantValue &value) {
  return 1 + valueNodes(value);
}
// The heap units a constant's value occupies once used (the evaluator's
// measureValue): a unit for each node and one for each byte of its text.
inline std::uint64_t valueUnits(const ConstantValue &value) {
  std::uint64_t units = 1;
  if (const auto *text = constantText(value))
    units += text->size();
  else if (const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
           aggregate && aggregate->value) {
    for (const auto &element : aggregate->value->elements)
      units += valueUnits(element);
    for (const auto &field : aggregate->value->fields)
      units += valueUnits(field.value);
  }
  return units;
}
// Of a constant and the constants it addresses, those whose values hold an
// address, each after every one it addresses (the constant itself last).
inline std::vector<SymbolId> addressHolders(const MirProgram &program,
                                            SymbolId symbol) {
  std::vector<SymbolId> holders;
  auto order = addressedConstants(program, symbol);
  order.push_back(symbol);
  for (const auto candidate : order)
    if (const auto *value = dataConstant(program, candidate);
        value && !constantAddressDependencies(*value).empty() &&
        std::ranges::find(holders, candidate) == holders.end())
      holders.push_back(candidate);
  return holders;
}
} // namespace lang::procedural
