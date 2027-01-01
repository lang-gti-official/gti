#include "mir_text_contracts.h"
#include "mir_body_answers.h"
#include "mir_carrier_flow.h"

#include "mir_verification_queries.h"

#include <algorithm>
#include <charconv>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace lang::mir_detail {
// Internal until the remaining text-contract members are pruned.
bool isOwnerlessTextStorageProjection(const MirProgram &program,
                                      const MirBody &body,
                                      const MirPlace &place,
                                      const MirCarrierFlow *flow = nullptr);
namespace {
bool textType(const SemanticType &type) {
  return type.kind == SemanticType::StringView ||
         type.kind == SemanticType::CString;
}

// An inline array stores view objects without owning their external text.
// Keep this distinct from scalar text operations and raw-pointer storage.
bool inlineTextType(const SemanticType &type) {
  const SemanticType *element = &type;
  while (element->kind == SemanticType::Array && element->arguments.size() == 1)
    element = &element->arguments.front();
  return textType(*element);
}

// A field of `record` written `std::string_view<static>` (L-OWN-02): every
// write into it is a checked ownerless text write, so it holds no owner
// dependency.
bool staticTextField(const MirClassInstance &record, SymbolId field) {
  return field != 0 &&
         std::any_of(record.declaredFields.begin(), record.declaredFields.end(),
                     [&](const MirClassFieldInfo &entry) {
                       return entry.symbol == field && entry.staticText;
                     });
}

// The same for a payload of a payload enum.
bool staticTextPayload(const MirPayloadEnum &enumeration, SymbolId payload) {
  for (const auto &variant : enumeration.variants)
    for (std::size_t index = 0; index < variant.payloadSymbols.size(); ++index)
      if (variant.payloadSymbols[index] == payload)
        return variant.staticTextPayload(index);
  return false;
}

// Follow the finite graph of represented field and payload types. A cycle
// alone adds no storage; another branch can still lead to text or an unknown
// layout. Owning bytes alone never retain the input view. With `references`,
// a reference inside the type counts as text does.
bool mayStoreText(const MirProgram &program, const SemanticType &root,
                  bool references = false) {
  std::vector<const SemanticType *> pending{&root};
  std::set<const SemanticType *> visited;
  while (!pending.empty()) {
    const auto *type = pending.back();
    pending.pop_back();
    if (!visited.insert(type).second)
      continue;
    if (textType(*type) ||
        (references && type != &root &&
         type->kind == SemanticType::Reference) ||
        type->kind == SemanticType::Unknown ||
        type->kind == SemanticType::TypeParameter ||
        type->kind == SemanticType::TypePack ||
        type->kind == SemanticType::Lambda)
      return true;
    if (type->kind == SemanticType::Array ||
        type->kind == SemanticType::Reference ||
        type->kind == SemanticType::RawPointer ||
        type->kind == SemanticType::UniqueOwner ||
        type->kind == SemanticType::SharedPointer) {
      if (type->arguments.size() != 1)
        return true;
      pending.push_back(&type->arguments.front());
      continue;
    }
    if (type->kind == SemanticType::Class) {
      const auto *found =
          findMirClassByType(program, *type, MirClassTypeMatch::First);
      if (!found)
        return true;
      // Compiler-owned storage keeps values of its type arguments where no
      // declared field shows them (e.g. a mutex's or an atomic's storage).
      if (found->compilerCapability ==
          CompilerCapabilityTypeKind::UninitializedStorage) {
        if (type->arguments.size() != 1)
          return true;
        pending.push_back(&type->arguments.front());
        continue;
      }
      if (found->compilerCapability != CompilerCapabilityTypeKind::None)
        for (const auto &argument : type->arguments)
          pending.push_back(&argument);
      // A static text field holds only ownerless text (L-OWN-02).
      for (const auto &field : found->declaredFields)
        if (!field.staticText)
          pending.push_back(&field.type);
      for (const auto &base : found->bases) {
        const auto *record = program.findClassInstance(base.instance);
        if (!record)
          return true;
        pending.push_back(&record->type);
      }
    }
    if (const auto *enumeration = program.findPayloadEnum(*type))
      for (const auto &variant : enumeration->variants)
        for (std::size_t index = 0; index < variant.payloadTypes.size();
             ++index)
          if (!variant.staticTextPayload(index))
            pending.push_back(&variant.payloadTypes[index]);
  }
  return false;
}

// Initializes text or a reference in storage whose layout does not show it.
bool initializesOwnedText(const MirProgram &program,
                          const MirInstruction &instruction) {
  return !instruction.tombstone &&
         instruction.intrinsic == IntrinsicKind::ObjectInitializeOwned &&
         instruction.parameterTypes.size() == 3 &&
         mayStoreText(program, instruction.parameterTypes[2]);
}

// A possible destination demands a proof; it is not evidence of a write.
bool hasMutableRetainingDestination(const MirProgram &program,
                                    const MirFunctionInstance &function) {
  if (function.owner && !function.staticMember &&
      function.receiverMutability == ReceiverMutability::Mutable) {
    const auto *record = program.findClassInstance(*function.owner);
    if (!record || mayStoreText(program, record->type))
      return true;
  }
  if (std::any_of(function.parameterTypes.begin(),
                  function.parameterTypes.end(), [&](const SemanticType &type) {
                    return type.kind == SemanticType::Reference &&
                           type.referenceAccess == AccessMode::Mutable &&
                           type.arguments.size() == 1 &&
                           mayStoreText(program, type.arguments.front());
                  }))
    return true;
  // An explicit owner need not expose typed slots in its representation.
  // Follow source helpers to owned publication before concluding that an
  // incomplete summary cannot retain text merely because its layout is opaque.
  const bool mutableBoundary =
      (function.owner && !function.staticMember &&
       function.receiverMutability == ReceiverMutability::Mutable) ||
      std::any_of(function.parameterTypes.begin(),
                  function.parameterTypes.end(), [](const auto &type) {
                    return type.kind == SemanticType::Reference &&
                           type.referenceAccess == AccessMode::Mutable;
                  });
  if (!mutableBoundary)
    return false;
  std::set<HirFunctionInstanceId> visited;
  std::vector<const MirFunctionInstance *> pending{&function};
  while (!pending.empty()) {
    const auto *candidate = pending.back();
    pending.pop_back();
    if (!visited.insert(candidate->id).second)
      continue;
    if (candidate->definitionKind != MirDefinitionKind::Source) {
      // Its body is not here. The build that checked it recorded the answer.
      if (mir_detail::recordsOwnedText(program, candidate->id))
        return true;
      continue;
    }
    for (const auto &block : candidate->body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if (initializesOwnedText(program, instruction))
          return true;
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.dispatch == CallDispatch::Static &&
            instruction.functionTarget)
          if (const auto *callee =
                  program.findFunctionInstance(*instruction.functionTarget))
            pending.push_back(callee);
      }
  }
  return false;
}

// Text that `place` reads from raw memory: below a raw dereference or raw
// index, selecting only fields and elements within that memory. Unsafe code
// took on its validity and lifetime obligations, and raw writes are not
// checked text stores, so the text has no GTI owner to reconstruct: it is an
// inert native value, as an untracked native C-string result is. A checked
// dereference below the raw step instead reads a referent elsewhere.
bool rawMemoryText(const MirPlace &place) {
  const auto raw = std::find_if(
      place.projections.rbegin(), place.projections.rend(),
      [](const MirPlaceProjection &projection) {
        return projection.kind == MirProjectionKind::RawDereference ||
               projection.kind == MirProjectionKind::RawIndex;
      });
  return raw != place.projections.rend() &&
         std::all_of(place.projections.rbegin(), raw,
                     [](const MirPlaceProjection &projection) {
                       return projection.kind == MirProjectionKind::Field ||
                              projection.kind == MirProjectionKind::Index;
                     });
}

struct TextSources {
  bool known = false;
  std::set<std::size_t> parameters;
  // Text fields of formals or of the receiver that this text is read from:
  // ownerless only under the function's field contract (L-OWN-02).
  std::set<OwnerlessTextField> fields;

  // Text that may hold either: known only when both are.
  void join(const TextSources &other) {
    known = known && other.known;
    parameters.insert(other.parameters.begin(), other.parameters.end());
    fields.insert(other.fields.begin(), other.fields.end());
  }
  friend bool operator==(const TextSources &, const TextSources &) = default;
};

// A text field, or a text payload reached through a payload-enum field.
using TextFieldPath = std::vector<SymbolId>;

struct TextBody {
  const MirBody &body;
  std::span<const SemanticType> types;
  std::span<const HirBindingId> bindings;
  // A function whose formals and receiver carry field-level contracts.
  const MirFunctionInstance *fieldContracts = nullptr;
  // The function whose body this is, when its returns may relay formals.
  const MirFunctionInstance *function = nullptr;
  // The constructor whose body this is.
  const MirConstructorInstance *constructor = nullptr;
  // The lambda whose body this is, whose captures its closures initialize.
  const MirLambdaInstance *lambda = nullptr;
};

// A class whose direct text fields may hold a relayed owner's text: no
// borrowed state, bases, virtual methods or declared destructor. This
// implies the semantic publication rule, so MIR never derives a field
// requirement that semantics could not have declared.
bool textPublishableClass(const MirProgram &program, const SemanticType &type) {
  if (type.kind != SemanticType::Class)
    return false;
  const auto instance = program.findClassByType(type);
  return instance != program.classInstances().end() &&
         !instance->traits.containsBorrowedState && instance->bases.empty() &&
         !instance->polymorphic &&
         instance->destructorStatus == SpecialMemberStatus::Generated;
}

// A publishable class with a text path under it: a text field, a text
// payload of a payload-enum field, or such a class in a field or payload,
// which semantics' nestedTextClass names the same way (L-OWN-02 phase 3).
bool nestedTextClass(const MirProgram &program, const SemanticType &type,
                     std::size_t depth = 0) {
  if (depth > 8 || !textPublishableClass(program, type))
    return false;
  const auto instance = program.findClassByType(type);
  const auto text = [&](const SemanticType &candidate) {
    return textType(candidate) ||
           (candidate.kind == SemanticType::Class &&
            nestedTextClass(program, candidate, depth + 1));
  };
  for (const auto &field : instance->declaredFields) {
    // A static text field or payload holds only ownerless text (L-OWN-02).
    if (field.staticText)
      continue;
    if (text(field.type))
      return true;
    if (const MirPayloadEnum *enumeration = program.findPayloadEnum(field.type);
        enumeration != nullptr && !enumeration->traits.containsBorrowedState)
      for (const auto &variant : enumeration->variants)
        for (std::size_t index = 0; index < variant.payloadTypes.size();
             ++index)
          if (!variant.staticTextPayload(index) &&
              text(variant.payloadTypes[index]))
            return true;
  }
  return false;
}

// Whether a function's formal or receiver is read-only: a read-only
// receiver, a read-only reference, or a by-value formal whose binding place
// is read-only. Only such a formal takes a relayed value.
bool readOnlyContractFormal(const MirFunctionInstance &function,
                            const OwnerlessTextField &formal) {
  // A consuming receiver owns the caller's value: a write into its text field
  // stores only ownerless text, as for any text field.
  if (formal.receiver)
    return function.receiverMutability == ReceiverMutability::ReadOnly ||
           function.receiverMutability == ReceiverMutability::Consuming;
  if (formal.parameter >= function.parameterTypes.size() ||
      formal.parameter >= function.parameterBindings.size())
    return false;
  const auto &type = function.parameterTypes[formal.parameter];
  if (type.kind == SemanticType::Reference)
    return type.referenceAccess == AccessMode::ReadOnly;
  // A checked package definition's by-value formal is its own copy, and its
  // package derived what that copy may hold.
  if (function.definitionKind != MirDefinitionKind::Source)
    return true;
  const auto binding = function.parameterBindings[formal.parameter];
  return std::any_of(function.body.places.begin(), function.body.places.end(),
                     [&](const MirPlace &place) {
                       return place.root == MirPlaceRootKind::Binding &&
                              place.binding == binding &&
                              place.projections.empty() &&
                              place.access == AccessMode::ReadOnly;
                     });
}

// A non-generic, non-virtual GTI function or method defined in source or in
// a checked package, including an instance's method of a generic class: the
// functions that carry field-level contracts.
bool fieldContractFunction(const MirProgram &program,
                           const MirFunctionInstance &function) {
  if (!program.definedFunction(function) || function.virtualMethod ||
      function.overrideMethod || function.linkage != LanguageLinkage::Gti ||
      !function.typeArguments.empty() || !function.valueArguments.empty())
    return false;
  return !function.owner || program.findClassInstance(*function.owner);
}

class ConstructorFieldOrigins {
public:
  explicit ConstructorFieldOrigins(const MirProgram &program)
      : program(program),
        ownAnalysis(activeMirCarrierAnalysis(program)
                        ? nullptr
                        : std::make_unique<MirCarrierAnalysis>(program)),
        carrierAnalysis(ownAnalysis ? *ownAnalysis
                                    : *activeMirCarrierAnalysis(program)),
        returnSummaries(program.functionInstances().size()) {}

  // Whether an input of this type may carry text, for each class once.
  // mayStoreText, answered once for each class instance. A reference to a
  // class answers as the class does.
  bool storesText(const SemanticType &type, bool references = false) const;
  mutable std::map<std::pair<const MirClassInstance *, bool>, bool>
      classStoresText;

  // Inputs reaching an initializer, and formals alone filling a field or
  // one text payload of a payload-enum field each, keyed to that path.
  struct InitializerTextInputs {
    std::set<std::size_t> requirements;
    std::map<std::size_t, TextFieldPath> fields;
    // A class formal's text field that alone fills one text field path, or,
    // keyed by field 0, a class formal stored whole at one path.
    std::map<std::pair<std::size_t, SymbolId>, TextFieldPath> fieldRelays;
  };
  InitializerTextInputs
  initializerTextInputs(const MirConstructorInstance &constructor);

private:
  const MirProgram &program;
  // Whole-program verification's analysis when this runs inside it.
  std::unique_ptr<MirCarrierAnalysis> ownAnalysis;
  MirCarrierAnalysis &carrierAnalysis;
  // The program is read-only throughout this query. Retain every Stored
  // dependency in inventory order, including duplicates; filtering this
  // invariant kind once avoids scanning thousands of unrelated call loans
  // for each operand. The cache dies with this verification invocation.
  mutable std::unordered_map<const MirBody *, std::vector<const MirLoan *>>
      storedLoans;
  const std::vector<const MirLoan *> &
  storedDependencies(const MirBody &body) const {
    const auto [entry, fresh] = storedLoans.try_emplace(&body);
    if (fresh)
      for (const auto &loan : body.loans)
        if (loan.kind == MirLoanKind::Stored)
          entry->second.push_back(&loan);
    return entry->second;
  }
  std::map<HirFunctionInstanceId, MirRetainingStoreEffects> retainingWrites;
  std::map<const MirBody *, MirCarrierFlow> retainingInputFlows;
  // Per function instance, by position: what its text result may hold
  // (`returnSources`).
  struct ReturnSummary {
    // Empty: the result of no completed return. A summary only grows.
    TextSources sources{.known = true};
    // The 1-based position on the evaluation stack while its returns are
    // being evaluated, and zero otherwise.
    std::size_t depth = 0;
    // A summary whose evaluation read one lower on the stack is provisional
    // until an evaluation that read nothing lower completes; it keeps the
    // lowest position it depends on.
    std::size_t lowestRead = 0;
    bool provisional = false;
    bool complete = false;
  };
  std::vector<ReturnSummary> returnSummaries;
  // Provisional summaries, in the order they were computed.
  std::vector<std::size_t> provisionalSummaries;
  std::size_t returnDepth = 0;
  // The lowest stack position the current evaluation has read.
  std::size_t readDepth = std::numeric_limits<std::size_t>::max();
  // Whether a provisional summary grew in the current evaluation.
  bool provisionalGrew = false;
  std::set<std::size_t> activeTemporaries;
  // Lambdas whose results are being summarized.
  std::set<HirLambdaId> activeLambdas;
  // Per lambda, the closures that form it and the body each is formed in,
  // collected on first use (`captureSources`).
  std::optional<
      std::map<HirLambdaId,
               std::vector<std::pair<MirBodyAddress, const MirInstruction *>>>>
      closureSites;
  // Lambda captures whose initializers are being traced.
  std::set<std::pair<HirLambdaId, std::size_t>> activeCaptures;

  // The class formal that `operand` passes on whole: an exact load or move
  // of its binding, possibly staged as a call input.
  std::optional<std::size_t> exactClassFormal(const TextBody &context,
                                              const MirOperand &operand) const {
    const auto index = exactFormal(context, operand);
    return index && context.types[*index].kind == SemanticType::Class
               ? index
               : std::nullopt;
  }

