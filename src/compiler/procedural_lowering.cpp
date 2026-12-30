#include "procedural_lowering.h"
#include "gti/backend.h"
#include "gti/mir_effects.h"
#include "mir_verification_queries.h"
#include "procedural_services.h"
#include "verified_macro_unit.h"
#include <algorithm>
#include <ranges>
#include <set>

namespace lang {
namespace {
[[noreturn]] void reject(const char *what) {
  throw BackendUnsupportedError(std::string("procedural host: ") + what);
}
const MirClassInstance *record(const MirProgram &mir,
                               const SemanticType &type) {
  if (type.kind != SemanticType::Class)
    return nullptr;
  for (const auto &item : mir.classInstances())
    if (item.type == type)
      return &item;
  return nullptr;
}
// Recursive storage through an owning edge has no finite constant
// storage proof. References and raw pointers stop the layout walk.
struct TypePath {
  const SemanticType *type;
  const TypePath *parent;
};
bool supported(const SemanticType &type, const ProceduralLowering &plan,
               const TypePath *path = nullptr);
// A type's answer depends on the unit alone, so a walk from the type itself
// is kept. A walk inside another type's depends on the path that led to it.
// The walks (supported, evaluatorStorage) read two members of the plan, macro_
// and unit_, by isMacro(), mir(), isHandle(), erasedObject() and
// classRecord(), whose index is made from the unit. The constructor sets both
// before its body runs, so an answer found during construction is final.
bool supportedType(const SemanticType &type, const ProceduralLowering &plan) {
  using Fact = ProceduralLowering::TypeFact;
  if (auto known = plan.knownFact(type, Fact::Supported))
    return *known;
  const bool result = supported(type, plan, nullptr);
  plan.noteFact(type, Fact::Supported, result);
  return result;
}
bool supported(const SemanticType &type, const ProceduralLowering &plan,
               const TypePath *path) {
  TypePath current{&type, path};
  if (type.kind == SemanticType::Class || type.kind == SemanticType::Enum)
    for (auto *p = path; p; p = p->parent)
      if (*p->type == type)
        return false;
  if (plan.isMacro()) {
    // Pointer representation alone grants no access. Address producers,
    // projections and memory operations each require separate admission.
    if (type == SemanticType::NullPtr ||
        (type.kind == SemanticType::RawPointer && type.arguments.size() == 1))
      return true;
    if (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
      if (plan.erasedObject(type.arguments.front()))
        return type.referenceAccess == AccessMode::ReadOnly;
      return supported(type.arguments.front(), plan, &current);
    }
    if (type.kind == SemanticType::Array ||
        type.kind == SemanticType::UniqueOwner)
      return type.arguments.size() == 1 &&
             (type.kind != SemanticType::Array ||
              !type.arrayLengthParameterId) &&
             supported(type.arguments.front(), plan, &current);
    if (type.kind == SemanticType::Enum) {
      if (auto *payload = plan.mir().findPayloadEnum(type)) {
        if (payload->traits.containsBorrowedState)
          return false;
        for (auto &variant : payload->variants)
          for (auto &field : variant.payloadTypes)
            if (!supported(field, plan, &current))
              return false;
        return true;
      }
      return plan.mir().findIntegralEnum(type) != nullptr;
    }
    if (type.kind == SemanticType::Class && !plan.isHandle(type)) {
      auto *item = plan.classRecord(type);
      return item && item->bases.empty() && item->structuralBases.empty() &&
             !item->polymorphic && !item->lifecycleBoundBorrowCarrier &&
             !item->unionLayout && !item->cOpaqueHandle &&
             item->compilerCapability == CompilerCapabilityTypeKind::None &&
             std::ranges::all_of(item->declaredFields, [&](const auto &field) {
               // As in storageTypeUncached, an indirection ends layout
               // recursion. The selected referent is admitted on access.
               if (field.type.kind == SemanticType::Reference)
                 return field.type.arguments.size() == 1;
               return supported(field.type, plan, &current);
             });
    }
  }
  if (plan.isMacro() &&
      (constantIntegerDomain(type) || type == SemanticType::Char ||
       type == SemanticType::Float || type == SemanticType::Double ||
       type == SemanticType::StringView || plan.isHandle(type)))
    return true;
  return type == SemanticType::Int32 || type == SemanticType::Bool;
}

// The evaluator's storageType, rule for rule (mir_constant_evaluator.cpp):
// whether constant execution can hold a value of this type at all. A type
// that contains itself through an owner or a payload has no finite
// representation there. A reference or raw pointer is a request-local
// designator, so only its own shape is checked here.
bool evaluatorStorage(const SemanticType &type, const ProceduralLowering &plan,
                      const TypePath *path = nullptr);
bool storageType(const SemanticType &type, const ProceduralLowering &plan) {
  using Fact = ProceduralLowering::TypeFact;
  if (auto known = plan.knownFact(type, Fact::Storage))
    return *known;
  const bool result = evaluatorStorage(type, plan, nullptr);
  plan.noteFact(type, Fact::Storage, result);
  return result;
}
bool evaluatorStorage(const SemanticType &type, const ProceduralLowering &plan,
                      const TypePath *path) {
  for (auto *p = path; p; p = p->parent)
    if (*p->type == type)
      return false;
  TypePath current{&type, path};
  const auto *item = plan.classRecord(type);
  if (item && item->syntaxKind != CompileTimeSyntaxKind::None)
    return plan.isHandle(type);
  if (constantIntegerDomain(type) || semanticFloatFormat(type) ||
      type == SemanticType::Bool || type == SemanticType::Char ||
      type == SemanticType::StringView || type == SemanticType::NullPtr)
    return true;
  if (type.kind == SemanticType::Enum) {
    if (const auto *payload = plan.mir().findPayloadEnum(type)) {
      if (payload->traits.containsBorrowedState)
        return false;
      for (const auto &variant : payload->variants)
        for (const auto &field : variant.payloadTypes)
          if (!evaluatorStorage(field, plan, &current))
            return false;
      return true;
    }
    const auto *enumeration = plan.mir().findIntegralEnum(type);
    return enumeration &&
           constantIntegerDomain(enumeration->underlyingType).has_value();
  }
  if (type.kind == SemanticType::UniqueOwner)
    return type.arguments.size() == 1 &&
           evaluatorStorage(type.arguments[0], plan, &current);
  if (type.kind == SemanticType::TypePack)
    return type.concretePack &&
           std::ranges::all_of(type.arguments, [&](const auto &element) {
             return evaluatorStorage(element, plan, &current);
           });
  if (type.kind == SemanticType::Array)
    return type.arguments.size() == 1 && type.arrayLengthParameterId == 0 &&
           evaluatorStorage(type.arguments[0], plan, &current);
  if (type.kind == SemanticType::RawPointer)
    return type.arguments.size() == 1;
  if (type.kind != SemanticType::Class || !item ||
      item->compilerCapability != CompilerCapabilityTypeKind::None ||
      item->kind == ClassKind::Union || item->polymorphic ||
      !item->bases.empty() || !item->structuralBases.empty() ||
      item->lifecycleBoundBorrowCarrier)
    return false;
  return std::ranges::all_of(item->declaredFields, [&](const auto &field) {
    if (field.type.kind == SemanticType::Reference)
      return field.type.arguments.size() == 1;
    return evaluatorStorage(field.type, plan, &current);
  });
}
// The evaluator's observedStorageType: a reference is checked by its
// referent, and a read-only reference to an erased object is held as one.
bool evaluatorObserves(const SemanticType &type,
                       const ProceduralLowering &plan) {
  const bool reference =
      type.kind == SemanticType::Reference && type.arguments.size() == 1;
  const auto &observed = reference ? type.arguments.front() : type;
  return (reference && type.referenceAccess == AccessMode::ReadOnly &&
          plan.erasedObject(observed)) ||
         storageType(observed, plan);
}

// Walk concrete edges, including those in untaken branches. The macro itself
// establishes provenance only. Its syntax operations are never host roots.
bool reachable(const VerifiedMacroUnit &unit, HirFunctionInstanceId root) {
  std::vector<HirFunctionInstanceId> work{unit.entry()};
  std::set<HirFunctionInstanceId> seen;
  while (!work.empty()) {
    const auto id = work.back();
    work.pop_back();
    if (!seen.insert(id).second)
      continue;
    const auto *fn = unit.program().findFunctionInstance(id);
    if (!fn)
      continue;
    for (const auto &block : fn->body.blocks)
      for (const auto &op : block.instructions)
        if (op.kind == MirInstructionKind::Call && op.functionTarget &&
            op.dispatch == CallDispatch::Static) {
          if (*op.functionTarget == root)
            return true;
          work.push_back(*op.functionTarget);
        }
  }
  return false;
}

using Site = ProceduralLowering::ServiceSite;

// Local instruction IDs can repeat in other helpers. Bind the dense
// service number to its verified caller and instruction as well as its type.
Site service(HirFunctionInstanceId owner, MirBlockId block, MirInstructionId id,
             const MirInstruction &op, const VerifiedMacroUnit &unit) {
  const auto &t = unit.syntaxTypes();

  const auto sig = procedural::serviceSignature(op.intrinsic);
  // The MIR verifier checked exactTextViewNarrowContract, including
  // mutable access. The worker sees the current text, never its address.
  if (op.intrinsic == IntrinsicKind::TextViewFromAddress ||
      op.intrinsic == IntrinsicKind::TextViewNarrow)
    return {id, op.intrinsic, sig.arity(), owner, block, op.id};
  const auto terminal = intrinsicTerminalFailureOutcome(op.intrinsic);
  if (terminal &&
      (op.definedFailure.localOrigins.size() != 1 ||
       op.definedFailure.localOrigins.front().outcomes.size() != 1 ||
       op.definedFailure.localOrigins.front().outcomes.front() != *terminal))
    reject("unknown terminal failure");
  if ((!terminal && (!op.result || op.info.type != sig.type(sig.result, t))) ||
      op.operands.size() != sig.arity())
    reject("invalid syntax signature");
  for (size_t i = 0; i < op.operands.size(); ++i)
    if (op.operands[i].type != sig.type(sig.parameters[i], t))
      reject("invalid syntax argument");

  return {id, op.intrinsic, sig.arity(), owner, block, op.id};
}

// Whether a place names a part of a constant's storage: fields and elements,
// to any depth, each a selection the storage's own type has. Such storage is
// only ever read, so a part reached with write access is refused. The bounds
// of a runtime index are checked where the part is addressed.
bool constantSelection(const MirProgram &mir, const SemanticType &storage,
                       const MirPlace &place) {
  if (place.projections.empty())
    return true;
  if (place.access != AccessMode::ReadOnly)
    return false;
  const auto *selected = &storage;
  bool stored = false;
  for (const auto &part : place.projections) {
    // A stored reference's referent: constant storage too, since every
    // address a constant holds names a constant (fillableAddresses).
    if (std::exchange(stored, false)) {
      if (part.kind != MirProjectionKind::Dereference ||
          selected->kind != SemanticType::Reference ||
          selected->arguments.size() != 1)
        return false;
      selected = &selected->arguments.front();
      continue;
    }
    if (part.kind == MirProjectionKind::Index) {
      if (selected->kind != SemanticType::Array ||
          selected->arguments.size() != 1 ||
          (!part.index && !part.constantIndex))
        return false;
      selected = &selected->arguments.front();
      continue;
    }
    const auto *owner = part.kind == MirProjectionKind::Field
                            ? record(mir, *selected)
                            : nullptr;
    if (!owner)
      return false;
    const auto field =
        std::ranges::find_if(owner->declaredFields, [&](const auto &item) {
          return item.symbol == part.field;
        });
    if (field == owner->declaredFields.end())
      return false;
    stored = field->type.kind == SemanticType::Reference;
    selected = &field->type;
  }
  return *selected == place.type;
}

// Whether every address a constant's value holds is one native code fills
// in: a read-only pointer or reference to verified constant storage, held in
// a field, an element or the active payload of an enum.
bool fillableAddresses(const MirProgram &mir, const ConstantValue &value,
                       const SemanticType &type) {
  const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
  if (!aggregate || !aggregate->value)
    return true;
  const auto &node = *aggregate->value;
  if (node.staticAddress) {
    const auto resolved =
        resolveMirConstantAddress(mir, *node.staticAddress, type);
    return isStaticAddressConstant(node, type) && resolved && !resolved->erased;
  }
  if (node.kind == ConstantAggregateKind::PayloadEnum) {
    const auto *payload = mir.findPayloadEnum(type);
    if (!payload || node.variant >= payload->variants.size() ||
        node.elements.size() !=
            payload->variants[node.variant].payloadTypes.size())
      return false;
    for (size_t i = 0; i < node.elements.size(); ++i)
      if (!fillableAddresses(mir, node.elements[i],
                             payload->variants[node.variant].payloadTypes[i]))
        return false;
    return true;
  }
  if (node.kind == ConstantAggregateKind::Array) {
    if (type.kind != SemanticType::Array || type.arguments.size() != 1)
      return false;
    for (const auto &element : node.elements)
      if (!fillableAddresses(mir, element, type.arguments.front()))
        return false;
    return true;
  }
  if (node.kind != ConstantAggregateKind::Object)
    return constantAddressDependencies(value).empty();
  const auto *owner = record(mir, type);
  if (!owner)
    return constantAddressDependencies(value).empty();
  for (const auto &field : node.fields) {
    const auto declared =
        std::ranges::find_if(owner->declaredFields, [&](const auto &item) {
          return item.symbol == field.symbol;
        });
    if (declared == owner->declaredFields.end() ||
        !fillableAddresses(mir, field.value, declared->type))
      return false;
  }
  return true;
}

bool localScalar(const SemanticType &type) {
  return constantIntegerDomain(type).has_value() ||
         type == SemanticType::Bool || type == SemanticType::Char;
}
bool ordinaryCleanup(const MirDropType &);
void admit(const MirInstruction &op, const ProceduralLowering &plan,
           const MirBody &body) {
  const bool syntax =
      plan.isMacro() && (syntaxIntrinsic(op.intrinsic) ||
                         intrinsicTerminalFailureOutcome(op.intrinsic));
  bool narrow = plan.isMacro() &&
                op.intrinsic == IntrinsicKind::TextViewNarrow &&
                op.unsafeOperation == UnsafeOperationKind::PointerArithmetic;
  const bool text = plan.isMacro() &&
                    op.intrinsic == IntrinsicKind::TextViewFromAddress &&
                    op.result && !op.receiver && !op.functionTarget &&
                    op.operands.size() == 3 &&
                    op.operands[0].type.kind == SemanticType::RawPointer &&
                    op.operands[0].type.arguments.size() == 1 &&
                    op.operands[0].type.arguments[0] == SemanticType::Char &&
                    op.operands[1].type == SemanticType::UInt64 &&
                    op.operands[2].type.kind == SemanticType::Reference &&
                    op.info.type == SemanticType::StringView &&
                    op.unsafeOperation == UnsafeOperationKind::RawDereference;
  const bool numeric =
      plan.isMacro() &&
      (op.intrinsic == IntrinsicKind::NumericAliasConversion ||
       op.intrinsic == IntrinsicKind::NumericTypeParameterConversion) &&
      op.operands.size() == 1 && !op.functionTarget && !op.receiver &&
      op.result && constantIntegerDomain(op.operands[0].type) &&
      constantIntegerDomain(op.info.type);
  bool bounds =
      plan.isMacro() && op.intrinsic == IntrinsicKind::StorageBoundsCheck;
  const bool arithmetic =
      plan.isMacro() && integerArithmeticIntrinsic(op.intrinsic).has_value();
  if (arithmetic) {
    const auto kind = *integerArithmeticIntrinsic(op.intrinsic);
    if (op.operands.size() != 2 || !op.result || op.functionTarget ||
        op.receiver || !constantIntegerDomain(op.operands[0].type) ||
        op.operands[0].type != op.operands[1].type ||
        op.info.type != (kind.mode == IntegerArithmeticMode::OverflowPredicate
                             ? SemanticType::Bool
                             : op.operands[0].type))
      reject("invalid integer intrinsic");
  }
  const bool query =
      plan.isMacro() && op.intrinsic == IntrinsicKind::ConstantEvaluation;
  if (query &&
      (op.receiver || !op.operands.empty() || op.functionTarget || !op.result ||
       !op.parameterTypes.empty() || op.info.type != SemanticType::Bool))
    reject("invalid constant evaluation query");
  const bool layout =
      plan.isMacro() && (op.intrinsic == IntrinsicKind::ObjectSize ||
                         op.intrinsic == IntrinsicKind::ObjectAlignment);
  if (layout) {
    if (!mir_detail::objectLayoutQuery(plan.mir(), op))
      reject("invalid object layout query");
    (void)plan.layout(*op.objectLayoutType);
  }
  const bool arrayEndpoint = plan.isMacro() && op.receiver &&
                             op.operands.empty() &&
                             op.receiver->type.kind == SemanticType::Array &&
                             supportedType(op.receiver->type, plan) &&
                             (op.intrinsic == IntrinsicKind::ArraySize ||
                              op.intrinsic == IntrinsicKind::ArrayRangeBegin);
  const bool size =
      arrayEndpoint || (plan.isMacro() &&
                        (op.intrinsic == IntrinsicKind::StringViewSize ||
                         op.intrinsic == IntrinsicKind::StringViewEmpty) &&
                        op.receiver && op.operands.empty() &&
                        op.receiver->type == SemanticType::StringView);
  if (op.receiver && !size) {
    auto *method = op.functionTarget
                       ? plan.mir().findFunctionInstance(*op.functionTarget)
                       : nullptr;
    auto *owner = method && method->owner
                      ? plan.mir().findClassInstance(*method->owner)
                      : nullptr;
    if (!owner || method->staticMember || !plan.isMacro() ||
        !supportedType(owner->type, plan) || op.receiver->type != owner->type)
      reject("unsupported method receiver");
  }
  const bool move = plan.isMacro() && op.kind == MirInstructionKind::Move &&
                    op.intrinsic == IntrinsicKind::Move;
  // A verified full-expression boundary inherits its source unsafe marker
  // but performs no operation. Its producer is admitted independently.
  const bool projectedLoan =
      plan.isMacro() &&
      (op.kind == MirInstructionKind::Borrow ||
       op.kind == MirInstructionKind::EndBorrow) &&
      (op.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall ||
       op.unsafeOperation == UnsafeOperationKind::RawDereference ||
       op.unsafeOperation == UnsafeOperationKind::RawIndex ||
       op.unsafeOperation == UnsafeOperationKind::ErasedReferenceRestore) &&
      op.loan;
  // Loading the checked referent of an unsafe call retains the marker
  // of the producing call. This gives no permission to dereference raw storage.
  const auto *source = op.operands.size() == 1 && op.operands[0].place
                           ? body.findPlace(op.operands[0].place)
                           : nullptr;
  const bool readLoan =
      plan.isMacro() && op.kind == MirInstructionKind::Load &&
      op.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall && source &&
      source->root == MirPlaceRootKind::Loan && source->projections.empty() &&
      source->loan && !op.rawMemoryAccess;
  // Preparing an argument from the value of an unsafe call (a taken
  // object passed on to its construction) retains the producer's marker
  // but performs no unsafe operation itself.
  const bool forwarded =
      plan.isMacro() && op.kind == MirInstructionKind::CallInput &&
      op.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall &&
      !op.operands.empty() && !op.rawMemoryAccess &&
      std::ranges::all_of(op.operands, [](const auto &operand) {
        return operand.kind == MirOperandKind::Value && operand.value &&
               !operand.place;
      });
  const bool boundary = plan.isMacro() &&
                        op.kind == MirInstructionKind::Lifecycle &&
                        op.fullExpressionEnd && !op.result && !op.destination &&
                        op.operands.empty() && !op.receiver;
  // A temporary's cleanup at the end of a full expression that assigned
  // through a pointer keeps the expression's marker; the cleanup itself
  // touches only the temporary.
  const bool retiredTemporary =
      plan.isMacro() && op.kind == MirInstructionKind::Drop &&
      !op.rawMemoryAccess && op.destination &&
      body.findPlace(*op.destination) &&
      body.findPlace(*op.destination)->projections.empty() &&
      (body.findPlace(*op.destination)->root == MirPlaceRootKind::Temporary ||
       body.findPlace(*op.destination)->root == MirPlaceRootKind::Value) &&
      (op.unsafeOperation == UnsafeOperationKind::RawDereference ||
       op.unsafeOperation == UnsafeOperationKind::RawIndex ||
       op.unsafeOperation == UnsafeOperationKind::RawMember);
  const bool refusal =
      plan.refusesCall(op) &&
      (op.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall ||
       op.unsafeOperation == UnsafeOperationKind::ForeignPointerCall);
  const bool localAccess = plan.isMacro() && plan.localAccess(op);
  // A raw access only through a loan formed earlier (a reference bound to
  // a pointer's referent, a call on it): no place here is reached through
  // the pointer itself.
  const auto rawPlace = [&](const MirOperand &arg) {
    // A loan's place names the referent the loan was formed from, located
    // again as the borrow located it.
    if (arg.kind == MirOperandKind::Loan && arg.loan)
      return false;
    const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    return place && std::ranges::any_of(place->projections, [](auto &part) {
             return part.kind == MirProjectionKind::RawDereference ||
                    part.kind == MirProjectionKind::RawIndex;
           });
  };
  const auto *rawDestination =
      op.destination ? body.findPlace(*op.destination) : nullptr;
  const bool rawLoan =
      plan.isMacro() && op.rawMemoryAccess &&
      (op.kind == MirInstructionKind::Initialize ||
       op.kind == MirInstructionKind::Call) &&
      std::ranges::none_of(op.operands, rawPlace) &&
      !(op.receiver && rawPlace(*op.receiver)) &&
      !(rawDestination &&
        std::ranges::any_of(rawDestination->projections, [](auto &part) {
          return part.kind == MirProjectionKind::RawDereference ||
                 part.kind == MirProjectionKind::RawIndex;
        }));
  // T() for a type parameter that became a type without a constructor.
  const bool defaulted =
      plan.isMacro() && op.kind == MirInstructionKind::Call &&
      op.intrinsic == IntrinsicKind::DefaultTypeParameterConstruction &&
      !op.receiver && !op.functionTarget && op.operands.empty() && op.result &&
      supportedType(op.info.type, plan);
  const bool storage = plan.isMacro() && plan.storageCall(op);
  if (storage &&
      (op.intrinsic == IntrinsicKind::RawBorrow ||
       op.intrinsic == IntrinsicKind::RawBorrowMut ||
       op.intrinsic == IntrinsicKind::ObjectBorrowOwned ||
       op.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut) &&
      !mir_detail::rawBorrowResultLoan(body, op))
    reject("missing storage loan");
  const bool erased =
      plan.isMacro() &&
      (op.intrinsic == IntrinsicKind::EraseReference ||
       op.intrinsic == IntrinsicKind::RestoreReference) &&
      mir_detail::erasedReferenceResultLoan(plan.mir(), body, op);
  const bool unique = plan.isMacro() && op.kind == MirInstructionKind::Call &&
                      !op.receiver && !op.functionTarget &&
                      (op.intrinsic == IntrinsicKind::AllocateUniqueOwner ||
                       op.intrinsic == IntrinsicKind::UniqueOwnerBorrow ||
                       op.intrinsic == IntrinsicKind::UniqueOwnerBorrowMut ||
                       op.intrinsic == IntrinsicKind::UniqueOwnerIsNull ||
                       op.intrinsic == IntrinsicKind::UniqueOwnerSwap);
  if (unique && op.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
      !plan.refusal(op) &&
      (op.info.type.kind != SemanticType::UniqueOwner ||
       op.info.type.arguments.size() != 1 ||
       (op.info.type.arguments.front().kind == SemanticType::Class &&
        (!op.objectAllocation || !op.constructorTarget))))
    reject("unsupported owner allocation");
  const bool checked =
      plan.isMacro() && intrinsicBooleanFailureOutcome(op.intrinsic) &&
      op.kind == MirInstructionKind::Call && !op.functionTarget && !op.result &&
      !op.receiver && op.operands.size() == 1 &&
      op.operands.front().type == SemanticType::Bool;
  const bool direct =
      plan.isMacro() && op.functionTarget &&
      op.kind == MirInstructionKind::Call &&
      op.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall;
  const bool pointerArithmetic =
      plan.isMacro() && op.kind == MirInstructionKind::Compute &&
      (op.operation == MirOperation::PointerAdd ||
       op.operation == MirOperation::PointerSubtract ||
       op.operation == MirOperation::PointerDifference) &&
      op.unsafeOperation == UnsafeOperationKind::PointerArithmetic;
  if (pointerArithmetic &&
      (op.operands.size() != 2 ||
       op.operands[0].type.kind != SemanticType::RawPointer ||
       (op.operation == MirOperation::PointerDifference
            ? (op.operands[1].type.kind != SemanticType::RawPointer ||
               op.info.type != SemanticType::Int64)
            : !constantIntegerDomain(op.operands[1].type)) ||
       !op.result))
    reject("unsupported pointer offset");
  // p++, p--, p += n on a raw pointer local: MIR commits the computed
  // pointer (Storage::Advance) with the arithmetic's unsafe kind.
  const bool pointerCommit =
      plan.isMacro() && op.kind == MirInstructionKind::Assign &&
      op.unsafeOperation == UnsafeOperationKind::PointerArithmetic &&
      op.operands.size() == 1 &&
      op.operands.front().kind == MirOperandKind::Value &&
      op.operands.front().type.kind == SemanticType::RawPointer &&
      rawDestination && rawDestination->projections.empty() &&
      rawDestination->type == op.operands.front().type;
  if (op.tombstone ||
      (op.literalProvenance.kind != MirLiteralProvenanceKind::None &&
       op.literalProvenance.kind != MirLiteralProvenanceKind::Source) ||
      (op.tracksCaller && !plan.isMacro()) ||
      (op.rawMemoryAccess && !localAccess && !rawLoan) ||
      (!boundary && !retiredTemporary && !text && !readLoan && !forwarded &&
       !projectedLoan && !narrow && !erased && !refusal && !localAccess &&
       !rawLoan && !direct && !storage && !pointerArithmetic &&
       !pointerCommit && op.unsafeOperation != UnsafeOperationKind::None) ||
      (!syntax && !size && !layout && !move && !narrow && !bounds &&
       !arithmetic && !query && !storage && !checked && !numeric && !unique &&
       !text && !erased && !defaulted && op.intrinsic != IntrinsicKind::None) ||
      op.bodyTarget ||
      (op.constructorTarget &&
       (!plan.isMacro() ||
        (op.kind != MirInstructionKind::Construct &&
         !(unique && op.intrinsic == IntrinsicKind::AllocateUniqueOwner) &&
         !(storage &&
           (op.intrinsic == IntrinsicKind::ObjectConstruct ||
            op.intrinsic == IntrinsicKind::ObjectConstructOwned))))) ||
      op.lambdaTarget || op.functionPointerFunctionTarget ||
      op.functionPointerLambdaTarget || op.nativeCalleeType ||
      (op.callableInvocation &&
       (!plan.isMacro() || !procedural::directInvocation(op))) ||
      op.nativeCallbackAdapter || op.threadTaskAdapter ||
      op.threadLocalStorage ||
      op.synchronization.kind != SynchronizationOperationKind::None ||
      op.dispatch != CallDispatch::Static ||
      (op.kind == MirInstructionKind::Call) !=
          (op.functionTarget.has_value() || syntax || size || layout ||
           narrow || bounds || arithmetic || query || storage || checked ||
           numeric || unique || erased || text || defaulted) ||
      (syntax && op.functionTarget))
    reject(("unsupported operation or non-static dependency at instruction " +
            std::to_string(op.id) + " (intrinsic " +
            std::to_string(static_cast<unsigned>(op.intrinsic)) + ")")
               .c_str());
  for (const auto &operand : op.operands)
    if (!supportedType(operand.type, plan) && !plan.erasedObject(operand.type))
      reject("unsupported operand type");
  switch (op.kind) {
  case MirInstructionKind::CleanupBeforeAssign:
    if (!plan.isMacro() || !op.destination || !op.replacementCleanup ||
        !supportedType(op.replacementCleanup->type, plan) ||
        !ordinaryCleanup(*op.replacementCleanup))
      reject("unsupported replacement");
    break;
  case MirInstructionKind::AllocateObject:
    if (!plan.isMacro() || !op.destination || !op.objectAllocation ||
        op.info.type.kind != SemanticType::UniqueOwner ||
        !supportedType(op.info.type, plan))
      reject("unsupported uninitialized allocation");
    break;
  case MirInstructionKind::Drop:
    if (!plan.isMacro() || op.replacementCleanup)
      reject("unsupported cleanup");
    break;
  case MirInstructionKind::Compute:
    if (op.operation == MirOperation::Convert &&
        (op.info.type.kind == SemanticType::RawPointer ||
         (!op.operands.empty() &&
          op.operands.front().type.kind == SemanticType::RawPointer))) {
      if (!plan.isMacro() || op.operands.size() != 1 || !op.result ||
          op.info.type.kind != SemanticType::RawPointer ||
          op.operands[0].type.kind != SemanticType::RawPointer ||
          op.info.type.arguments.size() != 1 ||
          (op.info.type.arguments[0] != SemanticType::Void &&
           !plan.regionKey(op.info.type.arguments[0])))
        reject("unsupported raw conversion");
      if (op.info.type.arguments[0] != SemanticType::Void)
        (void)plan.layout(op.info.type.arguments[0]);
    }
    // No operation computes text: its bytes belong to the request, and a view
    // of them is written as a literal, copied, or read out of the storage that
    // holds it. A selected payload field is such a read, and its enum's
    // lifetime, active variant and budget are checked whatever the field's
    // type is (ProceduralWork::before).
    if (op.info.type == SemanticType::StringView &&
        !(plan.isMacro() && op.operation == MirOperation::Identity &&
          op.operands.size() == 1 && op.operands[0].type == op.info.type) &&
        !(plan.isMacro() && op.operation == MirOperation::PayloadExtract &&
          op.operands.size() == 1 && op.enumVariant && op.payloadIndex) &&
        (op.operation != MirOperation::Literal || !op.literal ||
         !std::holds_alternative<std::string>(*op.literal)))
      reject("unsupported text producer");
    break;
  case MirInstructionKind::ActivateBorrow:
  case MirInstructionKind::Borrow:
  case MirInstructionKind::Move:
  case MirInstructionKind::Construct:
  case MirInstructionKind::EndBorrow:
    if (!plan.isMacro())
      reject("unsupported loan");
    break;
  case MirInstructionKind::Load:
  case MirInstructionKind::Initialize:
  case MirInstructionKind::Assign:
  case MirInstructionKind::CallInput:
  case MirInstructionKind::Call:
  case MirInstructionKind::Lifecycle:
    break;
  default:
    reject("unsupported instruction");
  }
  switch (op.operation) {
  case MirOperation::None:
  case MirOperation::Literal:
    break;
  case MirOperation::Aggregate:
    if (!plan.isMacro() || op.info.type.kind != SemanticType::Array ||
        !supportedType(op.info.type, plan) ||
        op.operands.size() > op.info.type.arrayLength)
      reject("unsupported aggregate");
    if (op.operands.size() < op.info.type.arrayLength) {
      auto *leaf = &op.info.type.arguments.front();
      while (leaf->kind == SemanticType::Array)
        leaf = &leaf->arguments.front();
      if (leaf->kind == SemanticType::Class ||
          leaf->kind == SemanticType::Reference ||
          (leaf->kind == SemanticType::Enum &&
           plan.mir().findPayloadEnum(*leaf)))
        reject("missing aggregate element initializer");
    }
    break;
  case MirOperation::Index:
    if (!plan.isMacro() || !op.result || op.operands.size() != 2 ||
        op.operands[0].type != SemanticType::StringView ||
        !constantIntegerDomain(op.operands[1].type) ||
        op.info.type != SemanticType::Char)
      reject("unsupported index");
    break;
  case MirOperation::PointerAdd:
  case MirOperation::PointerSubtract:
  case MirOperation::PointerDifference:
    if (!pointerArithmetic)
      reject("unsupported pointer offset");
    break;
  case MirOperation::AddressOf: {
    if (plan.isMacro() && procedural::indexGuard(body, op))
      break;
    const auto *place = op.operands.size() == 1
                            ? body.findPlace(op.operands.front().place)
                            : nullptr;
    if (!plan.isMacro() || !place || op.kind != MirInstructionKind::Compute ||
        !op.result || op.operands.front().kind != MirOperandKind::Address ||
        !plan.elementKey(place->type) ||
        // Any place a borrow designates: the root and every selection up
        // to the object, through references, owners and items alike. The
        // host roots it where the reference's referent is rooted.
        !(place->root == MirPlaceRootKind::Binding ||
          place->root == MirPlaceRootKind::This ||
          (place->root == MirPlaceRootKind::Loan && place->loan) ||
          place->root == MirPlaceRootKind::Value ||
          (place->root == MirPlaceRootKind::Symbol &&
           place->access == AccessMode::ReadOnly)) ||
        // A part of a pointer's referent: the pointer's own dereference or
        // index, then the members the address selects in the referent
        // (Storage::Derive). The referent itself is the pointer.
        !(procedural::derivedAddress(*place) ||
          std::ranges::all_of(place->projections,
                              [](auto &p) {
                                return p.kind == MirProjectionKind::Field ||
                                       p.kind == MirProjectionKind::Index ||
                                       p.kind == MirProjectionKind::Dereference;
                              })) ||
        op.info.type.kind != SemanticType::RawPointer ||
        op.info.type.arguments.size() != 1 ||
        op.info.type.arguments.front() != place->type)
      reject("unsupported local address");
    break;
  }
  case MirOperation::PayloadConstruct:
  case MirOperation::PayloadExtract:
  case MirOperation::EnumConstant:
  case MirOperation::Convert:
  case MirOperation::BitwiseAnd:
  case MirOperation::BitwiseOr:
  case MirOperation::BitwiseXor:
  case MirOperation::BitwiseNot:
  case MirOperation::ShiftLeft:
  case MirOperation::ShiftRight:
    if (!plan.isMacro())
      reject("unsupported scalar operation");
    break;
  // A compound assignment through a pointer (a named place's is a load and
  // an operation): its operation fails as the separate one does.
  case MirOperation::AddAssign:
  case MirOperation::SubtractAssign:
  case MirOperation::MultiplyAssign:
  case MirOperation::DivideAssign:
  case MirOperation::RemainderAssign:
  case MirOperation::BitwiseAndAssign:
  case MirOperation::BitwiseOrAssign:
  case MirOperation::BitwiseXorAssign:
  case MirOperation::ShiftLeftAssign:
  case MirOperation::ShiftRightAssign:
    if (!plan.isMacro() || !plan.localAccess(op))
      reject("unsupported scalar operation");
    break;
  case MirOperation::Identity:
  case MirOperation::Add:
  case MirOperation::Subtract:
  case MirOperation::Multiply:
  case MirOperation::Divide:
  case MirOperation::Remainder:
  case MirOperation::Equal:
  case MirOperation::NotEqual:
  case MirOperation::Less:
  case MirOperation::LessEqual:
  case MirOperation::Greater:
  case MirOperation::GreaterEqual:
  case MirOperation::Positive:
  case MirOperation::Negate:
  case MirOperation::LogicalNot:
  case MirOperation::Assign:
    break;
  default:
    reject("unsupported scalar operation");
  }
  for (size_t i = 0; i < op.definedFailure.localOrigins.size(); ++i) {
    if (!op.localFailureSites.at(i))
      reject("missing failure site");
    if (intrinsicTerminalFailureOutcome(op.intrinsic))
      continue;
    for (auto outcome : op.definedFailure.localOrigins[i].outcomes)
      (void)proceduralFailure(op, outcome.code);
  }
}

bool ordinaryCleanup(const MirDropType &item) {
  if (!item.requiresActiveCleanup)
    return true;
  if (item.polymorphicCleanup || item.recursiveCleanup || item.lambdaInstance)
    return false;
  if (item.fixedArray)
    return item.type.kind == SemanticType::Array &&
           item.type.arguments.size() == 1 && item.aggregate.size() == 1 &&
           item.aggregate.front().type == item.type.arguments.front() &&
           ordinaryCleanup(item.aggregate.front());
  if (item.type.kind == SemanticType::Enum)
    return !item.destructor &&
           std::ranges::all_of(item.aggregate, [](const auto &child) {
             return child.payloadVariant && child.payloadField &&
                    ordinaryCleanup(child);
           });
  if (item.type.kind == SemanticType::UniqueOwner)
    return item.aggregate.empty() ||
           (item.aggregate.size() == 1 && !item.destructor &&
            ordinaryCleanup(item.aggregate.front()));
  if (!item.classInstance || item.type.kind != SemanticType::Class ||
      (!item.destructor && item.aggregate.empty()))
    return false;
  return std::ranges::all_of(item.aggregate, [](const auto &child) {
    return child.uniqueOwnerField && !child.uniqueOwnerBase &&
           !child.captureIndex && ordinaryCleanup(child);
  });
}

void admit(MirBodyAddress address, const ProceduralLowering &plan, bool root,
           std::vector<Site> &services) {
  auto local = [&](const SemanticType &t) { return supportedType(t, plan); };
  // A place or value of a type constant execution cannot store at all: the
  // evaluator fails at whatever instruction would produce it (refusal).
  std::set<std::size_t> guardedPlaces, guardedValues;
  auto guard = [&](const SemanticType &t, std::set<std::size_t> &into,
                   std::size_t id) {
    if (!plan.isMacro() || evaluatorObserves(t, plan) ||
        plan.erasedObject(t.kind == SemanticType::Reference &&
                                  t.arguments.size() == 1
                              ? t.arguments.front()
                              : t))
      return false;
    into.insert(id);
    return true;
  };
  auto *selected = findMirBody(plan.mir(), address);
  if (!selected || !selected->entry || !selected->findBlock(selected->entry))
    reject("missing callable body");
  const auto &body = *selected;
  if (address.kind == MirBodyKind::Constructor) {
    auto *ctor = plan.mir().findConstructorInstance(address.owner);
    auto *owner = ctor ? plan.mir().findClassInstance(ctor->owner) : nullptr;
    if (!plan.isMacro() || !owner || !local(owner->type) ||
        plan.isHandle(owner->type) ||
        (!ctor->constexprConstructor && !ctor->generatedDefault) ||
        ctor->definitionKind != MirDefinitionKind::Source ||
        ctor->requiresUnsafe ||
        !std::ranges::all_of(ctor->parameterTypes, local) ||
        ctor->initializers.size() != owner->declaredFields.size())
      reject("unsupported constructor");
    for (auto &field : owner->declaredFields) {
      auto matches = std::ranges::count_if(ctor->initializers, [&](auto &init) {
        return init.kind == ConstructorInitializerTargetKind::Field &&
               init.field == field.symbol && !init.generatedDefault &&
               init.storesReference ==
                   (field.type.kind == SemanticType::Reference) &&
               !init.constructorTarget;
      });
      if (field.type.kind == SemanticType::Reference &&
          std::ranges::count_if(body.loans, [&](const auto &loan) {
            return loan.kind == MirLoanKind::Stored &&
                   loan.storedField == field.symbol;
          }) != 1)
        reject("missing checked reference publication");
      if (matches != 1)
        reject("missing field initializer");
    }
  } else if (address.kind == MirBodyKind::Destructor) {
    auto *dtor = plan.mir().findDestructorInstance(address.owner);
    auto *owner = dtor ? plan.mir().findClassInstance(dtor->owner) : nullptr;
    if (!plan.isMacro() || !owner || !local(owner->type) ||
        plan.isHandle(owner->type) || owner->destructor != dtor->id ||
        dtor->definitionKind != MirDefinitionKind::Source)
      reject("unsupported destructor");
  } else {
    if (address.kind != MirBodyKind::Function)
      reject("unsupported body");
    const auto &fn = *plan.mir().findFunctionInstance(address.owner);
    if (fn.definitionKind != MirDefinitionKind::Source ||
        (!root && !fn.constexprFunction) || fn.proceduralFunction != root ||
        fn.virtualMethod || fn.entryKind != ProgramEntryKind::None ||
        fn.cThreadOperation != CThreadRuntimeOperation::None ||
        fn.processMemoryOperation != ProcessMemoryRuntimeOperation::None ||
        (fn.owner &&
         (!plan.isMacro() || !plan.mir().findClassInstance(*fn.owner) ||
          !local(plan.mir().findClassInstance(*fn.owner)->type))) ||
        fn.async || (fn.requiresUnsafe && !plan.isMacro()) ||
        (fn.tracksCaller && !plan.isMacro()) ||
        fn.linkage != LanguageLinkage::Gti || !body.entry ||
        !body.findBlock(body.entry) ||
        (!local(fn.returnType) &&
         !(plan.isMacro() && fn.returnType == SemanticType::Void)) ||
        !std::all_of(fn.parameterTypes.begin(), fn.parameterTypes.end(), local))
      reject("requires an admitted constexpr definition");
  }
  // A body the evaluator refuses as it enters never runs its cleanups.
  const bool entered = !plan.refusesEntry(address);
  for (const auto &drop : body.dropObligations)
    if (!plan.isMacro() ||
        (drop.kind != MirDropObligationKind::Binding &&
         drop.kind != MirDropObligationKind::PreparedParameter &&
         drop.kind != MirDropObligationKind::Value &&
         drop.kind != MirDropObligationKind::ObjectAllocation &&
         drop.kind != MirDropObligationKind::ConstructionRollback &&
         drop.kind != MirDropObligationKind::ReturnResult) ||
        ((!local(drop.dropType.type) || !ordinaryCleanup(drop.dropType)) &&
         entered))
      reject("unsupported cleanup obligation");
  // EndBorrow also retires verifier-only dependencies on borrowed text.
  // The admitted scalar and handle cells have request-long backing.
  if (!plan.isMacro() && !body.loans.empty())
    reject("unsupported loan or cleanup obligation");
  for (const auto &place : body.places) {
    // Guarded storage is never reached (below), whatever its shape.
    if (guard(place.type, guardedPlaces, place.id))
      continue;
    if (plan.isMacro() && place.root == MirPlaceRootKind::Binding &&
        !place.foreignStorage) {
      if (place.projections.empty() &&
          place.type.kind == SemanticType::TypePack &&
          place.type.concretePack &&
          std::ranges::all_of(place.type.arguments, local))
        continue;
      if (place.projections.size() == 1 &&
          place.projections[0].kind == MirProjectionKind::PackElement &&
          place.projections[0].constantIndex && local(place.type)) {
        auto index = *place.projections[0].constantIndex;
        if (std::ranges::any_of(body.places, [&](auto &p) {
              return p.root == MirPlaceRootKind::Binding &&
                     p.binding == place.binding && p.projections.empty() &&
                     p.type.kind == SemanticType::TypePack &&
                     p.type.concretePack && index < p.type.arguments.size() &&
                     p.type.arguments[index] == place.type;
            }))
          continue;
      }
    }
    if (plan.isMacro() && place.root == MirPlaceRootKind::Symbol) {
      // Constant storage native code holds: the constant's own type, and,
      // for a constant whose value holds addresses, every constant those
      // address (native code fills the addresses in on first use).
      auto stored = [&](SymbolId symbol) {
        auto *storage = findMirConstantStorage(plan.mir(), symbol);
        return storage && procedural::dataConstant(plan.mir(), symbol) &&
               !plan.isHandle(storage->type) &&
               (local(storage->type) ||
                (storage->type.kind == SemanticType::Array &&
                 storage->type.arguments.size() == 1 &&
                 constantIntegerDomain(storage->type.arguments.front())));
      };
      auto *storage = findMirConstantStorage(plan.mir(), place.symbol);
      // Only a macro fills addresses in (its image holds zero there): any
      // other procedural unit refuses a constant that holds one.
      if (!storage || !stored(place.symbol) || place.foreignStorage ||
          place.capture ||
          (!plan.isMacro() &&
           !constantAddressDependencies(
                *procedural::dataConstant(plan.mir(), place.symbol))
                .empty()) ||
          !constantSelection(plan.mir(), storage->type, place) ||
          !std::ranges::all_of(
              procedural::addressedConstants(plan.mir(), place.symbol),
              [&](SymbolId addressed) {
                return addressed != place.symbol && stored(addressed);
              }) ||
          !std::ranges::all_of(
              procedural::addressHolders(plan.mir(), place.symbol),
              [&](SymbolId holder) {
                return fillableAddresses(
                    plan.mir(), *procedural::dataConstant(plan.mir(), holder),
                    findMirConstantStorage(plan.mir(), holder)->type);
              }))
        reject("requires verified constant storage");
      continue;
    }
    // A record reached through a raw pointer is named, and projected to
    // its fields and their elements, as through a reference.
    if (plan.isMacro() && place.root == MirPlaceRootKind::Value &&
        !place.projections.empty() &&
        (place.projections.front().kind == MirProjectionKind::RawDereference ||
         place.projections.front().kind == MirProjectionKind::RawIndex) &&
        (place.projections.size() > 1 ||
         place.type.kind == SemanticType::Class) &&
        std::ranges::all_of(place.projections | std::views::drop(1),
                            [](auto &p) {
                              return p.kind == MirProjectionKind::Field ||
                                     p.kind == MirProjectionKind::Index;
                            }) &&
        local(place.type) && !place.foreignStorage) {
      auto *source = body.findValue(place.value);
      if (!source || source->info.type.kind != SemanticType::RawPointer ||
          source->info.type.arguments.size() != 1 ||
          !plan.regionKey(source->info.type.arguments[0]) ||
          source->info.type.arguments[0].kind != SemanticType::Class)
        reject("unverified pointer designation");
      continue;
    }
    if (plan.isMacro() && place.root == MirPlaceRootKind::Value &&
        place.projections.size() == 1 &&
        (place.projections.front().kind == MirProjectionKind::RawDereference ||
         place.projections.front().kind == MirProjectionKind::RawIndex) &&
        (localScalar(place.type) || plan.byteValue(place.type)) &&
        !place.foreignStorage) {
      auto *source = body.findValue(place.value);
      if (!source || source->info.type.kind != SemanticType::RawPointer ||
          source->info.type.arguments.size() != 1 ||
          source->info.type.arguments[0] != place.type)
        reject("unverified pointer designation");
      continue;
    }
    if ((place.root != MirPlaceRootKind::Binding &&
         !(plan.isMacro() && (place.root == MirPlaceRootKind::This ||
                              place.root == MirPlaceRootKind::Loan ||
                              place.root == MirPlaceRootKind::Temporary ||
                              place.root == MirPlaceRootKind::Value))) ||
        (!place.projections.empty() &&
         (!plan.isMacro() ||
          !std::ranges::all_of(place.projections,
                               [](auto &p) {
                                 return p.kind == MirProjectionKind::Field ||
                                        p.kind == MirProjectionKind::Index ||
                                        p.kind ==
                                            MirProjectionKind::Dereference;
                               }))) ||
        (!local(place.type) && !(place.access == AccessMode::ReadOnly &&
                                 plan.erasedObject(place.type))) ||
        place.foreignStorage)
      reject("requires admitted local storage");
  }
  for (const auto &value : body.values)
    if (!local(value.info.type) &&
        !(value.info.category == ValueCategory::Place &&
          value.info.access == AccessMode::ReadOnly &&
          plan.erasedObject(value.info.type)) &&
        !guard(value.info.type, guardedValues, value.id))
      reject("unsupported value type");
  // A guarded place or value can hold something only once an instruction
  // fills it, and every instruction that produces or stores a value of its
  // type is refused, so reading, switching on or destroying it is never
  // reached. Storage built in place part by part is the exception: a part of
  // a guarded local may have a storable type of its own. Any instruction
  // that runs unrefused and fills guarded storage (the value it produces, or
  // the place it writes, or any part of a guarded local) refuses the unit as
  // before.
  const auto sameRoot = [](const MirPlace &a, const MirPlace &b) {
    return a.root == b.root && a.binding == b.binding &&
           a.temporary == b.temporary && a.value == b.value &&
           (a.root == MirPlaceRootKind::Binding ||
            a.root == MirPlaceRootKind::Temporary ||
            a.root == MirPlaceRootKind::Value);
  };
  if (!guardedPlaces.empty())
    for (const auto &place : body.places)
      if (!place.projections.empty() &&
          std::ranges::any_of(body.places, [&](const MirPlace &whole) {
            return whole.projections.empty() &&
                   guardedPlaces.contains(whole.id) && sameRoot(whole, place);
          }))
        guardedPlaces.insert(place.id);
  if (entered && (!guardedPlaces.empty() || !guardedValues.empty()))
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions)
        if (!plan.refusal(op) &&
            ((op.result && guardedValues.contains(*op.result)) ||
             (op.destination && guardedPlaces.contains(*op.destination))))
          reject("fills storage constant execution cannot hold");
  // A guarded place reached through a raw pointer needs no fill: the
  // evaluator reaches it and fails later, inside the operation. Anything
  // but an instruction refused where it is reached that uses one refuses
  // the unit.
  const auto raw = [&](const MirOperand &arg) {
    const auto *place = arg.place && guardedPlaces.contains(arg.place)
                            ? body.findPlace(arg.place)
                            : nullptr;
    return place && std::ranges::any_of(place->projections, [](auto &part) {
             return part.kind == MirProjectionKind::RawDereference ||
                    part.kind == MirProjectionKind::RawIndex;
           });
  };
  if (entered && !guardedPlaces.empty())
    for (const auto &block : body.blocks) {
      for (const auto &op : block.instructions)
        if (!plan.refusal(op) && (std::ranges::any_of(op.operands, raw) ||
                                  (op.receiver && raw(*op.receiver))))
          reject("reads storage constant execution cannot hold");
      const auto &end = block.terminator;
      if (!plan.refusesTerminator(body, block) &&
          ((end.value && raw(*end.value)) ||
           std::ranges::any_of(end.targetArguments, raw) ||
           std::ranges::any_of(end.elseArguments, raw)))
        reject("reads storage constant execution cannot hold");
    }
  for (const auto &block : body.blocks) {
    if (!block.parameters.empty() ||
        block.terminator.provenance.kind != MirTerminatorProvenanceKind::None)
      reject("requires canonical unoptimized control flow");
    if (block.activeFailure &&
        (std::any_of(block.instructions.begin(), block.instructions.end(),
                     [&](auto &i) {
                       return !plan.isMacro() ||
                              (i.kind != MirInstructionKind::Drop &&
                               i.kind != MirInstructionKind::Lifecycle &&
                               i.kind != MirInstructionKind::EndBorrow);
                     }) ||
         (block.terminator.kind != MirTerminatorKind::PropagateFailure &&
          (!plan.isMacro() ||
           (block.terminator.kind != MirTerminatorKind::ContinueFailure &&
            block.terminator.kind != MirTerminatorKind::Invoke &&
            block.terminator.kind !=
                MirTerminatorKind::TerminateCleanupFailure)))))
      reject("requires propagation-only failure edges");
    switch (block.terminator.kind) {
    case MirTerminatorKind::Return:
      break;
    case MirTerminatorKind::TerminateCleanupFailure:
      if (!block.activeFailure || !plan.isMacro())
        reject("requires an active cleanup failure");
      break;
    case MirTerminatorKind::Switch:
      if (!plan.isMacro())
        reject("unsupported switch");
      break;
    case MirTerminatorKind::Branch:
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Unreachable:
      break;
    default:
      reject("unsupported terminator");
    }
    for (const auto &op : block.instructions) {
      // A refused unstorable instruction emits only its failing edge.
      if (!plan.unstorable(op))
        admit(op, plan, body);
      if (op.intrinsic == IntrinsicKind::TextViewFromAddress ||
          op.intrinsic == IntrinsicKind::TextViewNarrow ||
          syntaxIntrinsic(op.intrinsic) ||
          intrinsicTerminalFailureOutcome(op.intrinsic))
        services.push_back(
            service(plan.frame(address), block.id,
                    static_cast<MirInstructionId>(services.size() + 1), op,
                    plan.unit()));
    }
  }
}
} // namespace
ConstantEvaluationFailure proceduralFailure(const MirInstruction &op,
                                            DefinedFailureCode code) {
  if (auto outcome = intrinsicBooleanFailureOutcome(op.intrinsic);
      outcome && outcome->code == code)
    return ConstantEvaluationFailure::Panicked;
  switch (code) {
  case DefinedFailureCode::AllocationFailure:
    if (op.kind != MirInstructionKind::AllocateObject &&
        op.intrinsic != IntrinsicKind::AllocateUniqueOwner)
      reject("unexpected allocation failure");
    return ConstantEvaluationFailure::ResourceLimit;
  case DefinedFailureCode::EmptyOwnerAccess:
    if (op.intrinsic != IntrinsicKind::UniqueOwnerBorrow &&
        op.intrinsic != IntrinsicKind::UniqueOwnerBorrowMut)
      reject("unexpected owner access");
    return ConstantEvaluationFailure::NonConstantReference;
  case DefinedFailureCode::IndexOutOfBounds:
    return op.intrinsic == IntrinsicKind::StorageBoundsCheck
               ? ConstantEvaluationFailure::Panicked
               : ConstantEvaluationFailure::InvalidOperands;
  case DefinedFailureCode::NegativeShiftCount:
    return ConstantEvaluationFailure::NegativeShiftCount;
  case DefinedFailureCode::ShiftCountOutOfRange:
    return ConstantEvaluationFailure::ShiftCountOutOfRange;
  case DefinedFailureCode::NumericConversionOutOfRange:
    return ConstantEvaluationFailure::ConversionOutOfRange;
  case DefinedFailureCode::IntegerOverflow:
    return ConstantEvaluationFailure::IntegerOverflow;
  case DefinedFailureCode::DivisionByZero:
    return ConstantEvaluationFailure::DivisionByZero;
  case DefinedFailureCode::ModuloByZero:
    return ConstantEvaluationFailure::ModuloByZero;
  default:
    reject("unsupported failure outcome");
  }
}

