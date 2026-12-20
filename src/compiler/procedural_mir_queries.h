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
    return p.root == place.root && p.binding == place.binding &&
           p.symbol == place.symbol && p.loan == place.loan &&
           p.value == place.value && p.temporary == place.temporary &&
           p.projections.size() == length &&
           std::equal(p.projections.begin(), p.projections.end(),
                      place.projections.begin()) &&
           p.type.kind == SemanticType::Array && p.type.arguments.size() == 1 &&
           p.type.arguments.front() == place.type;
  });
  return base == body.places.end() ? nullptr : &*base;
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
// A loan a borrow formed from carrier provenance alone: its one operand
// names the parent loan, not a place. The evaluator's borrow takes the
// parent's location without locating the loan's source, so a place read
// through the loan is first located (and an index past its array found)
// where it is read.
inline bool carrierFormedLoan(const MirBody &body, MirLoanId id) {
  const auto *loan = body.findLoan(id);
  return loan && loan->source &&
         std::ranges::any_of(body.blocks, [&](const auto &bb) {
           return std::ranges::any_of(bb.instructions, [&](const auto &op) {
             return !op.tombstone && op.kind == MirInstructionKind::Borrow &&
                    op.loan == id && op.operands.size() == 1 &&
                    op.operands.front().kind == MirOperandKind::Loan &&
                    op.operands.front().place == 0 &&
                    loan->parent == op.operands.front().loan;
           });
         });
}
// The fixed array each indexed projection of a place selects from, as a
// place of the body (nullptr where none is): what an index past its array
// is checked against.
inline std::vector<const MirPlace *> indexedArrays(const MirBody &body,
                                                   const MirPlace &place) {
  std::vector<const MirPlace *> arrays;
  for (size_t at = 0; at < place.projections.size(); ++at) {
    const auto &part = place.projections[at];
    if (part.kind != MirProjectionKind::Index || !part.index)
      continue;
    const auto found = std::ranges::find_if(body.places, [&](const auto &p) {
      return p.root == place.root && p.binding == place.binding &&
             p.loan == place.loan && p.value == place.value &&
             p.temporary == place.temporary && p.symbol == place.symbol &&
             p.projections.size() == at &&
             std::equal(p.projections.begin(), p.projections.end(),
                        place.projections.begin()) &&
             p.type.kind == SemanticType::Array;
    });
    arrays.push_back(found == body.places.end() ? nullptr : &*found);
  }
  return arrays;
}
// An operand naming an indexed place through a carrier-formed loan.
inline bool carrierIndexedRead(const MirBody &body, const MirOperand &arg) {
  if (arg.kind != MirOperandKind::Loan || !arg.place ||
      !carrierFormedLoan(body, arg.loan))
    return false;
  const auto *place = body.findPlace(arg.place);
  return place && !indexedArrays(body, *place).empty();
}
// The loan's own address is never read: every use of a carrier-formed loan
// names a place of its own, addressed from its own root, and every index of
// such a place has a known array. A place rooted at the loan may only be the
// source of a child loan, and every child loan must itself be formed from
// carrier provenance alone and satisfy the same rule (a reborrow of the
// reference: mut int& t = r). Only then may the loan's address be formed
// unchecked; its children's are then not formed either. A use whose place
// has an index checks it (ProceduralWork::read): MIR records the failure at
// the borrow, so that place's ordinary guard is not authorized; a use
// without an index, through the loan or a child, reaches only what an
// earlier checked use bound.
inline bool carrierLoanReadsOnly(const MirBody &body, MirLoanId id,
                                 size_t depth = 0) {
  if (depth > body.loans.size() || !carrierFormedLoan(body, id))
    return false;
  const auto namedByOperand = [&](MirPlaceId place) {
    const auto names = [&](const MirOperand &arg) { return arg.place == place; };
    for (const auto &bb : body.blocks) {
      for (const auto &op : bb.instructions)
        if (!op.tombstone && (std::ranges::any_of(op.operands, names) ||
                              (op.receiver && names(*op.receiver)) ||
                              (op.destination && *op.destination == place)))
          return true;
      const auto &term = bb.terminator;
      if ((term.value && names(*term.value)) ||
          std::ranges::any_of(term.targetArguments, names) ||
          std::ranges::any_of(term.elseArguments, names) ||
          std::ranges::any_of(term.switchTargets, [&](const auto &target) {
            return std::ranges::any_of(target.arguments, names);
          }))
        return true;
    }
    return false;
  };
  // A place rooted at the loan: only a child loan's source, in no operand.
  if (std::ranges::any_of(body.places, [&](const auto &place) {
        return place.root == MirPlaceRootKind::Loan && place.loan == id &&
               (namedByOperand(place.id) ||
                std::ranges::none_of(body.loans, [&](const auto &child) {
                  return child.parent == id && child.source == place.id;
                }));
      }))
    return false;
  // Every child loan: formed from this loan's provenance alone, read-only.
  if (std::ranges::any_of(body.loans, [&](const auto &child) {
        return child.parent == id && child.id != id &&
               !carrierLoanReadsOnly(body, child.id, depth + 1);
      }))
    return false;
  const auto fine = [&](const MirOperand &arg) {
    if (arg.kind != MirOperandKind::Loan || arg.loan != id)
      return true;
    const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    if (!place)
      return false;
    const auto arrays = indexedArrays(body, *place);
    return std::ranges::find(arrays, nullptr) == arrays.end();
  };
  for (const auto &bb : body.blocks) {
    for (const auto &op : bb.instructions) {
      if (op.tombstone)
        continue;
      // A child loan's borrow names this loan as its provenance alone.
      if (const auto *child = op.kind == MirInstructionKind::Borrow && op.loan
                                  ? body.findLoan(*op.loan)
                                  : nullptr;
          child && child->parent == id && child->id != id &&
          op.operands.size() == 1 &&
          op.operands.front().kind == MirOperandKind::Loan &&
          op.operands.front().loan == id && op.operands.front().place == 0)
        continue;
      if (!std::ranges::all_of(op.operands, fine) ||
          (op.receiver && !fine(*op.receiver)))
        return false;
    }
    const auto &term = bb.terminator;
    if ((term.value && !fine(*term.value)) ||
        !std::ranges::all_of(term.targetArguments, fine) ||
        !std::ranges::all_of(term.elseArguments, fine) ||
        !std::ranges::all_of(term.switchTargets, [&](const auto &target) {
          return std::ranges::all_of(target.arguments, fine);
        }))
      return false;
  }
  return true;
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
} // namespace lang::procedural