  std::optional<std::size_t> exactFormal(const TextBody &context,
                                         const MirOperand &operand) const {
    const MirOperand *current = &operand;
    for (std::size_t depth = 0;
         depth < 3 && current->kind == MirOperandKind::Value; ++depth) {
      const auto *producer = definition(context.body, current->value);
      if (!producer || producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::CallInput &&
           producer->kind != MirInstructionKind::Load &&
           producer->kind != MirInstructionKind::Move))
        return std::nullopt;
      current = &producer->operands.front();
    }
    const auto *place = current->kind == MirOperandKind::Copy ||
                                current->kind == MirOperandKind::Move
                            ? context.body.findPlace(current->place)
                            : nullptr;
    if (!place || place->root != MirPlaceRootKind::Binding ||
        !place->projections.empty() || place->capture != 0)
      return std::nullopt;
    const auto found = std::find(context.bindings.begin(),
                                 context.bindings.end(), place->binding);
    const auto index =
        static_cast<std::size_t>(found - context.bindings.begin());
    if (found == context.bindings.end() || index >= context.types.size())
      return std::nullopt;
    return index;
  }

  const MirInstruction *definition(const MirBody &body, MirValueId id) const {
    const auto *value = body.findValue(id);
    const auto *block =
        value ? body.findBlock(value->definitionBlock) : nullptr;
    if (!block)
      return nullptr;
    const auto found =
        std::find_if(block->instructions.begin(), block->instructions.end(),
                     [&](const auto &i) { return i.id == value->definition; });
    return found == block->instructions.end() ? nullptr : &*found;
  }

  // The formal or receiver of a publishable class that `place` names in a
  // field-contract function: its whole value (field 0), or one of its direct
  // text fields. Other paths name neither.
  std::optional<OwnerlessTextField>
  contractPlace(const TextBody &context, const MirPlace &place,
                bool payloadField = false) const {
    // A constructor's by-value class formal holds the caller's value: its
    // text fields hold what the argument held (L-OWN-02), and a write into
    // one stores only ownerless text.
    const bool constructorFormal =
        !context.fieldContracts && context.constructor != nullptr &&
        place.root == MirPlaceRootKind::Binding && place.capture == 0;
    if (!context.fieldContracts && !constructorFormal)
      return std::nullopt;
    OwnerlessTextField formal;
    SemanticType type = SemanticType::Unknown;
    std::size_t offset = 0;
    if (constructorFormal) {
      const auto found = std::find(context.bindings.begin(),
                                   context.bindings.end(), place.binding);
      formal.parameter =
          static_cast<std::size_t>(found - context.bindings.begin());
      if (found == context.bindings.end() ||
          formal.parameter >= context.types.size() ||
          context.types[formal.parameter].kind != SemanticType::Class)
        return std::nullopt;
      type = context.types[formal.parameter];
    } else if (place.root == MirPlaceRootKind::This) {
      const auto &owner = context.fieldContracts->owner;
      const auto *instance =
          owner ? program.findClassInstance(*owner) : nullptr;
      if (!instance || context.fieldContracts->staticMember)
        return std::nullopt;
      formal.receiver = true;
      type = instance->type;
    } else if (place.root == MirPlaceRootKind::Binding && place.capture == 0) {
      const auto found = std::find(context.bindings.begin(),
                                   context.bindings.end(), place.binding);
      formal.parameter =
          static_cast<std::size_t>(found - context.bindings.begin());
      if (found == context.bindings.end() ||
          formal.parameter >= context.types.size())
        return std::nullopt;
      type = context.types[formal.parameter];
      if (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
        type = SemanticType(type.arguments.front());
        if (!place.projections.empty() &&
            place.projections.front().kind == MirProjectionKind::Dereference)
          offset = 1;
      }
    } else {
      return std::nullopt;
    }
    if (!textPublishableClass(program, type) ||
        (!constructorFormal &&
         !readOnlyContractFormal(*context.fieldContracts, formal)))
      return std::nullopt;
    if (place.projections.size() == offset)
      return formal;
    if (place.projections.size() == offset + 1 &&
        place.projections[offset].kind == MirProjectionKind::Field &&
        (payloadField ? payloadEnumField(type, place.projections[offset].field)
                      : directTextField(program, type,
                                        place.projections[offset].field))) {
      formal.field = place.projections[offset].field;
      return formal;
    }
    // A checked element read from one direct inline text-array field
    // retains that field's conservative owner set. Validate every projection
    // against the declared layout; no raw or user-defined indexing qualifies.
    if (!payloadField && place.projections.size() > offset + 1 &&
        place.projections[offset].kind == MirProjectionKind::Field) {
      const auto instance = program.findClassByType(type);
      if (instance == program.classInstances().end())
        return std::nullopt;
      const auto field = std::find_if(
          instance->declaredFields.begin(), instance->declaredFields.end(),
          [&](const auto &candidate) {
            return candidate.symbol == place.projections[offset].field;
          });
      if (field == instance->declaredFields.end())
        return std::nullopt;
      const SemanticType *element = &field->type;
      for (std::size_t index = offset + 1; index < place.projections.size();
           ++index) {
        if (place.projections[index].kind != MirProjectionKind::Index ||
            element->kind != SemanticType::Array ||
            element->arguments.size() != 1)
          return std::nullopt;
        element = &element->arguments.front();
      }
      if (*element == place.type && inlineTextType(*element)) {
        formal.field = field->symbol;
        return formal;
      }
    }
    return std::nullopt;
  }

  // Whether `field` is a payload-enum field of the class `type`.
  bool payloadEnumField(const SemanticType &type, SymbolId field) const {
    const auto instance = program.findClassByType(type);
    return instance != program.classInstances().end() &&
           std::any_of(instance->declaredFields.begin(),
                       instance->declaredFields.end(), [&](const auto &entry) {
                         return entry.symbol == field &&
                                program.findPayloadEnum(entry.type) != nullptr;
                       });
  }

  // The payload requirement a payload extraction from a contract formal's
  // or the receiver's payload-enum field places on its text payload: binding
  // the payload requires it ownerless at each call.
  std::optional<OwnerlessTextField>
  contractPayloadExtraction(const TextBody &context,
                            const MirInstruction &instruction) const {
    if (instruction.kind != MirInstructionKind::Compute ||
        instruction.operation != MirOperation::PayloadExtract ||
        instruction.operands.size() != 1 || !instruction.enumVariant ||
        !instruction.payloadIndex)
      return std::nullopt;
    const auto &subject = instruction.operands.front();
    const auto *loan = subject.kind == MirOperandKind::Loan
                           ? context.body.findLoan(subject.loan)
                           : nullptr;
    const auto *place =
        subject.kind == MirOperandKind::Value
            ? nullptr
            : context.body.findPlace(loan ? loan->source : subject.place);
    auto formal = place ? contractPlace(context, *place, true) : std::nullopt;
    // The field that a formal's accessor returns a reference to holds what
    // `formal.field` holds.
    if (!formal && place != nullptr) {
      std::vector<const MirFunctionInstance *> visiting;
      const MirPlace *receiver = nullptr;
      const auto field =
          accessorResultField(context.body, *place, visiting, &receiver);
      auto owner =
          field && receiver ? contractPlace(context, *receiver) : std::nullopt;
      if (owner && owner->field == 0) {
        owner->field = *field;
        formal = owner;
      }
    }
    const auto *enumeration = program.findPayloadEnum(subject.type);
    if (!formal || formal->field == 0 || enumeration == nullptr ||
        *instruction.enumVariant >= enumeration->variants.size())
      return std::nullopt;
    const auto &variant = enumeration->variants[*instruction.enumVariant];
    if (*instruction.payloadIndex >= variant.payloadSymbols.size() ||
        !directTextPayload(program, subject.type,
                           variant.payloadSymbols[*instruction.payloadIndex]))
      return std::nullopt;
    formal->payload = variant.payloadSymbols[*instruction.payloadIndex];
    return formal;
  }

  // The text path that a dependent carrier operand's Stored loan designates
  // within the operand: from a binding the loan carries, or a field of it
  // that the path goes through, or from the construction result it produced.
  std::optional<TextFieldPath>
  dependentDesignationPath(const MirBody &body,
                           const MirOperand &operand) const {
    // A moved or loaded carrier designates what its place does.
    if (operand.kind == MirOperandKind::Value)
      if (const auto *producer = definition(body, operand.value);
          producer != nullptr && producer->operands.size() == 1 &&
          (producer->kind == MirInstructionKind::Move ||
           producer->kind == MirInstructionKind::Load) &&
          producer->operands.front().kind != MirOperandKind::Value)
        if (auto path =
                dependentDesignationPath(body, producer->operands.front()))
          return path;
    const auto *loan = operand.kind == MirOperandKind::Loan
                           ? body.findLoan(operand.loan)
                           : nullptr;
    // A reference to the text an accessor returned designates that view,
    // not a field path of the accessor's owner, which is the loan's source.
    // A view has no fields to relay; its owner is its loan's stored
    // dependency.
    const SemanticType &referent =
        operand.type.kind == SemanticType::Reference &&
                operand.type.arguments.size() == 1
            ? operand.type.arguments.front()
            : operand.type;
    if (loan != nullptr && loan->kind == MirLoanKind::CallResult &&
        (referent.kind == SemanticType::StringView ||
         referent.kind == SemanticType::CString))
      return std::nullopt;
    const auto *place = body.findPlace(loan ? loan->source : operand.place);
    const auto *value = operand.kind == MirOperandKind::Value
                            ? body.findValue(operand.value)
                        : place && place->root == MirPlaceRootKind::Value
                            ? body.findValue(place->value)
                            : nullptr;
    // Only a text dependency counts: a reference carrier's Stored loan also
    // designates a field, but its class has type-level borrowed state.
    const SemanticType *type = value   ? &value->info.type
                               : place ? &place->type
                                       : nullptr;
    const bool fieldPrefix =
        place && place->root == MirPlaceRootKind::Binding &&
        std::all_of(place->projections.begin(), place->projections.end(),
                    [](const auto &projection) {
                      return projection.kind == MirProjectionKind::Field;
                    });
    if (!type)
      return std::nullopt;
    for (const auto *entry : storedDependencies(body)) {
      const auto &candidate = *entry;
      std::size_t prefix = 0;
      if (fieldPrefix &&
          std::find(candidate.carriers.begin(), candidate.carriers.end(),
                    place->binding) != candidate.carriers.end() &&
          place->projections.size() < candidate.designatedFields.size() &&
          std::equal(place->projections.begin(), place->projections.end(),
                     candidate.designatedFields.begin(),
                     [](const auto &projection, SymbolId field) {
                       return projection.field == field;
                     }))
        prefix = place->projections.size();
      else if (!(value && value->sourceValue == candidate.producedBy) &&
               !(fieldPrefix && place->projections.empty() &&
                 std::find(candidate.carriers.begin(), candidate.carriers.end(),
                           place->binding) != candidate.carriers.end()))
        continue;
      const TextFieldPath tail(candidate.designatedFields.begin() +
                                   static_cast<std::ptrdiff_t>(prefix),
                               candidate.designatedFields.end());
      if ((tail.size() == 1 &&
           (directTextField(program, *type, tail.front()) ||
            directTextPayload(program, *type, tail.front()))) ||
          (tail.size() == 2 && directTextPath(program, *type, tail)))
        return tail;
    }
    return std::nullopt;
  }

  // The direct text field or payload that it designates.
  std::optional<SymbolId>
  dependentDesignation(const MirBody &body, const MirOperand &operand) const {
    const auto path = dependentDesignationPath(body, operand);
    return path && path->size() == 1 ? std::optional{path->front()}
                                     : std::nullopt;
  }

  // What a call's argument or receiver holds in one of its direct text
  // fields: that field of a formal or the receiver here, unknown text where a
  // dependent carrier designates the field, and ownerless text otherwise.
  TextSources heldFieldSources(const TextBody &context,
                               const MirOperand &operand, SymbolId field,
                               SymbolId payload = 0) const {
    // Follow a staged input, and a load or move of a place, to that place.
    const MirOperand *held = &operand;
    for (std::size_t depth = 0;
         depth < 3 && held->kind == MirOperandKind::Value; ++depth) {
      const auto *input = definition(context.body, held->value);
      if (input == nullptr || input->operands.size() != 1 ||
          (input->kind != MirInstructionKind::CallInput &&
           input->kind != MirInstructionKind::Load &&
           input->kind != MirInstructionKind::Move))
        break;
      held = &input->operands.front();
    }
    const TextFieldPath path =
        payload == 0 ? TextFieldPath{field} : TextFieldPath{field, payload};
    // A carrier designating a path through `path` holds a relayed owner's
    // text under it, as one designating `path` itself does.
    if (const auto designated = dependentDesignationPath(context.body, *held))
      return designated->size() >= path.size() &&
                     std::equal(path.begin(), path.end(), designated->begin())
                 ? TextSources{}
                 : TextSources{.known = true};
    const auto *loan = held->kind == MirOperandKind::Loan
                           ? context.body.findLoan(held->loan)
                           : nullptr;
    const auto *place =
        held->kind == MirOperandKind::Value
            ? nullptr
            : context.body.findPlace(loan ? loan->source : held->place);
    if (const auto formal =
            place ? contractPlace(context, *place) : std::nullopt;
        formal && formal->field == 0)
      return {.known = true,
              .fields = {{.receiver = formal->receiver,
                          .parameter = formal->parameter,
                          .field = field,
                          .payload = payload}}};
    return {.known = true};
  }

  bool ownerlessProjection(const TextBody &context, const MirPlace &place) {
    if (std::none_of(place.projections.begin(), place.projections.end(),
                     [](const auto &part) {
                       return part.kind == MirProjectionKind::Index;
                     }))
      return isOwnerlessTextStorageProjection(program, context.body, place);
    // Share the immutable body's flow with the other retaining proofs in this
    // contract pass; never cache by body address across verification calls.
    auto [cached, fresh] = retainingInputFlows.try_emplace(&context.body);
    if (fresh)
      cached->second = carrierAnalysis.flow(context.body);
    return isOwnerlessTextStorageProjection(program, context.body, place,
                                            &cached->second);
  }

  TextSources sources(const TextBody &context, const MirOperand &operand,
                      std::set<std::pair<bool, std::size_t>> &active) {
    if (operand.kind == MirOperandKind::Constant && operand.literal &&
        (std::holds_alternative<std::string>(*operand.literal) ||
         std::holds_alternative<std::nullptr_t>(*operand.literal)))
      return {.known = true};
    if (operand.kind != MirOperandKind::Value) {
      const auto *loan = operand.kind == MirOperandKind::Loan
                             ? context.body.findLoan(operand.loan)
                             : nullptr;
      // A reference that a call returned designates what the callee's
      // returned reference does, whatever place its loan is rooted at; so
      // does a returned reborrow of it.
      if (loan != nullptr) {
        if (const auto *call = textReferenceCall(context.body, loan->id))
          return callResultSources(context, *call, active);
        if (const auto *forwarded = forwardedLoan(context.body, loan->id))
          if (const auto *call = textReferenceCall(context.body, *forwarded))
            return callResultSources(context, *call, active);
      }
      const auto *place =
          context.body.findPlace(loan ? loan->source : operand.place);
      if (!place || !inlineTextType(place->type))
        return {};
      if (rawMemoryText(*place))
        return {.known = true};
      // Text read under a nested text class that a call returned by
      // reference is what the call's origin holds under the relayed payload.
      if (place->root == MirPlaceRootKind::Loan && !place->projections.empty())
        if (auto relayed = classReferenceSources(context, *place))
          return *relayed;
      // Text read through a reference that a call returned is the text that
      // the callee's returned reference designates.
      if (place->root == MirPlaceRootKind::Loan && place->projections.empty())
        if (const auto *call = textReferenceCall(context.body, place->loan))
          return callResultSources(context, *call, active);
      // A reference bound to a payload views the extracted payload value.
      if (place->root == MirPlaceRootKind::Value && place->projections.empty())
        return sources(context,
                       {.kind = MirOperandKind::Value,
                        .value = place->value,
                        .type = place->type},
                       active);
      if (const auto formal = contractPlace(context, *place);
          formal && formal->field != 0)
        return {.known = true, .fields = {*formal}};
      if (ownerlessProjection(context, *place))
        return {.known = true};
      if (place->root == MirPlaceRootKind::Binding &&
          !place->projections.empty() &&
          std::all_of(place->projections.begin(), place->projections.end(),
                      [](const auto &part) {
                        return part.kind == MirProjectionKind::Index;
                      })) {
        for (const auto &root : context.body.places) {
          if (root.root != MirPlaceRootKind::Binding ||
              root.binding != place->binding || !root.projections.empty() ||
              root.type.kind != SemanticType::Array ||
              !inlineTextType(root.type))
            continue;
          const auto &flow = retainingInputFlows.at(&context.body);
          const MirCarrierRoot key{MirPlaceRootKind::Binding, root.binding};
          for (const auto &[site, writes] : flow.storeInputsByTarget) {
            if (!writes.contains(key))
              continue;
            const MirInstruction *writer = nullptr;
            for (const auto &block : context.body.blocks)
              for (const auto &candidate : block.instructions)
                if (candidate.id == site)
                  writer = &candidate;
            const auto *destination =
                writer && writer->destination
                    ? context.body.findPlace(*writer->destination)
                    : nullptr;
            if (!writer ||
                (writer->kind != MirInstructionKind::Initialize &&
                 writer->kind != MirInstructionKind::Assign) ||
                !destination ||
                destination->root != MirPlaceRootKind::Binding ||
                destination->binding != root.binding)
              return {};
          }
          return sources(context,
                         {.kind = MirOperandKind::Copy,
                          .place = root.id,
                          .type = root.type},
                         active);
        }
      }
      // Static storage of text holds only ownerless text: semantics admits
      // only ownerless initializers and stores, and every MIR assignment to it
      // is a checked text write.
      if (place->root == MirPlaceRootKind::Symbol && place->capture == 0 &&
          !place->foreignStorage && place->projections.empty())
        return {.known = true};
      // A lambda's whole by-value capture holds what its closures stored.
      if (place->root == MirPlaceRootKind::Symbol && place->capture != 0 &&
          place->projections.empty() && context.lambda)
        return captureSources(*context.lambda, place->capture - 1);
      if (place->root == MirPlaceRootKind::Temporary &&
          place->projections.empty())
        return temporarySources(context, *place, active);
      if (place->root != MirPlaceRootKind::Binding ||
          !place->projections.empty())
        return {};
      // A local already being traced adds nothing new on this path: each of
      // its writes is traced where it is.
      if (!active.emplace(false, place->binding).second)
        return {.known = true};
      TextSources answer;
      const auto formal = std::find(context.bindings.begin(),
                                    context.bindings.end(), place->binding);
      if (formal != context.bindings.end()) {
        const auto index =
            static_cast<std::size_t>(formal - context.bindings.begin());
        if (index < context.types.size() && context.types[index] == place->type)
          answer = {.known = true, .parameters = {index}};
      } else {
        // A local text binding holds what any of its writes stored: its
        // initialization, each assignment, and a store through a mutable
        // borrow of it. That store is a checked text store, so it holds
        // ownerless text or text its function requires ownerless.
        answer.known = true;
        bool initialized = false;
        const auto join = [&](const TextSources &written) {
          answer.known = answer.known && written.known;
          answer.parameters.insert(written.parameters.begin(),
                                   written.parameters.end());
          answer.fields.insert(written.fields.begin(), written.fields.end());
        };
        for (const auto &block : context.body.blocks)
          for (const auto &instruction : block.instructions) {
            const auto *destination =
                instruction.destination
                    ? context.body.findPlace(*instruction.destination)
                    : nullptr;
            if (destination && destination->root == MirPlaceRootKind::Binding &&
                destination->binding == place->binding) {
              initialized = initialized ||
                            instruction.kind == MirInstructionKind::Initialize;
              if ((instruction.kind == MirInstructionKind::Initialize ||
                   instruction.kind == MirInstructionKind::Assign) &&
                  (destination->projections.empty() ||
                   (place->type.kind == SemanticType::Array &&
                    std::all_of(destination->projections.begin(),
                                destination->projections.end(),
                                [](const auto &part) {
                                  return part.kind == MirProjectionKind::Index;
                                }))) &&
                  instruction.operands.size() == 1)
                join(sources(context, instruction.operands.front(), active));
              else
                answer.known = false;
            }
          }
        answer.known = answer.known && initialized;
      }
      active.erase({false, place->binding});
      return answer;
    }
    if (!active.emplace(true, operand.value).second)
      return {};
    const auto *instruction = definition(context.body, operand.value);
    TextSources answer;
    if (instruction && instruction->operation == MirOperation::Literal &&
        instruction->literal &&
        (std::holds_alternative<std::string>(*instruction->literal) ||
         std::holds_alternative<std::nullptr_t>(*instruction->literal))) {
      answer.known = true;
    } else if (instruction && instruction->kind == MirInstructionKind::Call &&
               (instruction->intrinsic == IntrinsicKind::SyntaxRawText ||
                instruction->intrinsic == IntrinsicKind::SyntaxText ||
                instruction->intrinsic == IntrinsicKind::SyntaxKind) &&
               instruction->info.type == SemanticType::StringView &&
               instruction->operands.size() ==
                   (instruction->intrinsic == IntrinsicKind::SyntaxKind ? 2
                                                                        : 1)) {
      // Syntax inspection copies text into an owning ConstantValue in the
      // verified-MIR executor. It lends no view into its input arena. These
      // operations are forbidden at the runtime backend boundary; this is not
      // an ownerless result rule for ordinary runtime string-producing calls.
      const auto &input = instruction->operands.front().type;
      answer.known =
          std::any_of(
              program.classInstances().begin(), program.classInstances().end(),
              [&](const auto &type) {
                return type.type == input &&
                       type.syntaxKind == (instruction->intrinsic ==
                                                   IntrinsicKind::SyntaxRawText
                                               ? CompileTimeSyntaxKind::Source
                                               : CompileTimeSyntaxKind::Tokens);
              }) &&
          (instruction->intrinsic != IntrinsicKind::SyntaxKind ||
           instruction->operands[1].type == SemanticType::UInt64);
    } else if (instruction && instruction->kind == MirInstructionKind::Call &&
               (instruction->intrinsic == IntrinsicKind::MacroPackageName ||
                instruction->intrinsic == IntrinsicKind::MacroFileContents ||
                instruction->intrinsic == IntrinsicKind::MacroFilePath) &&
               instruction->info.type == SemanticType::StringView &&
               instruction->operands.size() == 1) {
      // File input also copies into an owning ConstantValue: the view keeps
      // nothing of the build's file snapshot alive.
      const auto &input = instruction->operands.front().type;
      answer.known = std::any_of(
          program.classInstances().begin(), program.classInstances().end(),
          [&](const auto &type) {
            return type.type == input &&
                   type.syntaxKind == (instruction->intrinsic ==
                                               IntrinsicKind::MacroPackageName
                                           ? CompileTimeSyntaxKind::MacroPackage
                                           : CompileTimeSyntaxKind::MacroFile);
          });
    } else if (instruction &&
               instruction->kind == MirInstructionKind::Compute &&
               instruction->operation == MirOperation::Aggregate &&
               instruction->info.type.kind == SemanticType::Array &&
               inlineTextType(instruction->info.type)) {
      answer.known = true;
      for (const auto &element : instruction->operands) {
        const auto part = sources(context, element, active);
        answer.known = answer.known && part.known;
        answer.parameters.insert(part.parameters.begin(),
                                 part.parameters.end());
        answer.fields.insert(part.fields.begin(), part.fields.end());
      }
    } else if (instruction &&
               instruction->kind == MirInstructionKind::Compute &&
               instruction->operation == MirOperation::PayloadExtract &&
               textType(instruction->info.type)) {
      // A payload enum's text payload holds only text that its construction
      // proved ownerless, as a class's text field does, unless the subject
      // carries a dependency designating this payload (L-OWN-02).
      const auto designated =
          instruction->operands.size() == 1
              ? dependentDesignation(context.body,
                                     instruction->operands.front())
              : std::nullopt;
      const MirPayloadEnum *enumeration =
          designated
              ? program.findPayloadEnum(instruction->operands.front().type)
              : nullptr;
      const MirPayloadEnumVariant *variant =
          enumeration && instruction->enumVariant &&
                  *instruction->enumVariant < enumeration->variants.size()
              ? &enumeration->variants[*instruction->enumVariant]
              : nullptr;
      const bool dependent =
          designated &&
          (variant == nullptr || !instruction->payloadIndex ||
           *instruction->payloadIndex >= variant->payloadSymbols.size() ||
           variant->payloadSymbols[*instruction->payloadIndex] == *designated);
      answer.known = !dependent;
      // A contract formal's or the receiver's payload holds what the caller
      // passed there, under the function's field contract.
      if (!dependent)
        if (const auto payload =
                contractPayloadExtraction(context, *instruction))
          answer.fields.insert(*payload);
    } else if (instruction && instruction->operands.size() == 1 &&
               (instruction->kind == MirInstructionKind::Load ||
                instruction->kind == MirInstructionKind::CallInput ||
                instruction->intrinsic == IntrinsicKind::Move)) {
      answer = sources(context, instruction->operands.front(), active);
    } else if (instruction && instruction->kind == MirInstructionKind::Call &&
               instruction->functionTarget) {
      const auto *target =
          program.findFunctionInstance(*instruction->functionTarget);
      // An untracked C-string result at a native C boundary has external
      // validity obligations, not a GTI owner to reconstruct from a body.
      // Keep annotated results on the ordinary dependency path.
      if (target && target->returnType.kind == SemanticType::CString &&
          target->linkage == LanguageLinkage::C &&
          target->definitionKind != MirDefinitionKind::Source &&
          target->returnBorrowOrigin == BorrowOriginKind::None &&
          target->returnBorrowFields.empty() && !target->completeReturnBorrow &&
          !instruction->loan &&
          instruction->borrowOrigin == BorrowOriginKind::None &&
          instruction->borrowFields.empty()) {
        answer.known = true;
      } else if (target && textType(target->returnType) &&
                 instruction->dispatch == CallDispatch::Virtual &&
                 target->virtualMethod &&
                 target->returnBorrowOrigin == BorrowOriginKind::None &&
                 target->returnBorrowFields.empty() &&
                 !target->completeReturnBorrow && !instruction->loan &&
                 instruction->borrowOrigin == BorrowOriginKind::None) {
        // A virtual call returns what one of its root's overrides returns,
        // and each keeps the root's contract: a root without a result
        // dependency yields text that each source override's returns prove
        // ownerless below.
        answer.known = true;
      } else if (target && textType(target->returnType)) {
        answer = callResultSources(context, *instruction, active);
      }
    } else if (instruction && instruction->kind == MirInstructionKind::Call &&
               instruction->lambdaTarget && !instruction->functionTarget &&
               textType(instruction->info.type)) {
      answer = lambdaResultSources(*instruction->lambdaTarget);
    } else if (instruction && instruction->kind == MirInstructionKind::Call &&
               instruction->intrinsic == IntrinsicKind::FunctionPointerInvoke &&
               textType(instruction->info.type)) {
      answer = pointerResultSources(*instruction);
    } else if (!instruction) {
      answer = joinSources(context, operand.value, active);
    }
    active.erase({true, operand.value});
    return answer;
  }