ProceduralLowering::ProceduralLowering(
    std::shared_ptr<const VerifiedMacroUnit> unit, HirFunctionInstanceId root)
    : ProceduralLowering(std::move(unit), root, false) {}
ProceduralLowering
ProceduralLowering::macro(std::shared_ptr<const VerifiedMacroUnit> unit) {
  return ProceduralLowering(unit, unit ? unit->entry() : 0, true);
}
std::string_view
ProceduralLowering::functionName(HirFunctionInstanceId id) const {
  return unit_->functionName(id);
}
ProceduralLowering::LayoutFact
ProceduralLowering::layout(const SemanticType &type) const {
  size_t index = 0;
  for (const auto &fact : unit().objectLayouts()) {
    ++index;
    if (fact.type == type && fact.object && fact.object->valid)
      return {*fact.object, fact.native ? index : 0};
  }
  reject("requires verified target layout");
}
size_t ProceduralLowering::fieldPosition(SymbolId symbol) const {
  for (const auto &instance : mir().classInstances())
    for (size_t i = 0; i < instance.declaredFields.size(); ++i)
      if (instance.declaredFields[i].symbol == symbol)
        return i;
  reject("missing procedural field");
}
size_t ProceduralLowering::fieldCount(SymbolId symbol) const {
  for (const auto &instance : mir().classInstances())
    for (const auto &field : instance.declaredFields)
      if (field.symbol == symbol)
        return instance.declaredFields.size();
  reject("missing procedural field");
}
bool ProceduralLowering::mayHoldCell(const SemanticType &type) const {
  if (cellTypes_.empty())
    return false;
  if (cellTypes_.contains(type.kind))
    return true;
  if (type.kind == SemanticType::Array && type.arguments.size() == 1)
    return mayHoldCell(type.arguments.front());
  // A payload enum holds what its variants' payloads hold.
  if (type.kind == SemanticType::Enum) {
    const auto *payload = mir().findPayloadEnum(type);
    return payload &&
           std::ranges::any_of(payload->variants, [&](const auto &variant) {
             return std::ranges::any_of(
                 variant.payloadTypes, [&](const SemanticType &field) {
                   return field.kind != SemanticType::Reference &&
                          mayHoldCell(field);
                 });
           });
  }
  if (type.kind != SemanticType::Class)
    return false;
  // An unknown record is treated as holding one, never as exempt.
  const auto *object = classRecord(type);
  if (!object)
    return true;
  return std::ranges::any_of(object->declaredFields, [&](const auto &field) {
    return field.type.kind != SemanticType::Reference &&
           mayHoldCell(field.type);
  });
}
std::set<HirBindingId>
ProceduralLowering::trackedLocals(const MirBody &body) const {
  std::set<HirBindingId> tracked;
  if (!isMacro())
    return tracked;
  std::map<HirBindingId, const SemanticType *> roots;
  for (const auto &place : body.places)
    if (place.root == MirPlaceRootKind::Binding && place.projections.empty())
      roots.try_emplace(place.binding, &place.type);
  auto borrowed = [&](const MirOperand &arg) {
    if (arg.kind != MirOperandKind::BorrowRead &&
        arg.kind != MirOperandKind::BorrowWrite)
      return;
    const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    if (!place || place->root != MirPlaceRootKind::Binding)
      return;
    const auto root = roots.find(place->binding);
    if (root == roots.end() || mayHoldCell(*root->second))
      tracked.insert(place->binding);
  };
  for (const auto &block : body.blocks)
    for (const auto &op : block.instructions) {
      if (op.operation == MirOperation::AddressOf &&
          !procedural::indexGuard(body, op))
        if (const auto *place = body.findPlace(op.operands.at(0).place);
            place && place->root == MirPlaceRootKind::Binding)
          tracked.insert(place->binding);
      if (op.receiver)
        borrowed(*op.receiver);
      for (const auto &arg : op.operands)
        borrowed(arg);
    }
  return tracked;
}
bool ProceduralLowering::byteValue(const SemanticType &type) const {
  using enum SemanticType::Kind;
  if (!isMacro() || localScalar(type) || !supportedType(type, *this))
    return false;
  if (type.kind == Enum) {
    const auto *payload = mir().findPayloadEnum(type);
    return !payload || !payload->traits.containsBorrowedState;
  }
  return type.kind == Float || type.kind == Double || type.kind == StringView ||
         type.kind == RawPointer;
}
uint64_t ProceduralLowering::elementKey(const SemanticType &type) const {
  if (localScalar(type))
    return type.kind;
  if (byteValue(type)) {
    auto it = std::ranges::find(byteTypes_, type);
    if (it == byteTypes_.end()) {
      if (byteTypes_.size() >= macro_abi::opaqueTag)
        throw std::logic_error("too many procedural byte-value types");
      byteTypes_.push_back(type);
      it = std::prev(byteTypes_.end());
    }
    const auto *payload =
        type.kind == SemanticType::Enum ? mir().findPayloadEnum(type) : nullptr;
    return macro_abi::recordTag | macro_abi::byteValueTag |
           uint64_t(it - byteTypes_.begin()) |
           (payload && payload->requiresActiveCleanup ? macro_abi::liveCleanup
                                                      : 0);
  }
  if (type.kind != SemanticType::Class || !isMacro() ||
      !supportedType(type, *this))
    return 0;
  auto *object = classRecord(type);
  if (!object || object->id >= macro_abi::opaqueTag)
    return 0;
  return macro_abi::recordTag | object->id |
         (object->requiresActiveCleanup ? macro_abi::liveCleanup : 0);
}
uint64_t ProceduralLowering::regionKey(const SemanticType &type) const {
  if (const auto key = elementKey(type))
    return key;
  if (!isMacro() || type == SemanticType::Void || storageType(type, *this))
    return 0;
  auto it = std::ranges::find(opaqueTypes_, type);
  if (it == opaqueTypes_.end()) {
    if (opaqueTypes_.size() >= macro_abi::opaqueTag)
      throw std::logic_error("too many procedural opaque element types");
    opaqueTypes_.push_back(type);
    it = std::prev(opaqueTypes_.end());
  }
  return macro_abi::opaqueTag | uint64_t(it - opaqueTypes_.begin());
}
bool ProceduralLowering::storageCall(const MirInstruction &op) const {
  if (op.kind != MirInstructionKind::Call || op.receiver || op.functionTarget ||
      (op.constructorTarget && op.intrinsic != IntrinsicKind::ObjectConstruct &&
       op.intrinsic != IntrinsicKind::ObjectConstructOwned) ||
      op.rawMemoryAccess || op.operands.size() != op.parameterTypes.size())
    return false;
  using enum IntrinsicKind;
  if (op.intrinsic == ConstantAllocate)
    return op.operands.size() == 2 &&
           op.operands[0].type == SemanticType::UInt64 &&
           op.operands[1].type == SemanticType::UInt64 &&
           op.info.type.kind == SemanticType::RawPointer &&
           op.info.type.arguments.size() == 1 &&
           op.info.type.arguments[0] == SemanticType::Void &&
           op.unsafeOperation == UnsafeOperationKind::None;
  if (op.operands.empty() ||
      op.operands.front().type.kind != SemanticType::RawPointer ||
      op.operands.front().type.arguments.size() != 1)
    return false;
  const auto &type = op.operands.front().type.arguments.at(0);
  if (op.intrinsic == ConstantRelease)
    return op.operands.size() == 1 && !op.result &&
           type == SemanticType::Void &&
           op.unsafeOperation == UnsafeOperationKind::None;
  // Main's constant text storage: the verifier's own operand contract.
  if (op.intrinsic == ConstantConstructText ||
      op.intrinsic == ConstantDestroyChars)
    return !op.result && mir_detail::constantCharacterStorage(mir(), op) &&
           op.unsafeOperation == UnsafeOperationKind::ObjectLifetime;
  const auto key = regionKey(type);
  if (!key)
    return false;
  // A region of an element constant execution never holds: its slots are
  // only ever vacant, so only operations that find a slot vacant, without
  // its contents, apply (ProceduralLowering::regionKey).
  if (macro_abi::opaqueElement(key))
    return op.unsafeOperation == UnsafeOperationKind::ObjectLifetime &&
           !op.result &&
           ((op.intrinsic == ObjectDestroy && op.operands.size() == 1) ||
            (op.intrinsic == ObjectRelocate && op.operands.size() == 2 &&
             op.operands[1].type == op.operands[0].type) ||
            (op.intrinsic == ObjectRelocateRange && op.operands.size() == 3 &&
             op.operands[1].type == op.operands[0].type &&
             op.operands[2].type == SemanticType::UInt64) ||
            (op.intrinsic == ObjectRelocateOwned &&
             mir_detail::objectRelocateOwned(mir(), op)));
  if (op.intrinsic == RawBorrow || op.intrinsic == RawBorrowMut ||
      op.intrinsic == ObjectBorrowOwned || op.intrinsic == ObjectBorrowOwnedMut)
    return op.result && op.operands.size() == 2 &&
           op.operands[1].kind == MirOperandKind::Loan &&
           op.info.type == type &&
           op.unsafeOperation == UnsafeOperationKind::RawDereference;
  if (op.intrinsic == ObjectTake)
    return mir_detail::objectTake(mir(), op);
  if (op.intrinsic == ObjectInitializeOwned)
    return mir_detail::objectInitializeOwned(mir(), op);
  if (op.intrinsic == ObjectRelocateOwned)
    return mir_detail::objectRelocateOwned(mir(), op);
  if (op.intrinsic == ObjectConstruct || op.intrinsic == ObjectConstructOwned) {
    const size_t start = op.intrinsic == ObjectConstruct ? 1 : 2;
    // A constructor runs natively in the placed slot. A reference
    // parameter would need the evaluator's origin checks; refuse it.
    if (op.constructorTarget) {
      auto *ctor = mir().findConstructorInstance(*op.constructorTarget);
      return mir_detail::objectConstruct(mir(), op) && ctor &&
             type.kind == SemanticType::Class &&
             ctor->parameterTypes.size() + start == op.operands.size() &&
             std::ranges::none_of(ctor->parameterTypes, [](const auto &p) {
               return p.kind == SemanticType::Reference;
             });
    }
    return mir_detail::objectConstruct(mir(), op) &&
           ((localScalar(type) && op.operands.size() == start) ||
            (op.operands.size() == start + 1 &&
             op.operands[start].type == type));
  }
  if (op.intrinsic == ObjectRelocate)
    return !op.result && op.operands.size() == 2 &&
           op.operands[1].type == op.operands[0].type &&
           op.unsafeOperation == UnsafeOperationKind::ObjectLifetime;
  if (op.intrinsic == ObjectRelocateRange)
    return !op.result && op.operands.size() == 3 &&
           op.operands[1].type == op.operands[0].type &&
           op.operands[2].type == SemanticType::UInt64 &&
           op.unsafeOperation == UnsafeOperationKind::ObjectLifetime;
  if (op.intrinsic == ObjectDestroy)
    return !op.result && op.operands.size() == 1 &&
           op.unsafeOperation == UnsafeOperationKind::ObjectLifetime &&
           (!op.elementCleanup || (op.elementCleanup->type == type &&
                                   ordinaryCleanup(*op.elementCleanup)));
  return false;
}
bool ProceduralLowering::localAccess(const MirInstruction &op) {
  // A read or a write (plain or compound) of a pointer's referent or of a
  // member below it. A member write rebuilds along the referent's
  // designator extended by the member's path (ProceduralWork::before).
  const bool assign = op.kind == MirInstructionKind::Assign &&
                      (op.operation == MirOperation::Assign ||
                       (op.operation >= MirOperation::AddAssign &&
                        op.operation <= MirOperation::ShiftRightAssign));
  return op.rawMemoryAccess &&
         (((op.unsafeOperation == UnsafeOperationKind::RawDereference ||
            op.unsafeOperation == UnsafeOperationKind::RawIndex ||
            op.unsafeOperation == UnsafeOperationKind::RawMember) &&
           (op.kind == MirInstructionKind::Load || assign)) ||
          // The replaced value of a whole object assigned through a pointer.
          op.kind == MirInstructionKind::CleanupBeforeAssign ||
          // A reference to a pointer's referent, or to a part of it.
          op.kind == MirInstructionKind::Borrow ||
          op.kind == MirInstructionKind::CallInput ||
          // A text view's length read through a pointer: the receiver is
          // read as a load of the referent is.
          (op.kind == MirInstructionKind::Call && op.receiver &&
           op.operands.empty() &&
           (op.intrinsic == IntrinsicKind::StringViewSize ||
            op.intrinsic == IntrinsicKind::StringViewEmpty)) ||
          // A payload enum's variant field read through a pointer.
          (op.kind == MirInstructionKind::Compute &&
           op.operation == MirOperation::PayloadExtract &&
           op.operands.size() == 1) ||
          // A method or operator called on the referent, or on a member of
          // it: the receiver is a borrow of the place, formed as a call
          // input's is (admission refuses one reached through an index).
          (op.kind == MirInstructionKind::Call && op.functionTarget &&
           op.receiver &&
           (op.receiver->kind == MirOperandKind::BorrowRead ||
            op.receiver->kind == MirOperandKind::BorrowWrite)) ||
          // A reference bound from such a loan locates its place again.
          (op.kind == MirInstructionKind::Initialize &&
           op.operands.size() == 1 &&
           op.operands.front().kind == MirOperandKind::Loan) ||
          // A member moved out through the pointer (std::move(p->u)): read
          // as a load is, then retired in the referent's object.
          (op.kind == MirInstructionKind::Move &&
           op.intrinsic == IntrinsicKind::Move));
}
bool ProceduralLowering::refusesConstruction(MirBodyAddress address) const {
  if (!isMacro() || address.kind != MirBodyKind::Constructor)
    return false;
  auto *ctor = mir().findConstructorInstance(address.owner);
  auto *owner = ctor ? mir().findClassInstance(ctor->owner) : nullptr;
  return ctor && owner &&
         !procedural::constructorSchedule(ctor, owner,
                                          [](auto, auto, const auto &) {});
}
const char *ProceduralLowering::refusesEntry(MirBodyAddress address) const {
  const auto *body = isMacro() ? findMirBody(mir(), address) : nullptr;
  if (!body)
    return nullptr;
  for (const auto &drop : body->dropObligations)
    if (!storageType(drop.dropType.type, *this))
      return procedural::unheldCleanup;
  for (const auto &loan : body->loans) {
    const auto *source = body->findPlace(loan.source);
    if (loan.lifecycleBound || !source ||
        !(evaluatorObserves(source->type, *this) ||
          (source->access == AccessMode::ReadOnly &&
           erasedObject(source->type))))
      return procedural::unheldLoan;
  }
  return nullptr;
}
bool ProceduralLowering::refusesPackBinding(MirBodyAddress address) const {
  const auto *body = isMacro() ? findMirBody(mir(), address) : nullptr;
  return body && std::ranges::any_of(body->places, [](const MirPlace &place) {
           return place.root == MirPlaceRootKind::Binding &&
                  place.projections.empty() &&
                  place.type.kind == SemanticType::TypePack &&
                  std::ranges::any_of(place.type.arguments, [](auto &element) {
                    return element.kind == SemanticType::Reference;
                  });
         });
}
bool ProceduralLowering::refusesAggregate(const MirInstruction &op) const {
  if (!isMacro() || op.operation != MirOperation::Aggregate ||
      op.info.type.kind != SemanticType::Array ||
      op.info.type.arguments.size() != 1 || op.operands.empty() ||
      unstorable(op))
    return false;
  const auto &element = op.info.type.arguments.front();
  if (element.kind == SemanticType::UniqueOwner || isHandle(element))
    return true;
  if (element.kind != SemanticType::RawPointer)
    return false;
  // Only a nullptr_t value is the evaluator's null constant; a pointer
  // value, null or not, is request-local (pointerValue).
  return std::ranges::any_of(op.operands, [&](const MirOperand &value) {
    return element.pointerAccess != AccessMode::ReadOnly ||
           value.type != SemanticType::NullPtr;
  });
}
std::optional<ConstantEvaluationFailure>
ProceduralLowering::refusal(const MirInstruction &op) const {
  // The evaluator allocates an owned class object only by running its
  // constructor in place (objectAllocation with a constructor target); an
  // object allocation without one, or any other owner allocation of a
  // class or with more than one value, is outside its profile.
  if (isMacro() && op.kind == MirInstructionKind::Call && !op.receiver &&
      !op.functionTarget &&
      op.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
      (op.objectAllocation
           ? !op.constructorTarget
           : (op.info.type.kind != SemanticType::UniqueOwner ||
              op.info.type.arguments.size() != 1 || op.operands.size() > 1 ||
              op.info.type.arguments.front().kind == SemanticType::Class)))
    return ConstantEvaluationFailure::UnsupportedExpression;
  // The evaluator makes a default value of every type but a class, whose
  // constructor it runs only when called: an array of them fails.
  if (isMacro() &&
      op.intrinsic == IntrinsicKind::DefaultTypeParameterConstruction) {
    const auto *element = &op.info.type;
    while (element->kind == SemanticType::Array && element->arrayLength)
      element = &element->arguments.front();
    if (element->kind == SemanticType::Class)
      return ConstantEvaluationFailure::UnsupportedType;
  }
  // The evaluator constructs only through a selected constructor with no
  // receiver; any other construction fails where it is reached.
  if (isMacro() && op.kind == MirInstructionKind::Construct &&
      (!op.constructorTarget || op.receiver))
    return ConstantEvaluationFailure::UnsupportedExpression;
  if (unstorable(op) || refusesAggregate(op))
    return ConstantEvaluationFailure::UnsupportedType;
  // The evaluator checks a call's types and arguments before it finds the
  // callee cannot run during compilation.
  if (refusesCall(op))
    return ConstantEvaluationFailure::RuntimeOnlyCall;
  return std::nullopt;
}
std::optional<ConstantEvaluationFailure>
ProceduralLowering::refusesTerminator(const MirBody &body,
                                      const MirBlock &block) const {
  if (!isMacro())
    return std::nullopt;
  std::optional<ConstantEvaluationFailure> failure;
  const auto check = [&](const MirOperand &arg) {
    const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    if (failure || !place)
      return;
    const auto &observed = place->type.kind == SemanticType::Reference &&
                                   place->type.arguments.size() == 1
                               ? place->type.arguments.front()
                               : place->type;
    if (!evaluatorObserves(place->type, *this) && !erasedObject(observed))
      failure = ConstantEvaluationFailure::UnsupportedType;
  };
  const auto &end = block.terminator;
  if (end.value)
    check(*end.value);
  for (const auto &arg : end.targetArguments)
    check(arg);
  for (const auto &arg : end.elseArguments)
    check(arg);
  return failure;
}
// The evaluator checks the type of each instruction it executes right after
// the instruction's own step, before its operands, and fails with
// UnsupportedType where it cannot hold a value of that type
// (mir_constant_evaluator.cpp, operation). Borrow markers with a loan,
// lifecycle markers, terminal failures, object allocation, drops and
// addresses are handled before that check; a cleanup before assignment
// checks its replacement's type instead.
bool ProceduralLowering::refusesType(const MirInstruction &op) const {
  if (!isMacro())
    return false;
  switch (op.kind) {
  case MirInstructionKind::EndBorrow:
  case MirInstructionKind::ActivateBorrow:
    if (op.loan)
      return false;
    break;
  case MirInstructionKind::Lifecycle:
  case MirInstructionKind::ParkRangeCursor:
  case MirInstructionKind::RestoreRangeCursor:
  case MirInstructionKind::AllocateObject:
  case MirInstructionKind::Drop:
    return false;
  case MirInstructionKind::CleanupBeforeAssign:
    return !op.destination || !op.replacementCleanup ||
           !storageType(op.replacementCleanup->type, *this);
  default:
    break;
  }
  if (op.kind == MirInstructionKind::Call &&
      intrinsicTerminalFailureOutcome(op.intrinsic))
    return false;
  // An address (a raw one, an index guard, or a reference) first locates its
  // place, and the evaluator refuses a place it cannot hold there, before
  // any charge (locate's supportedPlace).
  if (op.kind == MirInstructionKind::Compute &&
      op.operation == MirOperation::AddressOf && op.result &&
      op.operands.size() == 1 &&
      op.operands.front().kind == MirOperandKind::Address) {
    const auto &place = op.operands.front().type;
    return !evaluatorObserves(place, *this) && !erasedObject(place);
  }
  return !evaluatorObserves(op.info.type, *this) &&
         !(op.info.category == ValueCategory::Place &&
           op.info.access == AccessMode::ReadOnly &&
           erasedObject(op.info.type)) &&
         !(op.kind == MirInstructionKind::Call &&
           op.info.type == SemanticType::Void);
}
// An instruction the evaluator refuses by its type (refusesType), or one
// that is never reached because it needs a value or a filled local of a type
// the evaluator cannot hold: only a refused instruction could produce that
// value or fill that local, and the evaluator stops there. (A place of such
// a type reached through a raw pointer needs no such instruction; admission
// refuses the unit if anything that runs uses one.)
bool ProceduralLowering::unstorable(const MirInstruction &op) const {
  if (refusesType(op))
    return true;
  if (!isMacro() || op.kind == MirInstructionKind::EndBorrow ||
      op.kind == MirInstructionKind::ActivateBorrow ||
      op.kind == MirInstructionKind::Lifecycle ||
      op.kind == MirInstructionKind::ParkRangeCursor ||
      op.kind == MirInstructionKind::RestoreRangeCursor)
    return false;
  // A read-only erased object is reached through its reference, and the
  // evaluator holds it as one (refusesType), so it is never a reason here.
  const auto held = [&](const SemanticType &type) {
    const auto &observed =
        type.kind == SemanticType::Reference && type.arguments.size() == 1
            ? type.arguments.front()
            : type;
    return type == SemanticType::Void || evaluatorObserves(type, *this) ||
           erasedObject(observed);
  };
  const auto operand = [&](const MirOperand &arg) { return !held(arg.type); };
  return std::ranges::any_of(op.operands, operand) ||
         (op.receiver && operand(*op.receiver)) ||
         !std::ranges::all_of(op.parameterTypes, held);
}
bool ProceduralLowering::refusesCall(const MirInstruction &op) const {
  if (!isMacro() || !op.functionTarget || op.kind != MirInstructionKind::Call ||
      op.intrinsic != IntrinsicKind::None ||
      op.dispatch != CallDispatch::Static)
    return false;
  auto *fn = mir().findFunctionInstance(*op.functionTarget);
  return fn && procedural::runtimeOnly(*fn, true);
}
namespace {
std::pair<unsigned, std::uint64_t> typeBucket(const SemanticType &type) {
  const auto id = type.kind == SemanticType::Class ? std::uint64_t(type.classId)
                  : type.kind == SemanticType::Enum ? std::uint64_t(type.enumId)
                                                    : 0;
  return {unsigned(type.kind), id};
}
} // namespace
const MirClassInstance *
ProceduralLowering::classRecord(const SemanticType &type) const {
  if (type.kind != SemanticType::Class)
    return nullptr;
  const auto &instances = mir().classInstances();
  if (!classIndexed_) {
    for (size_t i = 0; i < instances.size(); ++i)
      classIndex_.emplace(std::uint64_t(instances[i].type.classId), i);
    classIndexed_ = true;
  }
  // Equal types have equal class ids; a multimap keeps program order
  // among equal keys, so the first match is record()'s.
  auto [first, last] = classIndex_.equal_range(std::uint64_t(type.classId));
  for (auto it = first; it != last; ++it)
    if (instances[it->second].type == type)
      return &instances[it->second];
  return nullptr;
}
std::optional<bool> ProceduralLowering::knownFact(const SemanticType &type,
                                                  TypeFact fact) const {
  auto found = knownTypes_.find(typeBucket(type));
  if (found != knownTypes_.end())
    for (const auto &known : found->second)
      if (known.type == type) {
        const auto value = known.facts[static_cast<size_t>(fact)];
        if (value >= 0)
          return value != 0;
        return std::nullopt;
      }
  return std::nullopt;
}
void ProceduralLowering::noteFact(const SemanticType &type, TypeFact fact,
                                  bool value) const {
  auto &bucket = knownTypes_[typeBucket(type)];
  auto known = std::ranges::find_if(
      bucket, [&](const KnownType &k) { return k.type == type; });
  if (known == bucket.end())
    known = bucket.insert(bucket.end(), KnownType{type});
  known->facts[static_cast<size_t>(fact)] = value ? 1 : 0;
}
bool ProceduralLowering::erasedObject(const SemanticType &type) const {
  auto *item = isMacro() ? classRecord(type) : nullptr;
  return item &&
         item->compilerCapability == CompilerCapabilityTypeKind::ErasedObject;
}
static const SemanticType &referent(const MirInstruction &op) {
  return op.intrinsic == IntrinsicKind::EraseReference
             ? op.parameterTypes.at(0).arguments.at(0)
             : op.info.type;
}
size_t ProceduralLowering::referentTag(const MirInstruction &op) const {
  auto found = std::ranges::find(referents_, referent(op));
  if (found == referents_.end())
    reject("missing erased referent");
  return 1 + size_t(found - referents_.begin());
}
bool ProceduralLowering::isHandle(const SemanticType &t) const {
  const auto &types = unit_->syntaxTypes();
  return macro_ && t.kind == SemanticType::Class &&
         std::find(types.begin(), types.end(), t) != types.end();
}
ProceduralLowering::ProceduralLowering(
    std::shared_ptr<const VerifiedMacroUnit> unit, HirFunctionInstanceId root,
    bool macro)
    : macro_(macro), unit_(std::move(unit)), root_(root) {
  if (!unit_ || !root ||
      (!macro && (root == unit_->entry() || !reachable(*unit_, root))))
    reject("expected a reachable macro helper");
  const auto *entry = mir().findFunctionInstance(root);
  if (macro) {
    if (!entry ||
        (unit_->grammar() != SyntaxCategory::Tokens &&
         unit_->grammar() != SyntaxCategory::Source) ||
        entry->parameterTypes.size() != 1 ||
        entry->parameterTypes.front() !=
            unit_->syntaxTypes()[static_cast<size_t>(unit_->grammar())] ||
        entry->returnType != unit_->syntaxTypes()[1])
      reject("requires expr(tokens) or expr(source)");
  } else if (!entry || entry->parameterTypes.size() != 1 ||
             entry->parameterTypes.front() != SemanticType::Int32 ||
             entry->returnType != SemanticType::Int32)
    reject("private entry requires int(int)");
  if (macro) {
    for (auto &instance : mir().classInstances())
      for (auto &field : instance.declaredFields)
        if (field.type.kind == SemanticType::Reference)
          referenceFields_.insert(field.symbol);
    for (auto &instance : mir().classInstances())
      for (auto &field : instance.declaredFields)
        if (field.type.kind != SemanticType::Reference &&
            referenceField(field.symbol))
          reject("ambiguous stored reference");
  }
  // Discover each verified body once, including back edges. Only the
  // scalar helper ABI requires a finite static bound on the call graph.
  const size_t count = mir().functionInstances().size() +
                       mir().constructorInstances().size() +
                       mir().destructorInstances().size() + 1;
  std::vector<bool> seen(count);
  std::vector<std::vector<uint32_t>> edges(macro ? 0 : count);
  std::vector<MirBodyAddress> pending{{MirBodyKind::Function, root}};
  while (!pending.empty()) {
    auto address = pending.back();
    pending.pop_back();
    auto id = frame(address);
    if (seen.at(id))
      continue;
    seen[id] = true;
    admit(address, *this, macro && root == id, services_);
    if (macro)
      for (auto &place : findMirBody(mir(), address)->places) {
        if (place.type.kind == SemanticType::Array)
          maxRebuildWidth =
              std::max<size_t>(maxRebuildWidth, place.type.arrayLength);
        for (auto &part : place.projections)
          if (part.kind == MirProjectionKind::Field)
            maxRebuildWidth = std::max(maxRebuildWidth, fieldCount(part.field));
      }
    // A borrowed payload's path node is as wide as its variant's payload.
    if (macro)
      for (auto &block : findMirBody(mir(), address)->blocks)
        for (auto &row : block.instructions)
          if (row.operation == MirOperation::PayloadExtract &&
              row.payloadExtractionKind == PayloadExtractionKind::BorrowValue &&
              row.enumVariant)
            if (const auto *payload =
                    mir().findPayloadEnum(mirInstructionEnumType(row)))
              maxRebuildWidth = std::max(
                  maxRebuildWidth,
                  payload->variants.at(*row.enumVariant).payloadTypes.size());
    // A destructor run by a cleanup may write through its receiver, which
    // rebuilds the cleanup's path: each node as wide as the recipe selects.
    if (macro)
      for (auto &block : findMirBody(mir(), address)->blocks)
        for (auto &row : block.instructions)
          if (const auto *recipe = cleanup(address, row))
            maxRebuildWidth = std::max(
                maxRebuildWidth, procedural::widestCleanupNode(mir(), *recipe));
    bodies_.push_back(address);
    auto enqueue = [&](MirBodyAddress target) {
      pending.push_back(target);
      if (!macro)
        edges[id].push_back(frame(target));
    };
    auto first = pending.size();
    for (const auto &drop : findMirBody(mir(), address)->dropObligations)
      if (drop.dropType.requiresActiveCleanup)
        for (auto target : mirDropDestructorTargets(drop.dropType))
          enqueue({MirBodyKind::Destructor, target});
    const auto tracked = macro ? trackedLocals(*findMirBody(mir(), address))
                               : std::set<HirBindingId>{};
    for (const auto &block : findMirBody(mir(), address)->blocks)
      for (const auto &op : block.instructions) {
        if (op.intrinsic == IntrinsicKind::AllocateUniqueOwner)
          owners_ = true;
        if (op.operation == MirOperation::PayloadExtract &&
            op.payloadExtractionKind == PayloadExtractionKind::BorrowValue)
          payloadBorrows_ = true;
        // Forming the address of a part of a pointer's referent depends on
        // the variants its path selects as well (Storage::ArrayElement): a
        // pointer outlives the borrow it was formed from, so the enum can be
        // replaced by a plain assignment before the address is formed.
        if (op.rawMemoryAccess ||
            (op.operation == MirOperation::AddressOf &&
             op.operands.size() == 1 && op.operands.front().place &&
             procedural::derivedAddress(
                 *findMirBody(mir(), address)
                      ->findPlace(op.operands.front().place))))
          rawAccess_ = true;
        if (macro)
          for (const auto &arg : op.operands) {
            const auto *place =
                arg.kind == MirOperandKind::Move && arg.place
                    ? findMirBody(mir(), address)->findPlace(arg.place)
                    : nullptr;
            if (!place)
              continue;
            auto *moved = place->root == MirPlaceRootKind::This &&
                                  place->projections.empty() &&
                                  place->type.kind == SemanticType::Class
                              ? &movedWhole_
                              : nullptr;
            // A field of the receiver moved out stays retired for the
            // receiver's owner, whichever frame later cleans it up.
            if (place->root == MirPlaceRootKind::This &&
                !place->projections.empty() &&
                std::ranges::all_of(place->projections, [](const auto &part) {
                  return part.kind == MirProjectionKind::Field;
                }))
              moved = &movedFields_;
            // So does a member moved out of a heap object, in the object's
            // allocation, however its later cleanup reaches it.
            if (procedural::heapMember(*findMirBody(mir(), address), *place) ||
                procedural::rawMember(*place))
              moved = &movedFields_;
            // So does a field moved out of a local whose address is taken:
            // a pointer write may replace it, and the replaced value's
            // cleanup, reached through the pointer, is charged and skipped.
            if (place->root == MirPlaceRootKind::Binding &&
                !place->projections.empty() &&
                std::ranges::all_of(place->projections,
                                    [](const auto &part) {
                                      return part.kind ==
                                             MirProjectionKind::Field;
                                    }) &&
                tracked.contains(place->binding))
              moved = &movedFields_;
            if (procedural::elementPart(*place))
              moved = &movedElements_;
            if (moved && std::ranges::find(*moved, place->type) == moved->end())
              moved->push_back(place->type);
            // A member of a moved field is retired with it: its own cleanup
            // (a pointer write replacing it) is charged and skipped too.
            if (moved == &movedFields_) {
              const auto members = [&](auto &self, const SemanticType &type,
                                       size_t depth) -> void {
                const auto *item = type.kind == SemanticType::Class
                                       ? classRecord(type)
                                       : nullptr;
                if (!item || depth > 16)
                  return;
                for (const auto &field : item->declaredFields)
                  if (field.type.kind != SemanticType::Reference &&
                      std::ranges::find(movedFields_, field.type) ==
                          movedFields_.end()) {
                    movedFields_.push_back(field.type);
                    self(self, field.type, depth + 1);
                  }
              };
              members(members, place->type, 0);
            }
          }
        if ((op.intrinsic == IntrinsicKind::EraseReference ||
             op.intrinsic == IntrinsicKind::RestoreReference) &&
            std::ranges::find(referents_, referent(op)) == referents_.end())
          referents_.push_back(referent(op));
        // A refused unstorable instruction never runs what it names.
        if (macro && unstorable(op))
          continue;
        // An opaque element's slot is never filled: no cleanup runs.
        if (op.elementCleanup && op.elementCleanup->requiresActiveCleanup &&
            !(op.intrinsic == IntrinsicKind::ObjectDestroy &&
              op.operands.size() == 1 &&
              op.operands[0].type.kind == SemanticType::RawPointer &&
              op.operands[0].type.arguments.size() == 1 &&
              macro_abi::opaqueElement(
                  regionKey(op.operands[0].type.arguments[0]))))
          for (auto target : mirDropDestructorTargets(*op.elementCleanup))
            enqueue({MirBodyKind::Destructor, target});
        if (op.replacementCleanup)
          for (auto target : mirDropDestructorTargets(*op.replacementCleanup))
            enqueue({MirBodyKind::Destructor, target});
        if (op.functionTarget && !refusesCall(op))
          enqueue({MirBodyKind::Function, *op.functionTarget});
        if (op.constructorTarget)
          enqueue({MirBodyKind::Constructor, *op.constructorTarget});
      }
    std::reverse(pending.begin() + first, pending.end());
  }
  if (!macro) {
    std::vector<unsigned> heights(count);
    const auto height = [&](auto &&self, uint32_t id,
                            unsigned depth) -> unsigned {
      if (depth >= macro_abi::maxFrames)
        reject("incomplete or too deep call graph");
      if (heights[id] > macro_abi::maxFrames)
        reject("recursive helper dependency");
      if (heights[id])
        return heights[id];
      heights[id] = macro_abi::maxFrames + 1;
      unsigned longest = 1;
      for (auto target : edges[id])
        longest = std::max(longest, 1 + self(self, target, depth + 1));
      if (longest > macro_abi::maxFrames)
        reject("too deep call graph");
      return heights[id] = longest;
    };
    height(height, root, 0);
  }
  // A constant another constant addresses is native storage too.
  for (auto address : bodies_)
    for (const auto &place : findMirBody(mir(), address)->places)
      if (macro && place.root == MirPlaceRootKind::Symbol)
        for (auto addressed :
             procedural::addressedConstants(mir(), place.symbol))
          storage_.try_emplace(addressed, storage_.size());
  for (auto address : bodies_) {
    const auto &body = *findMirBody(mir(), address);
    for (const auto &place : body.places)
      if (place.root == MirPlaceRootKind::Symbol) {
        storage_.try_emplace(place.symbol, storage_.size());
        if (macro && !addressHolders_.contains(place.symbol)) {
          addressHolders_[place.symbol] =
              procedural::addressHolders(mir(), place.symbol);
          for (auto holder : addressHolders_[place.symbol])
            fills_.try_emplace(holder, fills_.size());
        }
      }
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions) {
        arguments_ = std::max(arguments_, op.operands.size());
        if (macro && op.operation == MirOperation::AddressOf &&
            !procedural::indexGuard(body, op))
          cellTypes_.insert(
              body.findPlace(op.operands.front().place)->type.kind);
      }
  }
  // The types of the parts of a holder's value whose reads charge: each
  // read of one asks the host what it charges (Storage::ChargeRead).
  auto costs = [&](auto &self, const ConstantValue &value,
                   const SemanticType &type) -> void {
    if (!procedural::importCost(value))
      return;
    if (std::ranges::find(costTypes_, type) == costTypes_.end())
      costTypes_.push_back(type);
    const auto &node = *std::get<ConstantAggregateValue>(value).value;
    if (node.kind == ConstantAggregateKind::Array &&
        type.kind == SemanticType::Array && type.arguments.size() == 1)
      for (const auto &element : node.elements)
        self(self, element, type.arguments.front());
    if (node.kind == ConstantAggregateKind::Object)
      if (const auto *owner = classRecord(type))
        for (const auto &field : node.fields)
          if (auto declared = std::ranges::find_if(
                  owner->declaredFields,
                  [&](auto &item) { return item.symbol == field.symbol; });
              declared != owner->declaredFields.end())
            self(self, field.value, declared->type);
    if (node.kind == ConstantAggregateKind::PayloadEnum)
      if (const auto *payload = mir().findPayloadEnum(type);
          payload && node.variant < payload->variants.size())
        for (size_t i = 0;
             i < node.elements.size() &&
             i < payload->variants[node.variant].payloadTypes.size();
             ++i)
          self(self, node.elements[i],
               payload->variants[node.variant].payloadTypes[i]);
  };
  for (const auto &[holder, index] : fills_)
    costs(costs, *procedural::dataConstant(mir(), holder),
          findMirConstantStorage(mir(), holder)->type);
  std::set<std::string> seenLiterals;
  for (auto address : bodies_)
    for (const auto &block : findMirBody(mir(), address)->blocks)
      for (const auto &op : block.instructions)
        if (op.literal)
          if (auto *text = std::get_if<std::string>(&*op.literal);
              text && seenLiterals.insert(*text).second)
            literals_.push_back(*text);
}
// The parent admits cost failures only where the verified body can incur
// that kind of work. The active case and loan length are runtime facts.
ProceduralLowering::Work
ProceduralLowering::work(MirBodyAddress id, MirBlockId block,
                         const MirInstruction *op) const {
  Work result;
  if (!isMacro())
    return result;
  auto &body = *findMirBody(mir(), id);
  // A constructor charges each field store as the fields it already holds
  // plus one. Its entry publications run first, the k-th charging k; a
  // later store can hold no more than those and the initializers before it,
  // nor more than the class declares.
  const MirClassInstance *owner = nullptr;
  size_t published = 0;
  if (id.kind == MirBodyKind::Constructor) {
    owner =
        mir().findClassInstance(mir().findConstructorInstance(id.owner)->owner);
    for (const auto &loan : body.loans)
      if (loan.entry && loan.kind == MirLoanKind::Stored && loan.storedField)
        if (auto field = std::ranges::find_if(
                owner->declaredFields,
                [&](auto &item) { return item.symbol == loan.storedField; });
            field != owner->declaredFields.end() &&
            field->type.kind == SemanticType::Reference)
          ++published;
  }
  auto input = [&](const MirOperand &arg) {
    auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
    if (arg.kind == MirOperandKind::Loan || arg.kind == MirOperandKind::Value ||
        (place && (place->root == MirPlaceRootKind::This ||
                   place->root == MirPlaceRootKind::Loan ||
                   place->root == MirPlaceRootKind::Value ||
                   place->type.kind == SemanticType::Reference ||
                   !place->projections.empty())))
      result.path = true;
    if (result.path || (place && place->root == MirPlaceRootKind::Symbol))
      result.value = true;
  };
  if (!op) {
    if (block == body.entry)
      for (auto &place : body.places)
        if (place.type.kind == SemanticType::TypePack &&
            place.projections.empty())
          result.bulk = std::max(result.bulk, place.type.arguments.size());
    if (block == body.entry &&
        std::ranges::any_of(body.loans, [](auto &loan) { return loan.entry; }))
      result.value = result.path = true;
    if (block == body.entry)
      result.bulk = std::max(result.bulk, published);
    auto &term = body.findBlock(block)->terminator;
    if (term.value)
      input(*term.value);
    if (term.kind == MirTerminatorKind::Return &&
        id.kind == MirBodyKind::Constructor)
      result.value = true;
    return result;
  }
  if (cleanup(id, *op) || localAccess(*op) || storageCall(*op) ||
      op->kind == MirInstructionKind::AllocateObject ||
      op->intrinsic == IntrinsicKind::AllocateUniqueOwner)
    result.value = true;
  if (op->kind == MirInstructionKind::CleanupBeforeAssign ||
      op->kind == MirInstructionKind::Assign)
    result.value = result.path = true;
  for (auto &arg : op->operands)
    input(arg);
  if (op->receiver)
    input(*op->receiver);
  // A passive drop locates its obligation's place and retires its
  // destination's path.
  if (op->kind == MirInstructionKind::Drop && !cleanup(id, *op)) {
    for (const auto &event : op->lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop && event.source)
        if (auto *obligation = body.findDropObligation(event.source);
            obligation &&
            !body.findPlace(obligation->place)->projections.empty()) {
          MirOperand held{};
          held.place = obligation->place;
          input(held);
        }
    if (op->destination &&
        !body.findPlace(*op->destination)->projections.empty()) {
      MirOperand dest{};
      dest.place = *op->destination;
      input(dest);
    }
  }
  if (op->kind == MirInstructionKind::Borrow && op->loan &&
      id.kind == MirBodyKind::Constructor) {
    auto *loan = body.findLoan(*op->loan);
    if (loan && loan->kind == MirLoanKind::Stored && loan->storedField) {
      result.value = true;
      result.bulk = fieldCount(loan->storedField);
    }
  }
  if (op->operation == MirOperation::Aggregate ||
      op->intrinsic == IntrinsicKind::DefaultTypeParameterConstruction) {
    for (auto *t = &op->info.type; t->kind == SemanticType::Array;
         t = &t->arguments.front())
      result.bulk = std::max<size_t>(result.bulk, t->arrayLength);
    result.value = true;
  }
  if (op->operation == MirOperation::PayloadConstruct ||
      op->operation == MirOperation::PayloadExtract)
    result.value = true;
  if (id.kind == MirBodyKind::Constructor &&
      op->kind == MirInstructionKind::Initialize &&
      op->constructorInitializer && op->destination &&
      body.findPlace(*op->destination)->root == MirPlaceRootKind::This) {
    result.value = true;
    result.bulk = std::min(published + op->constructorInitializer,
                           owner->declaredFields.size());
  }
  return result;
}
bool ProceduralLowering::endsWithCleanup(const SemanticType &type) const {
  if (type.kind == SemanticType::Array)
    return endsWithCleanup(type.arguments.at(0));
  if (type.kind == SemanticType::UniqueOwner)
    return true;
  if (const auto *payload = mir().findPayloadEnum(type))
    return payload->requiresActiveCleanup;
  const auto *item =
      type.kind == SemanticType::Class ? classRecord(type) : nullptr;
  return item && item->requiresActiveCleanup;
}
const MirDropType *ProceduralLowering::cleanup(MirBodyAddress address,
                                               const MirInstruction &op) const {
  // An opaque element's slot is never filled, so its cleanup never runs.
  if (isMacro() && op.intrinsic == IntrinsicKind::ObjectDestroy &&
      op.elementCleanup && op.operands.size() == 1 &&
      op.operands[0].type.kind == SemanticType::RawPointer &&
      op.operands[0].type.arguments.size() == 1 &&
      !macro_abi::opaqueElement(regionKey(op.operands[0].type.arguments[0])))
    return &*op.elementCleanup;
  if (isMacro() && op.kind == MirInstructionKind::CleanupBeforeAssign &&
      op.replacementCleanup)
    return &*op.replacementCleanup;
  if (isMacro() && op.kind == MirInstructionKind::Drop)
    for (const auto &event : op.lifecycle)
      if (event.kind == MirLifecycleEventKind::Drop && event.source) {
        auto *drop =
            findMirBody(mir(), address)->findDropObligation(event.source);
        if (drop && drop->dropType.requiresActiveCleanup)
          return &drop->dropType;
      }
  return nullptr;
}
uint32_t ProceduralLowering::frame(MirBodyAddress body) const {
  const auto n = mir().functionInstances().size();
  const auto c = mir().constructorInstances().size();
  if (!body.owner || n > UINT32_MAX || c > UINT32_MAX - n ||
      mir().destructorInstances().size() > UINT32_MAX - n - c)
    reject("invalid frame");
  if (body.kind == MirBodyKind::Function && body.owner <= n)
    return body.owner;
  if (isMacro() && body.kind == MirBodyKind::Constructor &&
      body.owner <= mir().constructorInstances().size())
    return n + body.owner;
  if (isMacro() && body.kind == MirBodyKind::Destructor &&
      body.owner <= mir().destructorInstances().size())
    return n + c + body.owner;
  reject("unavailable frame");
}
MirBodyAddress ProceduralLowering::address(uint64_t id) const {
  const auto n = mir().functionInstances().size();
  auto body = id <= n ? MirBodyAddress{MirBodyKind::Function, size_t(id)}
              : id - n <= mir().constructorInstances().size()
                  ? MirBodyAddress{MirBodyKind::Constructor, size_t(id - n)}
                  : MirBodyAddress{
                        MirBodyKind::Destructor,
                        size_t(id - n - mir().constructorInstances().size())};
  if (frame(body) != id || std::ranges::find(bodies_, body) == bodies_.end())
    reject("frame outside procedural profile");
  return body;
}
const ProceduralLowering::ServiceSite &
ProceduralLowering::serviceSite(HirFunctionInstanceId owner,
                                MirInstructionId op) const {
  auto it = std::find_if(services_.begin(), services_.end(), [&](auto &site) {
    return site.owner == owner && site.instruction == op;
  });
  if (it == services_.end())
    reject("missing service site");
  return *it;
}
size_t ProceduralLowering::retainedBytes() const {
  // As with the staging budget, charge container capacity. Count tree nodes
  // with links and padding. Type arguments can share storage across tables.
  const auto vector = [](const auto &v) { return v.capacity() * sizeof(v[0]); };
  const auto tree = [](const auto &t) {
    return t.size() * (sizeof(*t.begin()) + 4 * sizeof(void *));
  };
  size_t bytes = sizeof(*this) + tree(knownTypes_) + tree(classIndex_) +
                 tree(storage_) + tree(addressHolders_) + tree(fills_) +
                 tree(referenceFields_) + tree(cellTypes_) + vector(services_) +
                 vector(literals_) + vector(bodies_);
  for (const auto &[_, holders] : addressHolders_)
    bytes += vector(holders);
  for (const auto &literal : literals_)
    bytes += literal.capacity();
  const auto arguments = [&](const SemanticType &t) {
    return vector(t.arguments.items()) + vector(t.valueArguments);
  };
  for (const auto &[_, facts] : knownTypes_) {
    bytes += vector(facts);
    for (const auto &fact : facts)
      bytes += arguments(fact.type);
  }
  const std::vector<SemanticType> *tables[] = {
      &costTypes_,   &referents_,     &movedWhole_, &byteTypes_,
      &opaqueTypes_, &movedElements_, &movedFields_};
  for (const auto *types : tables) {
    bytes += vector(*types);
    for (const auto &type : *types)
      bytes += arguments(type);
  }
  return bytes;
}

const MirProgram &ProceduralLowering::mir() const { return unit_->program(); }
const TargetInfo &ProceduralLowering::host() const {
  return unit_->hostTarget();
}
std::string ProceduralLowering::symbol() const {
  return (macro_ ? "gti_macro_syntax_v" : "gti_macro_v") +
         std::to_string(macro_ ? macro_abi::syntaxVersion
                               : macro_abi::version) +
         "_" + unit_->producerIdentity() + "_" + std::to_string(root_);
}
} // namespace lang