public:
  // What an invocation of a lambda returns: the text its returns hold in its
  // own body, as a source function's call holds its returns'. A lambda has
  // no text relay contract, so a returned formal is unknown text, and so is
  // a capture unless every closure stored ownerless text in it.
  TextSources lambdaResultSources(HirLambdaId id) {
    const auto lambda = std::find_if(
        program.lambdaInstances().begin(), program.lambdaInstances().end(),
        [&](const MirLambdaInstance &candidate) { return candidate.id == id; });
    if (lambda == program.lambdaInstances().end() ||
        !activeLambdas.insert(id).second)
      return {};
    if (const auto *record = program.packageLambda(id)) {
      activeLambdas.erase(id);
      return {.known = mir_detail::recordPart(*record, "text:") == "1"};
    }
    auto temporaries = std::exchange(activeTemporaries, {});
    const TextBody body{.body = lambda->body,
                        .types = lambda->parameterTypes,
                        .bindings = lambda->parameterBindings,
                        .lambda = &*lambda};
    TextSources answer{.known = true};
    bool returned = false;
    for (const auto &block : lambda->body.blocks)
      if (block.terminator.kind == MirTerminatorKind::Return &&
          block.terminator.value) {
        returned = true;
        answer.join(sources(body, *block.terminator.value));
      }
    activeTemporaries = std::move(temporaries);
    activeLambdas.erase(id);
    if (!returned || !answer.parameters.empty() || !answer.fields.empty())
      return {};
    return answer;
  }

  // What a lambda's by-value capture holds: the text that a closure of the
  // lambda stored in it when it was formed. Only its lambda expression forms
  // a closure, so the program's forming sites are every initializer the
  // capture holds, and a body that neither writes the capture nor borrows it
  // mutably never replaces one. A lambda publishes no relation to the
  // formals, fields or receiver of the body that formed it, so the capture is
  // ownerless text only when every initializer is; otherwise it is unknown.
  TextSources captureSources(const MirLambdaInstance &lambda,
                             std::size_t capture) {
    if (capture >= lambda.captureModes.size() ||
        isBorrowingCapture(lambda.captureModes[capture]))
      return {};
    const auto capturePlace = [&](MirPlaceId id) {
      const auto *place = lambda.body.findPlace(id);
      return place != nullptr && place->root == MirPlaceRootKind::Symbol &&
             place->capture == capture + 1;
    };
    for (const auto &loan : lambda.body.loans)
      if (loan.access != AccessMode::ReadOnly && capturePlace(loan.source))
        return {};
    for (const auto &block : lambda.body.blocks)
      for (const auto &instruction : block.instructions)
        if (!instruction.tombstone && instruction.destination &&
            capturePlace(*instruction.destination) &&
            instruction.kind != MirInstructionKind::Drop &&
            instruction.kind != MirInstructionKind::EndBorrow)
          return {};
    return givenSources(lambda, capture);
  }

  // What every closure of a lambda stored in a capture when it was formed.
  TextSources givenSources(const MirLambdaInstance &lambda,
                           std::size_t capture) {
    if (!closureSites) {
      closureSites.emplace();
      for (const auto &address : enumerateMirBodyAddresses(program))
        if (const auto *body = findMirBody(program, address))
          for (const auto &block : body->blocks)
            for (const auto &instruction : block.instructions)
              if (!instruction.tombstone &&
                  instruction.kind == MirInstructionKind::Compute &&
                  instruction.operation == MirOperation::Closure &&
                  instruction.lambdaTarget)
                (*closureSites)[*instruction.lambdaTarget].emplace_back(
                    address, &instruction);
    }
    const auto sites = closureSites->find(lambda.id);
    if (sites == closureSites->end() ||
        !activeCaptures.emplace(lambda.id, capture).second)
      return {};
    auto temporaries = std::exchange(activeTemporaries, {});
    TextSources answer{.known = true};
    for (const auto &[address, closure] : sites->second) {
      if (!answer.known)
        break;
      const auto *function = address.kind == MirBodyKind::Function
                                 ? program.findFunctionInstance(address.owner)
                                 : nullptr;
      const auto *enclosing = address.kind == MirBodyKind::Lambda
                                  ? program.findLambda(address.owner)
                                  : nullptr;
      if (capture >= closure->operands.size() || (!function && !enclosing)) {
        answer.known = false;
        break;
      }
      const TextBody context =
          function ? TextBody{.body = function->body,
                              .types = function->parameterTypes,
                              .bindings = function->parameterBindings}
                   : TextBody{.body = enclosing->body,
                              .types = enclosing->parameterTypes,
                              .bindings = enclosing->parameterBindings,
                              .lambda = enclosing};
      answer.join(sources(context, closure->operands[capture]));
    }
    activeTemporaries = std::move(temporaries);
    activeCaptures.erase({lambda.id, capture});
    if (!answer.known || !answer.parameters.empty() || !answer.fields.empty())
      return {};
    return answer;
  }

private:
  // What an invocation through a GTI function pointer returns: the text one
  // of its targets returns. A pointer value only comes from a forming site,
  // which names one stateless function or lambda, so the program's forming
  // sites of the pointer's type are every target the invocation can reach. A
  // target's returned formal or field has no relay through the pointer, and
  // is unknown text, as it is for a lambda.
  //
  // Semantics admits a GTI invocation pointer only over a target whose text
  // result is ownerless (GTI-S2045), so a pointer that another program
  // formed, as a package's caller does, returns ownerless text too.
  TextSources pointerResultSources(const MirInstruction &call) {
    if (call.parameterTypes.empty() ||
        call.parameterTypes.front().kind != SemanticType::Reference ||
        call.parameterTypes.front().arguments.size() != 1)
      return {};
    return {.known = true};
  }

  // The class of `function`'s formal `parameter`, through a reference, or
  // of its receiver.
  const MirClassInstance *formalClass(const MirFunctionInstance &function,
                                      std::size_t parameter,
                                      bool receiver = false) const {
    if (receiver)
      return function.owner && !function.staticMember
                 ? program.findClassInstance(*function.owner)
                 : nullptr;
    if (parameter >= function.parameterTypes.size())
      return nullptr;
    SemanticType type = function.parameterTypes[parameter];
    if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
      type = SemanticType(type.arguments.front());
    if (type.kind != SemanticType::Class)
      return nullptr;
    const auto found = std::find_if(
        program.classInstances().begin(), program.classInstances().end(),
        [&](const auto &candidate) { return candidate.type == type; });
    return found == program.classInstances().end() ? nullptr : &*found;
  }

  // A field of `function`'s receiver class by its position, as a package
  // record names it.
  std::optional<SymbolId>
  recordedReceiverField(const MirFunctionInstance &function) const {
    const auto *owner = function.owner && !function.staticMember
                            ? program.findClassInstance(*function.owner)
                            : nullptr;
    if (owner == nullptr || !program.checkedPackageDefinition(function.id))
      return std::nullopt;
    std::istringstream fields(program.checkedPackageRetention(function.id));
    std::string field;
    while (fields >> field) {
      if (!field.starts_with("r:"))
        continue;
      std::size_t index = 0;
      const auto *end = field.data() + field.size();
      if (std::from_chars(field.data() + 2, end, index).ptr != end ||
          index >= owner->declaredFields.size())
        return std::nullopt;
      return owner->declaredFields[index].symbol;
    }
    return std::nullopt;
  }

  // What a checked package function's text result holds, from the record
  // its package wrote: unknown when it wrote none.
  TextSources packageReturnSources(const MirFunctionInstance &target) const {
    if (!program.checkedPackageDefinition(target.id))
      return {};
    std::istringstream fields(program.checkedPackageRetention(target.id));
    std::string field;
    while (fields >> field) {
      if (!field.starts_with("t:"))
        continue;
      TextSources result;
      if (field == "t:?")
        return result;
      result.known = true;
      std::istringstream indices(field.substr(2));
      std::string entry;
      while (std::getline(indices, entry, ',')) {
        const auto dot = entry.find('.');
        const std::string_view head = std::string_view(entry).substr(0, dot);
        const bool receiver = head == "r" && dot != std::string::npos;
        std::size_t parameter = 0;
        if (!receiver &&
            (std::from_chars(head.data(), head.data() + head.size(), parameter)
                     .ptr != head.data() + head.size() ||
             parameter >= target.parameterTypes.size()))
          return {};
        if (dot == std::string::npos) {
          result.parameters.insert(parameter);
          continue;
        }
        // A formal's text field, by its position in the formal's class.
        const std::string_view tail = std::string_view(entry).substr(dot + 1);
        std::size_t position = 0;
        const auto *owner = formalClass(target, parameter, receiver);
        if (std::from_chars(tail.data(), tail.data() + tail.size(), position)
                    .ptr != tail.data() + tail.size() ||
            owner == nullptr || position >= owner->declaredFields.size())
          return {};
        result.fields.insert({.receiver = receiver,
                              .parameter = parameter,
                              .field = owner->declaredFields[position].symbol});
      }
      return result;
    }
    return {};
  }

  // The instruction that produces `loan`: a Borrow or a Call.
  const MirInstruction *loanProducer(const MirBody &body,
                                     MirLoanId loan) const {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.loan == loan &&
            (instruction.kind == MirInstructionKind::Borrow ||
             instruction.kind == MirInstructionKind::Call))
          return &instruction;
    return nullptr;
  }

  // Whether `operand`, a call's receiver, is the enclosing method's own
  // receiver.
  bool ownReceiver(const MirBody &body, const MirOperand &operand) const {
    const MirOperand *current = &operand;
    for (std::size_t depth = 0;
         depth < 4 && current->kind == MirOperandKind::Value; ++depth) {
      const auto *producer = definition(body, current->value);
      if (producer == nullptr || producer->operands.size() != 1)
        return false;
      current = &producer->operands.front();
    }
    const auto *loan = current->kind == MirOperandKind::Loan
                           ? body.findLoan(current->loan)
                           : nullptr;
    const auto *place = body.findPlace(loan ? loan->source : current->place);
    return place != nullptr && place->root == MirPlaceRootKind::This &&
           place->projections.empty();
  }

  // The receiver payload that every reference return of `target` to a
  // nested text class designates: a payload reference binding of one of
  // its payload-enum fields, or another such accessor of its own receiver
  // (L-OWN-02 phase 3).
  std::optional<OwnerlessTextField>
  classReferenceRelay(const MirFunctionInstance &target,
                      std::size_t depth = 0) {
    const auto &type = target.returnType;
    if (depth > 4 || type.kind != SemanticType::Reference ||
        type.arguments.size() != 1 ||
        !nestedTextClass(program, type.arguments.front()) ||
        !fieldContractFunction(program, target))
      return std::nullopt;
    const TextBody callee{.body = target.body,
                          .types = target.parameterTypes,
                          .bindings = target.parameterBindings,
                          .fieldContracts = &target};
    std::optional<OwnerlessTextField> result;
    bool returned = false;
    for (const auto &block : target.body.blocks) {
      if (block.terminator.kind != MirTerminatorKind::Return)
        continue;
      returned = true;
      std::optional<OwnerlessTextField> entry;
      std::optional<MirLoanId> loan = block.terminator.returnLoan;
      for (std::size_t step = 0; loan && step < 4 && !entry; ++step) {
        const auto *producer = loanProducer(target.body, *loan);
        if (producer == nullptr)
          break;
        if (producer->kind == MirInstructionKind::Call) {
          const auto *inner =
              producer->functionTarget
                  ? program.findFunctionInstance(*producer->functionTarget)
                  : nullptr;
          if (inner != nullptr && producer->receiver &&
              ownReceiver(target.body, *producer->receiver))
            entry = classReferenceRelay(*inner, depth + 1);
          break;
        }
        const auto &operand = producer->operands.front();
        if (operand.kind == MirOperandKind::Loan) {
          loan = operand.loan;
          continue;
        }
        const auto *place = target.body.findPlace(operand.place);
        const auto *extract = place && place->root == MirPlaceRootKind::Value &&
                                      place->projections.empty()
                                  ? definition(target.body, place->value)
                                  : nullptr;
        if (const auto field = extract
                                   ? contractPayloadExtraction(callee, *extract)
                                   : std::nullopt;
            field && field->receiver)
          entry = field;
        else if (extract != nullptr &&
                 extract->kind == MirInstructionKind::Compute &&
                 extract->operation == MirOperation::PayloadExtract &&
                 extract->operands.size() == 1 && extract->enumVariant &&
                 extract->payloadIndex)
          entry = classPayloadExtraction(callee, *extract);
        break;
      }
      if (!entry || (result && *result != *entry))
        return std::nullopt;
      result = entry;
    }
    return returned ? result : std::nullopt;
  }

  // The contract payload of a nested text class that `instruction`, a
  // payload extraction from a formal's or the receiver's payload-enum field,
  // extracts.
  std::optional<OwnerlessTextField>
  classPayloadExtraction(const TextBody &context,
                         const MirInstruction &instruction) const {
    const auto &subject = instruction.operands.front();
    const auto *loan = subject.kind == MirOperandKind::Loan
                           ? context.body.findLoan(subject.loan)
                           : nullptr;
    const auto *place =
        subject.kind == MirOperandKind::Value
            ? nullptr
            : context.body.findPlace(loan ? loan->source : subject.place);
    auto formal = place ? contractPlace(context, *place, true) : std::nullopt;
    const auto *enumeration = program.findPayloadEnum(subject.type);
    if (!formal || formal->field == 0 || enumeration == nullptr ||
        *instruction.enumVariant >= enumeration->variants.size())
      return std::nullopt;
    const auto &variant = enumeration->variants[*instruction.enumVariant];
    if (*instruction.payloadIndex >= variant.payloadSymbols.size() ||
        *instruction.payloadIndex >= variant.payloadTypes.size() ||
        !nestedTextClass(program,
                         variant.payloadTypes[*instruction.payloadIndex]))
      return std::nullopt;
    formal->payload = variant.payloadSymbols[*instruction.payloadIndex];
    return formal;
  }

  // The contract prefix that `place`, rooted at a call's returned reference
  // to a nested text class, reads under: the call's receiver or argument at
  // the callee's relayed payload.
  std::optional<TextSources> classReferenceSources(const TextBody &context,
                                                   const MirPlace &place) {
    if (place.root != MirPlaceRootKind::Loan)
      return std::nullopt;
    const MirInstruction *call = nullptr;
    std::optional<MirLoanId> loan = place.loan;
    for (std::size_t step = 0; loan && step < 4 && call == nullptr; ++step) {
      const auto *producer = loanProducer(context.body, *loan);
      if (producer == nullptr)
        return std::nullopt;
      if (producer->kind == MirInstructionKind::Call)
        call = producer;
      else if (producer->operands.size() == 1 &&
               producer->operands.front().kind == MirOperandKind::Loan)
        loan = producer->operands.front().loan;
      else
        return std::nullopt;
    }
    const auto *target =
        call != nullptr && call->functionTarget
            ? program.findFunctionInstance(*call->functionTarget)
            : nullptr;
    const auto relay =
        target != nullptr ? classReferenceRelay(*target) : std::nullopt;
    if (!relay)
      return std::nullopt;
    const MirOperand *origin =
        relay->receiver ? (call->receiver ? &*call->receiver : nullptr)
        : relay->parameter < call->operands.size()
            ? &call->operands[relay->parameter]
            : nullptr;
    if (origin == nullptr)
      return TextSources{};
    return heldFieldSources(context, *origin, relay->field, relay->payload);
  }

  // The text a source call returns, or that its returned reference
  // designates, in terms of this call's arguments and receiver. Under its
  // field contracts a callee may return a formal's or the receiver's text
  // field (L-OWN-02): the result holds what that argument or receiver holds
  // there.
  TextSources
  callResultSources(const TextBody &context, const MirInstruction &instruction,
                    std::set<std::pair<bool, std::size_t>> &active) {
    const auto *target =
        instruction.functionTarget
            ? program.findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    if (!target || !program.definedFunction(*target))
      return {};
    const auto returned = returnSources(*target);
    TextSources answer{.known = returned.known};
    for (const auto parameter : returned.parameters) {
      if (parameter >= instruction.operands.size()) {
        answer.known = false;
        continue;
      }
      answer.join(sources(context, instruction.operands[parameter], active));
    }
    for (const auto &field : returned.fields) {
      const MirOperand *origin =
          field.receiver
              ? (instruction.receiver ? &*instruction.receiver : nullptr)
          : field.parameter < instruction.operands.size()
              ? &instruction.operands[field.parameter]
              : nullptr;
      if (origin == nullptr) {
        answer.known = false;
        continue;
      }
      answer.join(
          heldFieldSources(context, *origin, field.field, field.payload));
    }
    return answer;
  }

  // The loan that a Borrow producing `loan` reborrows, if any.
  const MirLoanId *forwardedLoan(const MirBody &body, MirLoanId loan) const {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::Borrow &&
            instruction.loan == loan && instruction.operands.size() == 1 &&
            instruction.operands.front().kind == MirOperandKind::Loan)
          return &instruction.operands.front().loan;
    return nullptr;
  }

  // The source call whose returned reference to text `loan` holds.
  const MirInstruction *textReferenceCall(const MirBody &body,
                                          MirLoanId loan) const {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Call ||
            instruction.loan != loan || !instruction.functionTarget)
          continue;
        const auto *target =
            program.findFunctionInstance(*instruction.functionTarget);
        if (target == nullptr)
          return nullptr;
        const auto &type = target->returnType;
        return type.kind == SemanticType::Reference &&
                       type.arguments.size() == 1 &&
                       textType(type.arguments.front())
                   ? &instruction
                   : nullptr;
      }
    return nullptr;
  }

  // The statically dispatched call to a non-virtual source accessor whose
  // returned reference `loan` holds, and that call's receiver operand
  // (through its CallInput staging).
  std::pair<const MirInstruction *, const MirOperand *>
  accessorCall(const MirBody &body, MirLoanId loan) const {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Call ||
            instruction.loan != loan)
          continue;
        const auto *target =
            instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (target == nullptr || !instruction.receiver ||
            instruction.dispatch != CallDispatch::Static ||
            target->virtualMethod ||
            target->definitionKind != MirDefinitionKind::Source)
          return {};
        const MirOperand *receiver = &*instruction.receiver;
        if (receiver->kind == MirOperandKind::Value)
          if (const auto *input = definition(body, receiver->value);
              input != nullptr &&
              input->kind == MirInstructionKind::CallInput &&
              input->operands.size() == 1)
            receiver = &input->operands.front();
        return {&instruction, receiver};
      }
    return {};
  }

  // The place `operand` addresses, through the loan holding it.
  const MirPlace *addressedPlace(const MirBody &body,
                                 const MirOperand &operand) const {
    if (operand.kind == MirOperandKind::Value)
      return nullptr;
    const auto *loan = operand.kind == MirOperandKind::Loan
                           ? body.findLoan(operand.loan)
                           : nullptr;
    return body.findPlace(loan ? loan->source : operand.place);
  }

  // The one field of its own receiver that `place`, rooted at an accessor
  // call's returned reference in `body`, designates.
  std::optional<SymbolId>
  accessorResultField(const MirBody &body, const MirPlace &place,
                      std::vector<const MirFunctionInstance *> &visiting,
                      const MirPlace **receiver = nullptr) const {
    const auto fields = accessorResultFields(body, place, visiting, receiver);
    return fields && fields->size() == 1 ? std::optional{fields->front()}
                                         : std::nullopt;
  }

  // The fields of its own receiver that `place`, rooted at an accessor call's
  // returned reference in `body`, designates, sorted: each return of the
  // accessor borrows `this.field`, or the result of another such accessor
  // called on its own receiver.
  std::optional<std::vector<SymbolId>>
  accessorResultFields(const MirBody &body, const MirPlace &place,
                       std::vector<const MirFunctionInstance *> &visiting,
                       const MirPlace **receiver = nullptr) const {
    if (place.root != MirPlaceRootKind::Loan || !place.projections.empty())
      return std::nullopt;
    const auto [call, held] = accessorCall(body, place.loan);
    const auto *self = held ? addressedPlace(body, *held) : nullptr;
    const auto *target =
        call ? program.findFunctionInstance(*call->functionTarget) : nullptr;
    if (self == nullptr || target == nullptr ||
        target->returnType.kind != SemanticType::Reference ||
        std::find(visiting.begin(), visiting.end(), target) != visiting.end())
      return std::nullopt;
    if (receiver != nullptr)
      *receiver = self;
    visiting.push_back(target);
    std::vector<SymbolId> result;
    bool valid = true;
    bool returned = false;
    for (const auto &block : target->body.blocks) {
      const auto &terminator = block.terminator;
      if (terminator.kind != MirTerminatorKind::Return)
        continue;
      returned = true;
      std::optional<std::vector<SymbolId>> fields;
      MirLoanId loan =
          terminator.value && terminator.value->kind == MirOperandKind::Loan
              ? terminator.value->loan
              : 0;
      for (std::size_t depth = 0;
           loan != 0 && depth < target->body.loans.size(); ++depth) {
        const auto *forwarded = forwardedLoan(target->body, loan);
        if (forwarded == nullptr)
          break;
        loan = *forwarded;
      }
      const auto *record = target->body.findLoan(loan);
      const auto *source =
          record ? target->body.findPlace(record->source) : nullptr;
      if (source != nullptr && source->root == MirPlaceRootKind::This &&
          source->projections.size() == 1 &&
          source->projections.front().kind == MirProjectionKind::Field) {
        fields = std::vector{source->projections.front().field};
      } else if (source != nullptr) {
        const MirPlace *inner = nullptr;
        fields = accessorResultFields(target->body, *source, visiting, &inner);
        if (inner == nullptr || inner->root != MirPlaceRootKind::This ||
            !inner->projections.empty())
          fields.reset();
      }
      if (!fields) {
        valid = false;
        break;
      }
      result.insert(result.end(), fields->begin(), fields->end());
    }
    visiting.pop_back();
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return valid && returned ? std::optional{std::move(result)} : std::nullopt;
  }

  // A conditional's result: each branch initializes the same temporary before
  // the read. It is known when every initializing operand is; any other write,
  // or a mutable borrow of the temporary, leaves it unknown.
  TextSources temporarySources(const TextBody &context, const MirPlace &place,
                               std::set<std::pair<bool, std::size_t>> &active) {
    if (!activeTemporaries.insert(place.temporary).second)
      return {};
    const auto same = [&](const MirPlace *candidate) {
      return candidate && candidate->root == MirPlaceRootKind::Temporary &&
             candidate->temporary == place.temporary;
    };
    TextSources answer{.known = true};
    bool initialized = false;
    for (const auto &block : context.body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *destination =
            instruction.destination
                ? context.body.findPlace(*instruction.destination)
                : nullptr;
        if (same(destination)) {
          if (instruction.kind != MirInstructionKind::Initialize ||
              !destination->projections.empty() ||
              instruction.operands.size() != 1) {
            answer.known = false;
          } else {
            initialized = true;
            const auto source =
                sources(context, instruction.operands.front(), active);
            answer.known = answer.known && source.known;
            answer.parameters.insert(source.parameters.begin(),
                                     source.parameters.end());
            answer.fields.insert(source.fields.begin(), source.fields.end());
          }
        }
        for (const auto &input : instruction.operands)
          if (input.kind == MirOperandKind::BorrowWrite &&
              same(context.body.findPlace(input.place)))
            answer.known = false;
      }
    activeTemporaries.erase(place.temporary);
    answer.known = answer.known && initialized;
    return answer;
  }

  // A block parameter joins its incoming edge arguments: it is known when
  // every incoming argument is, and depends on each one's parameters.
  TextSources joinSources(const TextBody &context, MirValueId id,
                          std::set<std::pair<bool, std::size_t>> &active) {
    const auto *value = context.body.findValue(id);
    const auto *block = value && value->definition == 0
                            ? context.body.findBlock(value->definitionBlock)
                            : nullptr;
    if (!block)
      return {};
    const auto parameter =
        std::find_if(block->parameters.begin(), block->parameters.end(),
                     [&](const MirBlockParameter &candidate) {
                       return candidate.value == id;
                     });
    if (parameter == block->parameters.end())
      return {};
    const auto index =
        static_cast<std::size_t>(parameter - block->parameters.begin());
    TextSources answer{.known = true};
    bool incoming = false;
    const auto edge = [&](MirBlockId target,
                          const std::vector<MirOperand> &arguments) {
      if (target != block->id)
        return;
      incoming = true;
      if (index >= arguments.size()) {
        answer.known = false;
        return;
      }
      const auto source = sources(context, arguments[index], active);
      answer.known = answer.known && source.known;
      answer.parameters.insert(source.parameters.begin(),
                               source.parameters.end());
      answer.fields.insert(source.fields.begin(), source.fields.end());
    };
    for (const auto &predecessor : context.body.blocks) {
      edge(predecessor.terminator.target,
           predecessor.terminator.targetArguments);
      edge(predecessor.terminator.elseTarget,
           predecessor.terminator.elseArguments);
      for (const auto &target : predecessor.terminator.switchTargets)
        edge(target.target, target.arguments);
    }
    answer.known = answer.known && incoming;
    return answer;
  }

  TextSources sources(const TextBody &context, const MirOperand &operand) {
    std::set<std::pair<bool, std::size_t>> active;
    return sources(context, operand, active);
  }

  // What a source function's text result may hold, in terms of its own
  // formals and their text fields: the least fixpoint over the returns of
  // each set of mutually recursive functions. A call to a function whose
  // returns are being evaluated reads its current summary through the
  // call's arguments, so a recursive call that permutes formals reaches every
  // formal that some depth of the recursion returns. The first function of a
  // recursive set to be evaluated evaluates its returns again, together with
  // one evaluation of each other member, until no summary of the set grows,
  // and then completes them all.
  TextSources returnSources(const MirFunctionInstance &target) {
    if (target.definitionKind != MirDefinitionKind::Source)
      return packageReturnSources(target);
    const auto index =
        static_cast<std::size_t>(&target - program.functionInstances().data());
    auto &summary = returnSummaries[index];
    if (summary.complete)
      return summary.sources;
    if (summary.depth != 0 || summary.provisional) {
      readDepth = std::min(readDepth, summary.depth != 0 ? summary.depth
                                                         : summary.lowestRead);
      return summary.sources;
    }
    // The summary depends on the target alone, not on the body that first
    // needed it.
    auto temporaries = std::exchange(activeTemporaries, {});
    const auto outerReadDepth = readDepth;
    const bool outerGrew = provisionalGrew;
    summary.depth = ++returnDepth;
    const TextBody callee{.body = target.body,
                          .types = target.parameterTypes,
                          .bindings = target.parameterBindings,
                          .fieldContracts =
                              fieldContractFunction(program, target) ? &target
                                                                     : nullptr};
    for (;;) {
      const auto mark = provisionalSummaries.size();
      readDepth = std::numeric_limits<std::size_t>::max();
      provisionalGrew = false;
      auto next = summary.sources;
      bool sawReturn = false;
      for (const auto &block : target.body.blocks)
        if (block.terminator.kind == MirTerminatorKind::Return &&
            block.terminator.value) {
          sawReturn = true;
          next.join(sources(callee, *block.terminator.value));
        }
      next.known = next.known && sawReturn;
      const bool grew = next != summary.sources;
      summary.sources = std::move(next);
      if (readDepth < summary.depth) {
        // A lower evaluation completes this summary, and those computed
        // here, which now depend on what this one depends on.
        for (auto entry = mark; entry < provisionalSummaries.size(); ++entry)
          returnSummaries[provisionalSummaries[entry]].lowestRead = readDepth;
        summary.provisional = true;
        summary.lowestRead = readDepth;
        provisionalSummaries.push_back(index);
        provisionalGrew = outerGrew || provisionalGrew || grew;
        break;
      }
      // Each provisional summary computed in this pass depends on this one:
      // a pass in which none grew completes them all.
      const bool again = grew || provisionalGrew;
      for (auto entry = mark; entry < provisionalSummaries.size(); ++entry) {
        auto &member = returnSummaries[provisionalSummaries[entry]];
        member.provisional = false;
        member.complete = !again;
      }
      provisionalSummaries.resize(mark);
      if (!again) {
        summary.complete = true;
        provisionalGrew = outerGrew;
        break;
      }
    }
    --returnDepth;
    summary.depth = 0;
    readDepth = std::min(outerReadDepth, readDepth);
    activeTemporaries = std::move(temporaries);
    return summary.sources;
  }

  // A payload-enum field initialized by a payload construction stores each
  // of its text payloads. A formal that alone fills one, in a field the
  // constructor never reads back through `this`, may be published at the
  // path to that payload.
  using FieldUses = std::map<std::pair<std::size_t, SymbolId>, std::size_t>;
  // A formal's text field that alone fills `path`, as its source names it.
  static void noteFieldRelay(const TextSources &source, bool exclusive,
                             TextFieldPath path, InitializerTextInputs &inputs,
                             FieldUses &fieldUses) {
    for (const auto &field : source.fields)
      if (!field.receiver && field.payload == 0)
        ++fieldUses[{field.parameter, field.field}];
    if (exclusive && source.known && source.parameters.empty() &&
        source.fields.size() == 1 && !source.fields.begin()->receiver &&
        source.fields.begin()->payload == 0)
      inputs.fieldRelays.emplace(std::pair{source.fields.begin()->parameter,
                                           source.fields.begin()->field},
                                 std::move(path));
  }

  // The receiver field that every return of `function` moves or loads
  // whole, as an accessor of a nested value does.
  std::optional<SymbolId>
  returnedReceiverField(const MirFunctionInstance &function) const {
    if (function.definitionKind != MirDefinitionKind::Source)
      return recordedReceiverField(function);
    std::optional<SymbolId> field;
    for (const auto &block : function.body.blocks) {
      if (block.terminator.kind != MirTerminatorKind::Return)
        continue;
      const auto &value = block.terminator.value;
      const auto *producer = value && value->kind == MirOperandKind::Value
                                 ? definition(function.body, value->value)
                                 : nullptr;
      if (producer == nullptr || producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::Move &&
           producer->kind != MirInstructionKind::Load))
        return std::nullopt;
      const auto &read = producer->operands.front();
      const auto *place =
          read.kind == MirOperandKind::Copy || read.kind == MirOperandKind::Move
              ? function.body.findPlace(read.place)
              : nullptr;
      if (place == nullptr || place->root != MirPlaceRootKind::This ||
          place->projections.size() != 1 ||
          place->projections.front().kind != MirProjectionKind::Field ||
          (field && *field != place->projections.front().field))
        return std::nullopt;
      field = place->projections.front().field;
    }
    return field;
  }

  // The class formal and its field that `operand` passes on whole: a read
  // of `formal.field`, or an accessor of the exact formal returning it.
  std::optional<std::pair<std::size_t, SymbolId>>
  classFieldSource(const TextBody &context, const MirOperand &operand) const {
    const MirOperand *current = &operand;
    for (std::size_t depth = 0;
         depth < 4 && current->kind == MirOperandKind::Value; ++depth) {
      const auto *producer = definition(context.body, current->value);
      if (producer == nullptr)
        return std::nullopt;
      if (producer->kind == MirInstructionKind::Call) {
        const auto *target =
            producer->functionTarget
                ? program.findFunctionInstance(*producer->functionTarget)
                : nullptr;
        const auto field =
            target != nullptr ? returnedReceiverField(*target) : std::nullopt;
        const auto formal = field && producer->receiver
                                ? exactClassFormal(context, *producer->receiver)
                                : std::nullopt;
        return formal ? std::optional{std::pair{*formal, *field}}
                      : std::nullopt;
      }
      if (producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::CallInput &&
           producer->kind != MirInstructionKind::Load &&
           producer->kind != MirInstructionKind::Move))
        return std::nullopt;
      current = &producer->operands.front();
    }
    const auto *place = current->kind == MirOperandKind::Copy ||
                                current->kind == MirOperandKind::Move
                            ? context.body.findPlace(current->place)
                            : nullptr;
    if (place == nullptr || place->root != MirPlaceRootKind::Binding ||
        place->capture != 0 || place->projections.size() != 1 ||
        place->projections.front().kind != MirProjectionKind::Field)
      return std::nullopt;
    const auto found = std::find(context.bindings.begin(),
                                 context.bindings.end(), place->binding);
    const auto index =
        static_cast<std::size_t>(found - context.bindings.begin());
    if (found == context.bindings.end() || index >= context.types.size() ||
        context.types[index].kind != SemanticType::Class)
      return std::nullopt;
    return std::pair{index, place->projections.front().field};
  }

  // A class formal that `operand` passes on whole, of the stored `type`,
  // alone fills `path`: its argument's text paths nest there.
  void noteWholeRelay(const TextBody &context, const MirOperand &operand,
                      const SemanticType &type, bool exclusive,
                      TextFieldPath path, InitializerTextInputs &inputs,
                      FieldUses &fieldUses) const {
    if (!nestedTextClass(program, type))
      return;
    const auto formal = exactClassFormal(context, operand);
    if (!formal || context.types[*formal] != type) {
      // A class field of a formal, read directly or through an accessor,
      // stored whole re-roots the paths through that field.
      if (const auto source = classFieldSource(context, operand)) {
        ++fieldUses[{source->first, source->second}];
        if (exclusive)
          inputs.fieldRelays.emplace(*source, std::move(path));
      }
      return;
    }
    ++fieldUses[{*formal, 0}];
    if (!exclusive)
      return;
    inputs.fieldRelays.emplace(std::pair{*formal, SymbolId{0}},
                               std::move(path));
  }

  void payloadInitializerTextInputs(
      const TextBody &context, const MirConstructorInitializer &initializer,
      InitializerTextInputs &inputs, std::map<std::size_t, std::size_t> &uses,
      FieldUses &fieldUses) {
    const auto found = std::find_if(
        context.body.values.begin(), context.body.values.end(),
        [&](const auto &value) {
          return value.sourceValue == initializer.arguments.front() &&
                 value.info.type == initializer.targetType;
        });
    const auto *producer = found == context.body.values.end()
                               ? nullptr
                               : definition(context.body, found->id);
    const auto *enumeration = program.findPayloadEnum(initializer.targetType);
    if (producer == nullptr || enumeration == nullptr ||
        producer->kind != MirInstructionKind::Compute ||
        producer->operation != MirOperation::PayloadConstruct ||
        !producer->enumVariant ||
        *producer->enumVariant >= enumeration->variants.size())
      return;
    const auto &variant = enumeration->variants[*producer->enumVariant];
    const bool readBack = std::any_of(
        context.body.places.begin(), context.body.places.end(),
        [&](const MirPlace &place) {
          return place.root == MirPlaceRootKind::This &&
                 (place.projections.empty() ||
                  (place.projections.front().kind == MirProjectionKind::Field &&
                   place.projections.front().field == initializer.field)) &&
                 readsPlace(context.body, place.id);
        });
    for (std::size_t index = 0; index < variant.payloadTypes.size() &&
                                index < producer->operands.size();
         ++index) {
      // A class formal stored whole as the payload nests its text paths.
      if (variant.payloadTypes[index].kind == SemanticType::Class) {
        if (initializer.field != 0 && index < variant.payloadSymbols.size())
          noteWholeRelay(
              context, producer->operands[index], variant.payloadTypes[index],
              !readBack,
              TextFieldPath{initializer.field, variant.payloadSymbols[index]},
              inputs, fieldUses);
        continue;
      }
      if (!textType(variant.payloadTypes[index]))
        continue;
      const auto source = sources(context, producer->operands[index]);
      inputs.requirements.insert(source.parameters.begin(),
                                 source.parameters.end());
      for (const auto parameter : source.parameters)
        ++uses[parameter];
      // A static text payload publishes nothing (L-OWN-02).
      if (variant.staticTextPayload(index)) {
        for (const auto &field : source.fields)
          if (!field.receiver && field.payload == 0)
            ++fieldUses[{field.parameter, field.field}];
        continue;
      }
      if (source.known && source.parameters.size() == 1 && !readBack &&
          initializer.field != 0 && index < variant.payloadSymbols.size())
        inputs.fields.emplace(
            *source.parameters.begin(),
            TextFieldPath{initializer.field, variant.payloadSymbols[index]});
      if (initializer.field != 0 && index < variant.payloadSymbols.size())
        noteFieldRelay(
            source, !readBack,
            TextFieldPath{initializer.field, variant.payloadSymbols[index]},
            inputs, fieldUses);
    }
  }

  // Whether any instruction or loan reads `place`, other than writing it.
  static bool readsPlace(const MirBody &body, MirPlaceId place) {
    const auto reads = [&](const MirOperand &operand) {
      return (operand.kind != MirOperandKind::Value &&
              operand.kind != MirOperandKind::Constant &&
              operand.kind != MirOperandKind::Loan && operand.place == place);
    };
    for (const auto &loan : body.loans)
      if (loan.source == place)
        return true;
    for (const auto &block : body.blocks) {
      for (const auto &instruction : block.instructions) {
        if (std::any_of(instruction.operands.begin(),
                        instruction.operands.end(), reads) ||
            (instruction.receiver && reads(*instruction.receiver)))
          return true;
      }
      if (block.terminator.value && reads(*block.terminator.value))
        return true;
    }
    return false;
  }

  const MirCarrierFlow &carriers(const MirBody &body) {
    auto [flow, fresh] = retainingInputFlows.try_emplace(&body);
    if (fresh)
      flow->second = carrierAnalysis.flow(body);
    return flow->second;
  }

  const MirRetainingStoreEffects &
  retainedBy(const MirFunctionInstance &target) {
    auto [effect, fresh] = retainingWrites.try_emplace(target.id);
    if (fresh)
      effect->second = carrierAnalysis.retainingStores(target.id);
    return effect->second;
  }

  // One input of a function or constructor; parameter zero is the receiver.
  struct KeptInput {
    HirFunctionInstanceId function = 0;
    HirConstructorInstanceId constructor = 0;
    std::size_t parameter = 0;
    auto operator<=>(const KeptInput &) const = default;
  };
  // Whether the input may be left somewhere that outlives the call, and whether
  // the result, or a constructor's new object, may hold it.
  struct Followed {
    bool kept = false;
    bool result = false;
  };
  std::map<KeptInput, Followed> keptInputs;
  std::set<KeptInput> keptInputsActive;
  // Whether the answer being derived assumed one for an input still in
  // progress.
  bool keptInputAssumed = false;

  Followed follow(const KeptInput &input) {
    if (const auto known = keptInputs.find(input); known != keptInputs.end())
      return known->second;
    // A recursive call leaves the input nowhere that the rest of the body does
    // not, but that answer is only final once the body's is.
    if (!keptInputsActive.insert(input).second) {
      keptInputAssumed = true;
      return {.result = true};
    }
    const bool outer = std::exchange(keptInputAssumed, false);
    const auto followed = followInput(input);
    keptInputsActive.erase(input);
    // An answer that assumed nothing is final wherever it was asked.
    if (!keptInputAssumed || keptInputsActive.empty())
      keptInputs.emplace(input, followed);
    keptInputAssumed = outer || keptInputAssumed;
    return followed;
  }

  // What a checked package function's record says of an input, as
  // `followRecord` wrote it: `k:` the inputs it may keep, `h:` those its
  // result may hold, zero being the receiver.
  std::optional<Followed> recordedFollow(const MirFunctionInstance &function,
                                         std::size_t parameter) const {
    std::istringstream fields(program.checkedPackageRetention(function.id));
    std::optional<std::set<std::size_t>> kept, held;
    std::string field;
    const auto parse = [&](std::string_view list) {
      std::optional<std::set<std::size_t>> result{std::in_place};
      while (!list.empty()) {
        const auto comma = list.find(',');
        const auto entry = list.substr(0, comma);
        std::size_t index = 0;
        if (std::from_chars(entry.data(), entry.data() + entry.size(), index)
                .ptr != entry.data() + entry.size())
          return std::optional<std::set<std::size_t>>{};
        result->insert(index);
        list = comma == std::string_view::npos ? std::string_view{}
                                               : list.substr(comma + 1);
      }
      return result;
    };
    while (fields >> field) {
      if (field.starts_with("k:"))
        kept = parse(std::string_view(field).substr(2));
      else if (field.starts_with("h:"))
        held = parse(std::string_view(field).substr(2));
    }
    if (!kept || !held)
      return std::nullopt;
    return Followed{.kept = kept->contains(parameter),
                    .result = held->contains(parameter)};
  }

  Followed followInput(const KeptInput &input) {
    constexpr Followed unknown{.kept = true, .result = true};
    const auto *function =
        input.function ? program.findFunctionInstance(input.function) : nullptr;
    const auto *constructor =
        input.constructor ? program.findConstructorInstance(input.constructor)
                          : nullptr;
    const auto answers = mir_detail::BodyAnswers::read(
        constructor && program.packageConstructor(constructor->id)
            ? *program.packageConstructor(constructor->id)
        : function ? program.checkedPackageRetention(function->id)
                   : std::string());
    if (constructor && program.packageConstructor(constructor->id))
      // A package's writes only the new object.
      return {.kept =
                  answers && answers->keeps(input.parameter, true, false,
                                            mir_detail::KeptInputs::everywhere),
              .result = true};
    if (function && program.checkedPackageDefinition(function->id))
      if (const auto recorded = recordedFollow(*function, input.parameter))
        return *recorded;
    if (answers)
      return {.kept = answers->keeps(input.parameter, true, false,
                                     mir_detail::KeptInputs::everywhere),
              .result = true};
    if ((!function && !constructor) ||
        (function ? function->definitionKind : constructor->definitionKind) !=
            MirDefinitionKind::Source ||
        (function && function->linkage != LanguageLinkage::Gti))
      return unknown;
    const auto &body = function ? function->body : constructor->body;
    const auto &bindings =
        function ? function->parameterBindings : constructor->parameterBindings;
    const auto &types =
        function ? function->parameterTypes : constructor->parameterTypes;
    if (bindings.size() != types.size() || input.parameter > bindings.size())
      return unknown;
    if (function && program.checkedPackageDefinition(function->id)) {
      const auto &effects = retainedBy(*function);
      return {.kept =
                  !effects.complete ||
                  std::any_of(effects.effects.begin(), effects.effects.end(),
                              [](const auto &effect) {
                                return effect.source != effect.destination;
                              }),
              .result = true};
    }
    const auto holds = [&](const SemanticType &type) {
      return storesText(type, true);
    };
    std::set<MirCarrierRoot> roots;
    std::set<MirValueId> values;
    if (input.parameter == 0)
      roots.insert({MirPlaceRootKind::This, 0});
    else
      roots.insert({MirPlaceRootKind::Binding, bindings[input.parameter - 1]});
    const auto placeHolds = [&](const auto &self, const auto &loanSelf,
                                MirPlaceId id, std::size_t depth) -> bool {
      const auto *place = body.findPlace(id);
      if (!place || depth > body.loans.size() + 1)
        return true;
      switch (place->root) {
      case MirPlaceRootKind::Binding:
        return roots.contains({MirPlaceRootKind::Binding, place->binding});
      case MirPlaceRootKind::This:
        return roots.contains({MirPlaceRootKind::This, 0});
      case MirPlaceRootKind::Temporary:
        return roots.contains({MirPlaceRootKind::Temporary, place->temporary});
      case MirPlaceRootKind::Value:
        return values.contains(place->value);
      case MirPlaceRootKind::Loan:
        return loanSelf(self, loanSelf, place->loan, depth + 1);
      case MirPlaceRootKind::Symbol:
        return false;
      }
      return true;
    };
    const auto loanHolds = [&](const auto &places, const auto &self,
                               MirLoanId id, std::size_t depth) -> bool {
      const auto *loan = body.findLoan(id);
      if (!loan || depth > body.loans.size() + 1)
        return true;
      return places(places, self, loan->source, depth + 1) ||
             (loan->parent && self(places, self, loan->parent, depth + 1)) ||
             (loan->storedDependency &&
              self(places, self, loan->storedDependency, depth + 1)) ||
             std::any_of(loan->additionalDependencies.begin(),
                         loan->additionalDependencies.end(),
                         [&](const auto &part) {
                           return places(places, self, part.source, depth + 1);
                         });
    };
    const auto carries = [&](const MirOperand &operand) {
      if (operand.kind == MirOperandKind::Constant)
        return false;
      if (operand.loan && loanHolds(placeHolds, loanHolds, operand.loan, 0))
        return true;
      if (operand.place)
        return placeHolds(placeHolds, loanHolds, operand.place, 0);
      return operand.kind == MirOperandKind::Value &&
             values.contains(operand.value);
    };
    bool changed = true;
    const auto add = [&](auto &set, auto value) {
      if (set.insert(value).second)
        changed = true;
    };
    // Follow text put in this body's own storage; anything else keeps it.
    const auto put = [&](MirPlaceId id) {
      const auto *place = body.findPlace(id);
      if (!place || place->capture)
        return false;
      if (!holds(place->type))
        return true;
      for (const auto &projection : place->projections)
        if (projection.kind != MirProjectionKind::Field &&
            projection.kind != MirProjectionKind::Index)
          return false;
      if (place->root == MirPlaceRootKind::Temporary) {
        add(roots,
            MirCarrierRoot{MirPlaceRootKind::Temporary, place->temporary});
        return true;
      }
      // A constructor's object is its result.
      if (place->root == MirPlaceRootKind::This && constructor) {
        add(roots, MirCarrierRoot{MirPlaceRootKind::This, 0});
        return true;
      }
      if (place->root != MirPlaceRootKind::Binding)
        return false;
      for (std::size_t index = 0; index < bindings.size(); ++index)
        if (bindings[index] == place->binding &&
            types[index].kind == SemanticType::Reference)
          return false;
      for (const auto &other : body.places)
        if (other.root == MirPlaceRootKind::Binding &&
            other.binding == place->binding && other.projections.empty() &&
            other.type.kind == SemanticType::Reference)
          return false;
      add(roots, MirCarrierRoot{MirPlaceRootKind::Binding, place->binding});
      return true;
    };
    while (changed) {
      changed = false;
      for (const auto &block : body.blocks) {
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone)
            continue;
          if ((!instruction.receiver || !carries(*instruction.receiver)) &&
              std::none_of(instruction.operands.begin(),
                           instruction.operands.end(), carries))
            continue;
          bool holding = true;
          switch (instruction.kind) {
          case MirInstructionKind::Initialize:
          case MirInstructionKind::Assign:
          case MirInstructionKind::Modify:
            if (!instruction.destination || !put(*instruction.destination))
              return unknown;
            break;
          case MirInstructionKind::Compute:
          case MirInstructionKind::Load:
          case MirInstructionKind::Move:
          case MirInstructionKind::Borrow:
          case MirInstructionKind::ActivateBorrow:
          case MirInstructionKind::EndBorrow:
          case MirInstructionKind::CallInput:
          case MirInstructionKind::Drop:
          case MirInstructionKind::CleanupBeforeAssign:
          case MirInstructionKind::Lifecycle:
            if (instruction.destination && !put(*instruction.destination))
              return unknown;
            break;
          case MirInstructionKind::Construct:
            if (instruction.constructorTarget) {
              holding = false;
              for (std::size_t index = 0; index < instruction.operands.size();
                   ++index)
                if (carries(instruction.operands[index])) {
                  const auto part = follow(
                      KeptInput{.constructor = *instruction.constructorTarget,
                                .parameter = index + 1});
                  if (part.kept)
                    return unknown;
                  holding = holding || part.result;
                }
            }
            if (holding && instruction.destination &&
                !put(*instruction.destination))
              return unknown;
            break;
          case MirInstructionKind::Call: {
            // What a virtual call or a function value reaches keeps no text.
            if (instruction.dispatch == CallDispatch::Virtual ||
                instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke)
              break;
            if (!instruction.functionTarget) {
              const auto writes = effects(instruction);
              if (instruction.intrinsic == IntrinsicKind::None ||
                  writes.writesPlace || writes.writesUnknownMemory ||
                  writes.invokesUserCode || writes.invokesRuntime)
                return unknown;
              break;
            }
            const auto target = *instruction.functionTarget;
            bool kept = false;
            holding = false;
            const auto part = [&](const MirOperand &operand,
                                  std::size_t parameter) {
              if (!carries(operand))
                return;
              const auto followed =
                  follow(KeptInput{.function = target, .parameter = parameter});
              kept = kept || followed.kept;
              holding = holding || followed.result;
            };
            if (instruction.receiver)
              part(*instruction.receiver, 0);
            for (std::size_t index = 0; index < instruction.operands.size();
                 ++index)
              part(instruction.operands[index], index + 1);
            if (!kept)
              break;
            // The callee may keep it only in what this body lends it.
            const auto *callee = program.findFunctionInstance(target);
            if (!callee || !retainedBy(*callee).complete)
              return unknown;
            for (const auto &effect : retainedBy(*callee).effects) {
              const auto index = mirRetainingParameterIndex(
                  callee->body, callee->parameterTypes,
                  callee->parameterBindings, effect.destination);
              const auto *destination =
                  effect.destination.kind == MirPlaceRootKind::This
                      ? (instruction.receiver ? &*instruction.receiver
                                              : nullptr)
                  : index && *index < instruction.operands.size()
                      ? &instruction.operands[*index]
                      : nullptr;
              const auto *stage =
                  destination && destination->kind == MirOperandKind::Value &&
                          !destination->place
                      ? definition(body, destination->value)
                      : nullptr;
              if (stage && stage->kind == MirInstructionKind::CallInput &&
                  stage->operands.size() == 1)
                destination = &stage->operands.front();
              const auto *loan = destination && !destination->place
                                     ? body.findLoan(destination->loan)
                                     : nullptr;
              const auto place = loan          ? loan->source
                                 : destination ? destination->place
                                               : 0;
              const auto *kept = body.findPlace(place);
              // An owner need not show what it stores in its own layout.
              if (!kept || !holds(kept->type) || !put(place))
                return unknown;
            }
            break;
          }
          default:
            return unknown;
          }
          if (holding && instruction.result && holds(instruction.info.type))
            add(values, *instruction.result);
        }
        const auto pass = [&](MirBlockId target,
                              const std::vector<MirOperand> &arguments) {
          const auto *next = target ? body.findBlock(target) : nullptr;
          if (next)
            for (std::size_t index = 0;
                 index < arguments.size() && index < next->parameters.size();
                 ++index)
              if (carries(arguments[index]))
                add(values, next->parameters[index].value);
        };
        pass(block.terminator.target, block.terminator.targetArguments);
        pass(block.terminator.elseTarget, block.terminator.elseArguments);
        for (const auto &target : block.terminator.switchTargets)
          pass(target.target, target.arguments);
      }
    }
    if (function)
      return {.result = std::any_of(
                  body.blocks.begin(), body.blocks.end(),
                  [&](const MirBlock &block) {
                    const auto &end = block.terminator;
                    return end.kind == MirTerminatorKind::Return &&
                           ((end.value && carries(*end.value)) ||
                            (end.returnLoan && loanHolds(placeHolds, loanHolds,
                                                         *end.returnLoan, 0)));
                  })};
    // A constructor's initializers put their arguments in the new object.
    return {
        .result =
            roots.contains({MirPlaceRootKind::This, 0}) ||
            std::any_of(
                constructor->initializers.begin(),
                constructor->initializers.end(), [&](const auto &initializer) {
                  return holds(initializer.targetType) &&
                         std::any_of(body.values.begin(), body.values.end(),
                                     [&](const MirValue &value) {
                                       return values.contains(value.id) &&
                                              std::find(
                                                  initializer.arguments.begin(),
                                                  initializer.arguments.end(),
                                                  value.sourceValue) !=
                                                  initializer.arguments.end();
                                     });
                })};
  }

  // Whether a modeled store can put text where its effect says. An object with
  // a text field elsewhere need not keep text in the part a helper writes:
  // follow the helpers to the storage they actually write.
  bool
  keepsText(const MirFunctionInstance &function,
            const MirRetainingStoreEffect &effect,
            std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
                &visited) {
    if (!visited.emplace(function.id, effect).second)
      return false;
    const auto formal = [&](const MirCarrierRoot &root) {
      return mirRetainingParameterIndex(function.body, function.parameterTypes,
                                        function.parameterBindings, root);
    };
    const SemanticType *type = nullptr;
    if (effect.destination.kind == MirPlaceRootKind::This) {
      const auto *owner =
          function.owner ? program.findClassInstance(*function.owner) : nullptr;
      type = owner ? &owner->type : nullptr;
    } else if (const auto index = formal(effect.destination)) {
      type = &function.parameterTypes[*index];
    }
    if (type && !storesText(*type))
      return false;
    if (function.definitionKind != MirDefinitionKind::Source ||
        program.checkedPackageDefinition(function.id))
      return true;
    const auto outer = carrierAnalysis.outerStores(
        function.body, function.parameterTypes, function.parameterBindings,
        function.staticMember ? std::nullopt : function.owner);
    const auto source = formal(effect.source);
    bool found = false;
    for (const auto &store : outer.stores) {
      if (store.target != effect.destination ||
          (store.formal && store.formal != source))
        continue;
      found = true;
      if (keepsText(function.body, store, visited))
        return true;
    }
    return !found;
  }

  bool
  keepsText(const MirBody &body, const MirOuterStore &store,
            std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
                &visited) {
    const auto *block = body.findBlock(store.block);
    const auto call =
        std::find_if(block->instructions.begin(), block->instructions.end(),
                     [&](const auto &candidate) {
                       return candidate.id == store.instruction;
                     });
    const auto *callee =
        call != block->instructions.end() &&
                call->kind == MirInstructionKind::Call &&
                call->dispatch == CallDispatch::Static && call->functionTarget
            ? program.findFunctionInstance(*call->functionTarget)
            : nullptr;
    if (!callee)
      return true;
    const auto effects = retainedBy(*callee).effects;
    return effects.empty() ||
           std::any_of(effects.begin(), effects.end(), [&](const auto &effect) {
             return keepsText(*callee, effect, visited);
           });
  }

  // Whether an operand addresses a local, a formal or the receiver: storage
  // whose contents this body, or its caller, accounts for. A global, a capture
  // and what a reference field refers to are not.
  bool namedStorage(const MirBody &body, const MirOperand &operand,
                    std::size_t depth = 0) const {
    if (depth > body.loans.size() + body.values.size())
      return false;
    if (operand.kind == MirOperandKind::Value && !operand.place) {
      const auto *producer = definition(body, operand.value);
      if (producer && producer->kind == MirInstructionKind::CallInput &&
          producer->operands.size() == 1)
        return namedStorage(body, producer->operands.front(), depth + 1);
      // A moved or fresh object is this body's own.
      return operand.type.kind != SemanticType::Reference;
    }
    const auto loanStorage = [&](MirLoanId id) {
      const auto *loan = body.findLoan(id);
      const auto address = [&](MirPlaceId place) {
        return namedStorage(
            body, {.kind = MirOperandKind::Copy, .place = place}, depth + 1);
      };
      return loan && address(loan->source) &&
             std::all_of(
                 loan->additionalDependencies.begin(),
                 loan->additionalDependencies.end(),
                 [&](const auto &part) { return address(part.source); });
    };
    if (!operand.place)
      return operand.kind == MirOperandKind::Loan && loanStorage(operand.loan);
    const auto *place = body.findPlace(operand.place);
    if (!place || place->capture)
      return false;
    for (std::size_t index = 0; index < place->projections.size(); ++index)
      switch (place->projections[index].kind) {
      case MirProjectionKind::Dereference:
        // A reference binding or formal, rather than a reference field.
        if (index != 0)
          return false;
        break;
      case MirProjectionKind::RawDereference:
      case MirProjectionKind::RawIndex:
        return false;
      default:
        break;
      }
    switch (place->root) {
    case MirPlaceRootKind::Loan:
      return loanStorage(place->loan);
    case MirPlaceRootKind::Binding:
    case MirPlaceRootKind::Temporary:
    case MirPlaceRootKind::Value:
    case MirPlaceRootKind::This:
      return true;
    default:
      return false;
    }
  }
};

namespace {
bool readNumber(std::string_view text, std::size_t &value) {
  const auto *end = text.data() + text.size();
  return !text.empty() && std::from_chars(text.data(), end, value).ptr == end;
}

// The class of a parameter, or of what it refers to.
const MirClassInstance *formalClass(const MirProgram &program,
                                    const MirConstructorInstance &constructor,
                                    std::size_t parameter) {
  if (parameter >= constructor.parameterTypes.size())
    return nullptr;
  const auto &type = constructor.parameterTypes[parameter];
  const auto found = program.findClassByType(
      type.kind == SemanticType::Reference && type.arguments.size() == 1
          ? type.arguments.front()
          : type);
  return found == program.classInstances().end() ? nullptr : &*found;
}

// One more than a field's position in its class. Zero names no field.
std::optional<std::size_t> fieldNumber(const MirClassInstance *owner,
                                       SymbolId field) {
  if (field == 0)
    return 0;
  if (!owner)
    return std::nullopt;
  const auto found = std::ranges::find(owner->declaredFields, field,
                                       &MirClassFieldInfo::symbol);
  if (found == owner->declaredFields.end())
    return std::nullopt;
  return found - owner->declaredFields.begin() + 1;
}

// A field, or a payload of the enum in it, by position: `field[.payload]`.
std::string textPathName(const MirProgram &program,
                         const MirClassInstance &owner,
                         const TextFieldPath &path) {
  const auto field =
      path.empty() ? std::nullopt : fieldNumber(&owner, path.front());
  if (!field || *field == 0 || path.size() > 2)
    return {};
  if (path.size() == 1)
    return std::to_string(*field);
  const auto *enumeration =
      program.findPayloadEnum(owner.declaredFields[*field - 1].type);
  if (!enumeration)
    return {};
  std::size_t index = 0;
  for (const auto &variant : enumeration->variants)
    for (const auto symbol : variant.payloadSymbols) {
      if (symbol == path.back())
        return std::to_string(*field) + '.' + std::to_string(index);
      ++index;
    }
  return {};
}

std::optional<TextFieldPath> textPathNamed(const MirProgram &program,
                                           const MirClassInstance &owner,
                                           std::string_view name) {
  const auto dot = name.find('.');
  std::size_t field = 0, index = 0;
  if (!readNumber(name.substr(0, dot), field) || field == 0 ||
      field > owner.declaredFields.size())
    return std::nullopt;
  const auto &declared = owner.declaredFields[field - 1];
  if (dot == std::string_view::npos)
    return TextFieldPath{declared.symbol};
  const auto *enumeration = program.findPayloadEnum(declared.type);
  if (!enumeration || !readNumber(name.substr(dot + 1), index))
    return std::nullopt;
  for (const auto &variant : enumeration->variants) {
    if (index < variant.payloadSymbols.size())
      return TextFieldPath{declared.symbol, variant.payloadSymbols[index]};
    index -= variant.payloadSymbols.size();
  }
  return std::nullopt;
}

// What `constructorTextRecord` wrote. A row that names nothing here proves
// nothing about its callers' arguments, so they stay without a contract.
void readTextInputs(const MirProgram &program,
                    const MirConstructorInstance &constructor,
                    std::string_view record,
                    ConstructorFieldOrigins::InitializerTextInputs &inputs) {
  const auto part = mir_detail::recordPart(record, "t:");
  const auto *owner = program.findClassInstance(constructor.owner);
  if (!part || !owner)
    return;
  const auto rows = [](std::string_view list, auto visit) {
    while (!list.empty()) {
      const auto comma = list.find(',');
      visit(list.substr(0, comma));
      list = comma == std::string_view::npos ? std::string_view{}
                                             : list.substr(comma + 1);
    }
  };
  const auto first = part->find('|');
  const auto second = part->find('|', first + 1);
  if (first == std::string_view::npos || second == std::string_view::npos)
    return;
  rows(part->substr(0, first), [&](std::string_view row) {
    if (std::size_t parameter = 0; readNumber(row, parameter))
      inputs.requirements.insert(parameter);
  });
  rows(part->substr(first + 1, second - first - 1), [&](std::string_view row) {
    const auto equal = row.find('=');
    std::size_t parameter = 0;
    if (equal == std::string_view::npos ||
        !readNumber(row.substr(0, equal), parameter))
      return;
    if (auto path = textPathNamed(program, *owner, row.substr(equal + 1)))
      inputs.fields.emplace(parameter, std::move(*path));
  });
  rows(part->substr(second + 1), [&](std::string_view row) {
    const auto equal = row.find('=');
    const auto dot = row.find('.');
    std::size_t parameter = 0, field = 0;
    if (equal == std::string_view::npos || dot > equal ||
        !readNumber(row.substr(0, dot), parameter) ||
        !readNumber(row.substr(dot + 1, equal - dot - 1), field))
      return;
    const auto *source = formalClass(program, constructor, parameter);
    if (field != 0 && (!source || field > source->declaredFields.size()))
      return;
    if (auto path = textPathNamed(program, *owner, row.substr(equal + 1)))
      inputs.fieldRelays.emplace(
          std::pair{parameter, field == 0
                                   ? SymbolId{0}
                                   : source->declaredFields[field - 1].symbol},
          std::move(*path));
  });
}
} // namespace

auto ConstructorFieldOrigins::initializerTextInputs(
    const MirConstructorInstance &constructor) -> InitializerTextInputs {
  const TextBody context{.body = constructor.body,
                         .types = constructor.parameterTypes,
                         .bindings = constructor.parameterBindings,
                         .constructor = &constructor};
  InitializerTextInputs inputs;
  if (const auto *record = program.packageConstructor(constructor.id)) {
    readTextInputs(program, constructor, *record, inputs);
    return inputs;
  }
  std::map<std::size_t, std::size_t> uses;
  FieldUses fieldUses;
  for (const auto &initializer : constructor.initializers) {
    if (initializer.kind == ConstructorInitializerTargetKind::Field &&
        initializer.targetType.kind == SemanticType::Enum &&
        initializer.arguments.size() == 1) {
      payloadInitializerTextInputs(context, initializer, inputs, uses,
                                   fieldUses);
      continue;
    }
    // A class formal stored whole in a field of its type nests its text
    // paths there (L-OWN-02).
    if (initializer.kind == ConstructorInitializerTargetKind::Field &&
        initializer.targetType.kind == SemanticType::Class &&
        initializer.arguments.size() == 1 && initializer.field != 0) {
      const auto found = std::find_if(
          constructor.body.values.begin(), constructor.body.values.end(),
          [&](const auto &value) {
            return value.sourceValue == initializer.arguments.front() &&
                   value.info.type == initializer.targetType;
          });
      if (found != constructor.body.values.end())
        noteWholeRelay(context,
                       {.kind = MirOperandKind::Value,
                        .value = found->id,
                        .type = found->info.type},
                       initializer.targetType, true,
                       TextFieldPath{initializer.field}, inputs, fieldUses);
      continue;
    }
    if (initializer.kind != ConstructorInitializerTargetKind::Field ||
        !textType(initializer.targetType) || initializer.arguments.size() != 1)
      continue;
    // A `nullptr` initializer of a c_string field keeps its own literal
    // type; the literal is ownerless text by construction.
    const auto found = std::find_if(
        constructor.body.values.begin(), constructor.body.values.end(),
        [&](const auto &value) {
          return value.sourceValue == initializer.arguments.front() &&
                 (value.info.type == initializer.targetType ||
                  (initializer.targetType.kind == SemanticType::CString &&
                   value.info.type.kind == SemanticType::NullPtr));
        });
    const auto source = found == constructor.body.values.end()
                            ? TextSources{}
                            : sources(context, {.kind = MirOperandKind::Value,
                                                .value = found->id,
                                                .type = found->info.type});
    inputs.requirements.insert(source.parameters.begin(),
                               source.parameters.end());
    for (const auto parameter : source.parameters)
      ++uses[parameter];
    // A static text field publishes nothing: its formal keeps the ownerless
    // requirement, and a formal's field it reads keeps its own (L-OWN-02).
    const auto *owner = program.findClassInstance(constructor.owner);
    if (owner != nullptr && staticTextField(*owner, initializer.field)) {
      for (const auto &field : source.fields)
        if (!field.receiver && field.payload == 0)
          ++fieldUses[{field.parameter, field.field}];
      continue;
    }
    if (source.known && source.parameters.size() == 1 && initializer.field != 0)
      inputs.fields.emplace(*source.parameters.begin(),
                            TextFieldPath{initializer.field});
    if (initializer.field != 0)
      noteFieldRelay(source, true, TextFieldPath{initializer.field}, inputs,
                     fieldUses);
  }
  std::erase_if(inputs.fields,
                [&](const auto &entry) { return uses[entry.first] != 1; });
  std::erase_if(inputs.fieldRelays,
                [&](const auto &entry) { return fieldUses[entry.first] != 1; });
  // A formal stored whole reaches no other initializer.
  std::erase_if(inputs.fieldRelays, [&](const auto &entry) {
    if (entry.first.second != 0)
      return false;
    const auto parameter = entry.first.first;
    return uses[parameter] != 0 ||
           std::any_of(
               fieldUses.begin(), fieldUses.end(), [&](const auto &use) {
                 return use.first.first == parameter && use.first.second != 0;
               });
  });
  return inputs;
}

bool ConstructorFieldOrigins::storesText(const SemanticType &type,
                                         bool references) const {
  const auto *target =
      type.kind == SemanticType::Reference && type.arguments.size() == 1
          ? &type.arguments.front()
          : &type;
  const auto *record =
      target->kind == SemanticType::Class
          ? findMirClassByType(program, *target, MirClassTypeMatch::First)
          : nullptr;
  if (!record)
    return mayStoreText(program, type, references);
  const auto [found, added] =
      classStoresText.emplace(std::pair{record, references}, false);
  if (added)
    found->second = mayStoreText(program, record->type, references);
  return found->second;
}

} // namespace

namespace {
// Whether the object that a direct text-field place reads carries a Stored
// loan designating that field: one of the loan's carrier bindings, or the
// value that its publishing construction produced (L-OWN-02). Such a field
// holds its owner's dynamic text.
bool dependentTextCarrierField(const MirBody &body, const MirPlace &place) {
  if (place.projections.size() != 1 ||
      place.projections.front().kind != MirProjectionKind::Field)
    return false;
  const std::vector<SymbolId> field{place.projections.front().field};
  const MirPlace *root = &place;
  for (std::size_t depth = 0;
       root->root == MirPlaceRootKind::Loan && depth <= body.loans.size();
       ++depth) {
    const auto *loan = body.findLoan(root->loan);
    const auto *source = loan ? body.findPlace(loan->source) : nullptr;
    if (!source || !source->projections.empty())
      return false;
    root = source;
  }
  const auto *value = root->root == MirPlaceRootKind::Value
                          ? body.findValue(root->value)
                          : nullptr;
  return std::any_of(
      body.loans.begin(), body.loans.end(), [&](const MirLoan &loan) {
        return loan.kind == MirLoanKind::Stored &&
               loan.designatedFields == field &&
               ((root->root == MirPlaceRootKind::Binding &&
                 std::find(loan.carriers.begin(), loan.carriers.end(),
                           root->binding) != loan.carriers.end()) ||
                (value != nullptr && value->sourceValue == loan.producedBy));
      });
}
} // namespace

namespace {
// The declared type of `field` in a base class of `owner`, through each
// non-interface base instance.
std::optional<SemanticType> inheritedFieldType(const MirProgram &program,
                                               const MirClassInstance &owner,
                                               SymbolId field,
                                               std::size_t depth) {
  if (depth > 64)
    return std::nullopt;
  for (const auto &base : owner.bases) {
    const MirClassInstance *instance =
        base.interface ? nullptr : program.findClassInstance(base.instance);
    if (instance == nullptr)
      continue;
    for (const auto &declared : instance->declaredFields)
      if (declared.symbol == field)
        return declared.type;
    if (auto inherited =
            inheritedFieldType(program, *instance, field, depth + 1))
      return inherited;
  }
  return std::nullopt;
}

// An opaque effect elsewhere in a body cannot change a private array whose
// only addresses are local, read-only references used solely to load text.
// Prove the literal initializer and every use of those addresses independently
// of the body's retaining-effect summary.
bool privateLiteralTextArray(const MirBody &body, const MirPlace &root) {
  if (root.root != MirPlaceRootKind::Binding || root.initiallyAvailable ||
      root.foreignStorage || root.access != AccessMode::ReadOnly ||
      root.type.kind != SemanticType::Array)
    return false;
  std::set<MirLoanId> borrows;
  std::set<HirBindingId> aliases;
  for (const auto &loan : body.loans) {
    const auto *source = body.findPlace(loan.source);
    if (!source || source->root != root.root || source->binding != root.binding)
      continue;
    if (loan.kind != MirLoanKind::Local ||
        loan.access != AccessMode::ReadOnly || loan.escapes || loan.entry ||
        loan.parent || loan.storedDependency ||
        !loan.additionalDependencies.empty() || loan.referenceSelection)
      return false;
    borrows.insert(loan.id);
    aliases.insert(loan.carriers.begin(), loan.carriers.end());
  }
  const auto touches = [&](const MirPlace *p) {
    return p &&
           ((p->root == MirPlaceRootKind::Binding &&
             (p->binding == root.binding || aliases.contains(p->binding))) ||
            (p->root == MirPlaceRootKind::Loan && borrows.contains(p->loan)));
  };
  const auto addresses = [&](const MirOperand &operand) {
    return touches(body.findPlace(operand.place)) ||
           borrows.contains(operand.loan);
  };
  std::set<MirValueId> literals;
  const auto literal = [&](const auto &self, const MirOperand &op) -> bool {
    if (op.kind != MirOperandKind::Value || !op.value)
      return false;
    if (literals.contains(op.value))
      return true;
    const auto *value = definitionFor(body, op.value);
    if (!value || value->tombstone || value->info.type != op.type ||
        value->kind != MirInstructionKind::Compute)
      return false;
    if (value->operation == MirOperation::Aggregate &&
        op.type.kind == SemanticType::Array && op.type.arguments.size() == 1) {
      if (!std::all_of(value->operands.begin(), value->operands.end(),
                       [&](const auto &v) {
                         return v.type == op.type.arguments.front() &&
                                self(self, v);
                       }))
        return false;
    } else if (!textType(op.type) ||
               value->operation != MirOperation::Literal || !value->literal ||
               (!std::holds_alternative<std::string>(*value->literal) &&
                !std::holds_alternative<std::nullptr_t>(*value->literal)))
      return false;
    literals.insert(op.value);
    return true;
  };
  bool initialized = false;
  for (const auto &block : body.blocks) {
    for (const auto &stage : block.instructions) {
      if (stage.tombstone)
        continue;
      const auto *dest =
          stage.destination ? body.findPlace(*stage.destination) : nullptr;
      if (touches(dest)) {
        if (stage.kind != MirInstructionKind::Initialize ||
            !dest->projections.empty() || stage.operands.size() != 1 ||
            dest->root != MirPlaceRootKind::Binding)
          return false;
        const auto &input = stage.operands.front();
        if (dest->binding == root.binding) {
          if (initialized || !literal(literal, input))
            return false;
          initialized = true;
        } else if (input.kind != MirOperandKind::Loan ||
                   !borrows.contains(input.loan) ||
                   dest->type.kind != SemanticType::Reference ||
                   dest->type.referenceAccess != AccessMode::ReadOnly) {
          return false;
        } else {
          continue;
        }
      }
      if ((stage.receiver && addresses(*stage.receiver)) ||
          (stage.retainedOwnerPlace &&
           touches(body.findPlace(*stage.retainedOwnerPlace))) ||
          (stage.successResultDestination &&
           touches(body.findPlace(*stage.successResultDestination))))
        return false;
      for (const auto &op : stage.operands) {
        if (!addresses(op))
          continue;
        // Evaluating a nested index can form an unused address of its
        // intermediate row. No caller or projected place receives it.
        if (stage.kind == MirInstructionKind::Compute &&
            stage.operation == MirOperation::AddressOf && stage.result &&
            op.kind == MirOperandKind::Address &&
            body.usesOf(*stage.result).empty() &&
            std::none_of(body.places.begin(), body.places.end(),
                         [&](const auto &p) {
                           return p.root == MirPlaceRootKind::Value &&
                                  p.value == *stage.result;
                         }))
          continue;
        if (stage.kind == MirInstructionKind::Load &&
            op.kind == MirOperandKind::Copy && inlineTextType(op.type) &&
            inlineTextType(stage.info.type))
          continue;
        if (stage.kind == MirInstructionKind::Borrow && !stage.result &&
            stage.loan && borrows.contains(*stage.loan) &&
            op.kind == MirOperandKind::BorrowRead)
          continue;
        return false;
      }
    }
    const auto &end = block.terminator;
    if ((end.returnLoan && borrows.contains(*end.returnLoan)) ||
        (end.value && addresses(*end.value)) ||
        std::any_of(end.targetArguments.begin(), end.targetArguments.end(),
                    addresses) ||
        std::any_of(end.elseArguments.begin(), end.elseArguments.end(),
                    addresses))
      return false;
    for (const auto &arm : end.switchTargets)
      if (std::any_of(arm.arguments.begin(), arm.arguments.end(), addresses))
        return false;
  }
  return initialized;
}
} // namespace

bool directTextField(const MirProgram &program, const SemanticType &type,
                     SymbolId field) {
  if (type.kind != SemanticType::Class || field == 0)
    return false;
  const auto instance = std::find_if(
      program.classInstances().begin(), program.classInstances().end(),
      [&](const auto &candidate) { return candidate.type == type; });
  return instance != program.classInstances().end() &&
         !instance->traits.containsBorrowedState &&
         std::any_of(instance->declaredFields.begin(),
                     instance->declaredFields.end(), [&](const auto &entry) {
                       return entry.symbol == field && !entry.staticText &&
                              inlineTextType(entry.type);
                     });
}

bool directTextPayload(const MirProgram &program, const SemanticType &type,
                       SymbolId payload) {
  const MirPayloadEnum *enumeration =
      type.kind == SemanticType::Enum && payload != 0
          ? program.findPayloadEnum(type)
          : nullptr;
  if (enumeration == nullptr || enumeration->traits.containsBorrowedState)
    return false;
  for (const auto &variant : enumeration->variants)
    for (std::size_t index = 0; index < variant.payloadSymbols.size() &&
                                index < variant.payloadTypes.size();
         ++index)
      if (variant.payloadSymbols[index] == payload)
        return !variant.staticTextPayload(index) &&
               textType(variant.payloadTypes[index]);
  return false;
}

bool directTextPath(const MirProgram &program, const SemanticType &type,
                    std::span<const SymbolId> path) {
  if (path.empty())
    return false;
  // Each step is a field of a class or a payload of a payload enum without
  // borrowed state; the path ends at text.
  std::optional<SemanticType> next;
  if (type.kind == SemanticType::Class) {
    const auto instance = std::find_if(
        program.classInstances().begin(), program.classInstances().end(),
        [&](const auto &candidate) { return candidate.type == type; });
    if (instance == program.classInstances().end() ||
        instance->traits.containsBorrowedState)
      return false;
    for (const auto &entry : instance->declaredFields)
      if (entry.symbol == path.front() && !entry.staticText)
        next = entry.type;
  } else if (const MirPayloadEnum *enumeration =
                 type.kind == SemanticType::Enum ? program.findPayloadEnum(type)
                                                 : nullptr;
             enumeration != nullptr &&
             !enumeration->traits.containsBorrowedState) {
    for (const auto &variant : enumeration->variants)
      for (std::size_t index = 0; index < variant.payloadSymbols.size() &&
                                  index < variant.payloadTypes.size();
           ++index)
        if (variant.payloadSymbols[index] == path.front() &&
            !variant.staticTextPayload(index))
          next = variant.payloadTypes[index];
  }
  if (!next)
    return false;
  return path.size() == 1 ? inlineTextType(*next)
                          : directTextPath(program, *next, path.subspan(1));
}

std::optional<TextFieldPath>
dependentTextRelayPath(const MirProgram &program,
                       const MirConstructorInstance &constructor,
                       std::size_t parameter, std::span<const SymbolId> held) {
  if (held.empty())
    return std::nullopt;
  ConstructorFieldOrigins origins(program);
  const auto relays = origins.initializerTextInputs(constructor).fieldRelays;
  for (const SymbolId key : {held.front(), SymbolId{0}}) {
    const auto found = relays.find({parameter, key});
    if (found == relays.end())
      continue;
    TextFieldPath path = found->second;
    path.insert(path.end(), held.begin() + (key == 0 ? 0 : 1), held.end());
    return path;
  }
  return std::nullopt;
}

std::optional<std::string>
constructorTextRecord(const MirProgram &program,
                      const MirConstructorInstance &constructor) {
  ConstructorFieldOrigins origins(program);
  const auto inputs = origins.initializerTextInputs(constructor);
  if (inputs.requirements.empty() && inputs.fields.empty() &&
      inputs.fieldRelays.empty())
    return "";
  const auto *owner = program.findClassInstance(constructor.owner);
  std::string result = " t:";
  for (const auto parameter : inputs.requirements)
    result += (result.back() == ':' ? "" : ",") + std::to_string(parameter);
  result += '|';
  for (const auto &[parameter, path] : inputs.fields) {
    const auto name = owner ? textPathName(program, *owner, path) : "";
    if (name.empty())
      return std::nullopt;
    result += (result.back() == '|' ? "" : ",") + std::to_string(parameter) +
              '=' + name;
  }
  result += '|';
  for (const auto &[source, path] : inputs.fieldRelays) {
    const auto name = owner ? textPathName(program, *owner, path) : "";
    const auto field = fieldNumber(
        formalClass(program, constructor, source.first), source.second);
    if (name.empty() || !field)
      return std::nullopt;
    result += (result.back() == '|' ? "" : ",") + std::to_string(source.first) +
              '.' + std::to_string(*field) + '=' + name;
  }
  return result;
}

static std::string givenCaptures(ConstructorFieldOrigins &origins,
                                 const MirLambdaInstance &lambda) {
  std::string result;
  for (std::size_t index = 0; index < lambda.captureTypes.size(); ++index) {
    const auto kind = lambda.captureTypes[index].kind;
    const bool text =
        kind == SemanticType::StringView || kind == SemanticType::CString;
    result += !text || index >= lambda.captureModes.size() ||
                      isBorrowingCapture(lambda.captureModes[index])
                  ? '-'
              : origins.givenSources(lambda, index).known ? '1'
                                                          : '0';
  }
  return result;
}

std::string lambdaTextRecord(const MirProgram &program,
                             const MirLambdaInstance &lambda) {
  ConstructorFieldOrigins origins(program);
  const auto kind = lambda.returnType.kind;
  const bool text =
      kind == SemanticType::StringView || kind == SemanticType::CString;
  return std::string(" text:") +
         (text && origins.lambdaResultSources(lambda.id).known ? '1' : '0') +
         " given:" + givenCaptures(origins, lambda);
}

bool sameGivenCaptures(const MirProgram &program,
                       const MirLambdaInstance &lambda) {
  const auto *record = program.packageLambda(lambda.id);
  ConstructorFieldOrigins origins(program);
  return record &&
         recordPart(*record, "given:") == givenCaptures(origins, lambda);
}

bool constructorStoresTextInputs(const MirProgram &program,
                                 const MirConstructorInstance &constructor) {
  ConstructorFieldOrigins origins(program);
  const auto inputs = origins.initializerTextInputs(constructor);
  return !inputs.requirements.empty() || !inputs.fields.empty() ||
         !inputs.fieldRelays.empty();
}

std::optional<std::size_t>
dependentTextFieldFormal(const MirProgram &program,
                         const MirConstructorInstance &constructor,
                         std::span<const SymbolId> path) {
  ConstructorFieldOrigins origins(program);
  for (const auto &[formal, target] :
       origins.initializerTextInputs(constructor).fields)
    if (std::equal(target.begin(), target.end(), path.begin(), path.end()))
      return formal;
  return std::nullopt;
}

bool isOwnerlessTextStorageProjection(const MirProgram &program,
                                      const MirBody &body,
                                      const MirPlace &place,
                                      const MirCarrierFlow *flow) {
  // Legacy text storage can be classified ownerless only when neither its
  // represented carrier nor a checked retaining method supplies dependencies.
  // Receiver fields and inline-array elements may now retain borrowed text;
  // their declared element type alone is not an ownerless proof. Raw and
  // foreign storage keep their explicit unsafe obligations instead.
  if (!textType(place.type) || place.foreignStorage ||
      place.projections.empty() ||
      (place.projections.back().kind != MirProjectionKind::Field &&
       place.projections.back().kind != MirProjectionKind::Index) ||
      dependentTextCarrierField(body, place))
    return false;
  std::optional<SemanticType> current;
  const MirPlace *rootPlace = nullptr;
  for (const auto &root : body.places) {
    if (!root.projections.empty() || root.root != place.root ||
        root.binding != place.binding || root.symbol != place.symbol ||
        root.capture != place.capture || root.temporary != place.temporary ||
        root.value != place.value || root.loan != place.loan)
      continue;
    if (current && *current != root.type)
      return false;
    current = root.type;
    rootPlace = &root;
  }
  // A temporary's field view may be its value's only place; the value then
  // names the record type.
  if (!current && place.root == MirPlaceRootKind::Value)
    if (const auto *value = body.findValue(place.value))
      current = value->info.type;
  if (!current)
    return false;
  // A reference binding stores its physical access capability, not the
  // array's element dependencies. Follow an unambiguous whole-array alias
  // before inspecting writes to the storage. Entry references and unresolved
  // aliases remain unproved; a reference type alone never grants static text.
  if (rootPlace && current->kind == SemanticType::Reference &&
      current->arguments.size() == 1 &&
      current->arguments.front().kind == SemanticType::Array &&
      place.projections.front().kind == MirProjectionKind::Dereference) {
    const MirPlace *storage = rootPlace;
    std::set<MirPlaceId> visited;
    while (storage && visited.insert(storage->id).second) {
      if (storage->root == MirPlaceRootKind::Binding &&
          storage->projections.empty() &&
          storage->type == current->arguments.front()) {
        MirPlace selected = *storage;
        selected.projections.assign(place.projections.begin() + 1,
                                    place.projections.end());
        selected.type = place.type;
        selected.traits = place.traits;
        return isOwnerlessTextStorageProjection(program, body, selected, flow);
      }
      const auto source = borrowSourceForPlace(body, storage->id, 0);
      if (!source || *source == storage->id)
        break;
      storage = body.findPlace(*source);
    }
    return false;
  }
  const SemanticType *rootElement = &*current;
  if (rootElement->kind == SemanticType::Reference &&
      rootElement->arguments.size() == 1)
    rootElement = &rootElement->arguments.front();
  if (place.root == MirPlaceRootKind::Binding &&
      rootElement->kind == SemanticType::Array &&
      inlineTextType(*rootElement)) {
    // Array element type is not an ownerless guarantee. Entry dependencies
    // and actual writes can carry external owners even without a designated
    // field or a carrier-list annotation on the local array.
    for (const auto &loan : body.loans) {
      const auto *source = body.findPlace(loan.source);
      if (loan.entry && loan.kind == MirLoanKind::Stored && source &&
          source->root == MirPlaceRootKind::Binding &&
          source->binding == place.binding)
        return false;
    }
    std::optional<MirCarrierFlow> derived;
    if (!flow) {
      derived = deriveMirCarrierFlow(body, &program);
      flow = &*derived;
    }
    if (!flow->effectsComplete &&
        (!rootPlace || !privateLiteralTextArray(body, *rootPlace)))
      return false;
    const MirCarrierRoot root{MirPlaceRootKind::Binding, place.binding};
    for (const auto &[site, writes] : flow->storeInputsByTarget) {
      (void)site;
      const auto found = writes.find(root);
      if (found != writes.end() && (!found->second || !found->second->empty()))
        return false;
    }
  }
  for (const auto &projection : place.projections) {
    // A static text field's every writer is a checked ownerless text write,
    // whatever its class's methods retain elsewhere (L-OWN-02).
    if (projection.kind == MirProjectionKind::Field &&
        &projection == &place.projections.back()) {
      if (const auto *record =
              findMirClassByType(program, *current, MirClassTypeMatch::First);
          record != nullptr && staticTextField(*record, projection.field))
        return true;
      if (const auto *enumeration = program.findPayloadEnum(*current);
          enumeration != nullptr &&
          staticTextPayload(*enumeration, projection.field))
        return true;
    }
    if (projection.kind == MirProjectionKind::Field) {
      for (const auto &record : program.classInstances()) {
        if (record.type != *current)
          continue;
        for (const auto &function : program.functionInstances()) {
          if (function.owner != record.id || function.staticMember)
            continue;
          bool dependentInput = false;
          for (std::size_t parameter = 0;
               parameter < function.parameterTypes.size(); ++parameter)
            if (textType(function.parameterTypes[parameter]))
              dependentInput = true;
          if (!dependentInput)
            continue;
          const auto retained =
              deriveMirRetainingStoreEffects(function, &program);
          if (!retained.complete)
            continue;
          for (const auto &effect : retained.effects) {
            if (effect.destination.kind != MirPlaceRootKind::This ||
                effect.source.kind != MirPlaceRootKind::Binding)
              continue;
            // A method may store a formal's text in the receiver.
            return false;
          }
        }
      }
      std::optional<SemanticType> fieldType;
      const auto accept = [&](const SemanticType &type) {
        if (fieldType && *fieldType != type)
          return false;
        fieldType = type;
        return true;
      };
      for (const auto &owner : program.classInstances())
        if (owner.type == *current)
          for (const auto &field : owner.declaredFields)
            if (field.symbol == projection.field && !accept(field.type))
              return false;
      // A field a base class declares is the derived value's field too: a
      // class with a base keeps its text fields ownerless, and the base's
      // checked constructors and stores write it.
      if (!fieldType)
        for (const auto &owner : program.classInstances())
          if (owner.type == *current)
            if (const auto inherited =
                    inheritedFieldType(program, owner, projection.field, 0);
                inherited && !accept(*inherited))
              return false;
      if (const auto *enumeration = program.findPayloadEnum(*current))
        for (const auto &variant : enumeration->variants)
          for (std::size_t index = 0; index < variant.payloadSymbols.size();
               ++index)
            if (variant.payloadSymbols[index] == projection.field &&
                (index >= variant.payloadTypes.size() ||
                 !accept(variant.payloadTypes[index])))
              return false;
      if (!fieldType)
        return false;
      current = std::move(fieldType);
    } else if (projection.kind == MirProjectionKind::Dereference &&
               (current->kind == SemanticType::Reference ||
                current->kind == SemanticType::UniqueOwner) &&
               current->arguments.size() == 1) {
      SemanticType pointee = current->arguments.front();
      current = std::move(pointee);
    } else if (projection.kind == MirProjectionKind::Index &&
               current->kind == SemanticType::Array &&
               current->arguments.size() == 1) {
      SemanticType element = current->arguments.front();
      current = std::move(element);
    } else {
      return false;
    }
  }
  return *current == place.type;
}

bool mayHoldText(const MirProgram &program, const SemanticType &type) {
  return textType(type) || nestedTextClass(program, type);
}

TextReach textReach(const MirProgram &program, const SemanticType &type) {
  TextReach reach = TextReach::None;
  std::vector<std::pair<SemanticType, bool>> pending{{type, false}};
  std::vector<std::pair<SemanticType, bool>> visited;
  while (!pending.empty() && reach != TextReach::Storage) {
    auto entry = std::move(pending.back());
    pending.pop_back();
    if (std::find(visited.begin(), visited.end(), entry) != visited.end())
      continue;
    visited.push_back(entry);
    const auto &[current, pointed] = entry;
    if (textType(current) || current.kind == SemanticType::Unknown ||
        current.kind == SemanticType::TypeParameter) {
      reach = std::max(reach, pointed ? TextReach::Storage : TextReach::Inline);
      continue;
    }
    const bool through = pointed || current.kind == SemanticType::RawPointer ||
                         current.kind == SemanticType::SharedPointer ||
                         current.kind == SemanticType::Reference;
    if (current.kind == SemanticType::Enum) {
      if (const MirPayloadEnum *enumeration = program.findPayloadEnum(current))
        for (const auto &variant : enumeration->variants)
          for (const auto &payload : variant.payloadTypes)
            pending.emplace_back(payload, through);
      continue;
    }
    if (current.kind == SemanticType::Lambda) {
      for (const MirLambdaInstance &lambda : program.lambdaInstances())
        if (lambda.type == current)
          for (const auto &capture : lambda.captureTypes)
            pending.emplace_back(capture, through);
      continue;
    }
    const auto instance = std::find_if(
        program.classInstances().begin(), program.classInstances().end(),
        [&](const auto &candidate) { return candidate.type == current; });
    const bool fields =
        current.kind == SemanticType::Class &&
        instance != program.classInstances().end() &&
        instance->compilerCapability == CompilerCapabilityTypeKind::None;
    // A type whose storage has no fields holds what its arguments name.
    const auto capability = instance == program.classInstances().end()
                                ? CompilerCapabilityTypeKind::None
                                : instance->compilerCapability;
    if (!fields && capability != CompilerCapabilityTypeKind::FunctionPointer)
      for (const auto &argument : current.arguments)
        pending.emplace_back(
            argument,
            through ||
                (current.kind == SemanticType::Class &&
                 capability != CompilerCapabilityTypeKind::OptionalStorage));
    if (fields) {
      for (const auto &field : instance->declaredFields)
        pending.emplace_back(field.type, through);
      for (const auto &base : instance->bases)
        pending.emplace_back(base.type, through);
    }
  }
  return reach;
}

bool mirGuardType(const MirProgram &program, const SemanticType &type) {
  if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
    return mirGuardType(program, type.arguments.front());
  const auto *record =
      type.kind == SemanticType::Class
          ? findMirClassByType(program, type, MirClassTypeMatch::First)
          : nullptr;
  if (!record)
    return false;
  if (record->mutexGuardBorrowCarrier)
    return true;
  const auto has = [&](SemanticType::Kind kind) {
    return std::any_of(
        record->declaredFields.begin(), record->declaredFields.end(),
        [&](const auto &field) { return field.type.kind == kind; });
  };
  return record->destructor && has(SemanticType::Reference) &&
         has(SemanticType::RawPointer);
}

bool mirTypeMayCarryTextOrReference(const MirProgram &program,
                                    const SemanticType &type) {
  return mayStoreText(program, type, true);
}

bool mirHasMutableRetainingDestination(const MirProgram &program,
                                       const MirFunctionInstance &function) {
  return hasMutableRetainingDestination(program, function);
}

bool recordsOwnedText(const MirProgram &program, HirFunctionInstanceId id) {
  return program.checkedPackageDefinition(id) &&
         recordPart(program.checkedPackageRetention(id), ownedTextMark);
}

std::set<HirFunctionInstanceId> ownedTextWriters(const MirProgram &program) {
  std::map<HirFunctionInstanceId, std::vector<HirFunctionInstanceId>> callers;
  std::vector<HirFunctionInstanceId> pending;
  for (const auto &function : program.functionInstances()) {
    if (function.definitionKind != MirDefinitionKind::Source) {
      if (recordsOwnedText(program, function.id))
        pending.push_back(function.id);
      continue;
    }
    bool writes = false;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        writes = writes || initializesOwnedText(program, instruction);
        if (!instruction.tombstone &&
            instruction.kind == MirInstructionKind::Call &&
            instruction.dispatch == CallDispatch::Static &&
            instruction.functionTarget)
          callers[*instruction.functionTarget].push_back(function.id);
      }
    if (writes)
      pending.push_back(function.id);
  }
  std::set<HirFunctionInstanceId> result;
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (!result.insert(id).second)
      continue;
    if (const auto found = callers.find(id); found != callers.end())
      pending.insert(pending.end(), found->second.begin(), found->second.end());
  }
  return result;
}

} // namespace lang::mir_detail
