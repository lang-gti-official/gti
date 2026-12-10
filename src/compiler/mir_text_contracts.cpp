#include "mir_text_contracts.h"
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
    if (!visited.insert(candidate->id).second ||
        candidate->definitionKind != MirDefinitionKind::Source)
      continue;
    for (const auto &block : candidate->body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if (instruction.intrinsic == IntrinsicKind::ObjectInitializeOwned &&
            instruction.parameterTypes.size() == 3 &&
            mayStoreText(program, instruction.parameterTypes[2]))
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

// Dynamic text that a value or local binding holds (L-OWN-02): the owner text
// of `loan`, a read-only Stored loan that a publication designates, at `path`
// within the value (empty for a view, and for a reference's referent). A
// relay call's own Stored loan on the same owner may retain it instead.
struct HeldText {
  MirLoanId loan = 0;
  TextFieldPath path;
  std::set<MirLoanId> substitutes;

  friend auto operator<=>(const HeldText &, const HeldText &) = default;
};
using HeldTexts = std::set<HeldText>;

// A publication retains one permission group with any number of shared
// field dependencies. A field query must inspect every row of that group;
// choosing only its primary row loses siblings when their owners differ.
bool sharedGroupDesignates(const MirLoan &loan, const TextFieldPath &path) {
  if (loan.kind != MirLoanKind::Stored || loan.access != AccessMode::ReadOnly ||
      std::any_of(loan.additionalDependencies.begin(),
                  loan.additionalDependencies.end(),
                  [](const auto &dependency) {
                    return dependency.access != AccessMode::ReadOnly;
                  }))
    return false;
  return loan.designatedFields == path ||
         std::any_of(loan.additionalDependencies.begin(),
                     loan.additionalDependencies.end(),
                     [&](const auto &dependency) {
                       return dependency.designatedFields == path;
                     });
}

struct TextBody {
  const MirBody &body;
  std::span<const SemanticType> types;
  std::span<const HirBindingId> bindings;
  // A constructor's text field paths that a construction may publish, each
  // mapped to the formal that initializes it (L-OWN-02).
  const std::map<TextFieldPath, std::size_t> *publishedFields = nullptr;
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
  const auto instance = std::find_if(
      program.classInstances().begin(), program.classInstances().end(),
      [&](const auto &candidate) { return candidate.type == type; });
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
  const auto instance = std::find_if(
      program.classInstances().begin(), program.classInstances().end(),
      [&](const auto &candidate) { return candidate.type == type; });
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

class TextContracts {
public:
  explicit TextContracts(const MirProgram &program)
      : program(program),
        ownAnalysis(activeMirCarrierAnalysis(program)
                        ? nullptr
                        : std::make_unique<MirCarrierAnalysis>(program)),
        carrierAnalysis(ownAnalysis ? *ownAnalysis
                                    : *activeMirCarrierAnalysis(program)),
        returnSummaries(program.functionInstances().size()) {}

  MirVerificationResult verify();
  // After `verify`: each constructor that neither stores nor requires text
  // from an argument.
  std::vector<bool> textFreeConstructors() const;
  // After `verify`: what a function's text result holds, as a package records
  // it for callers that bind its native entry: `t:` then the formals the
  // result may hold and the formal or receiver (`r`) text fields it reads,
  // as `formal.position`, or `t:?` when it is unknown. Nothing when it reads
  // a payload's text, which a record cannot name.
  std::optional<std::string>
  packageTextReturn(const MirFunctionInstance &function);
  // The record of the receiver field a source method returns whole.
  std::optional<std::string>
  packageReceiverField(const MirFunctionInstance &function) const;
  // The record of what a source function keeps of each input that may hold
  // text, and what its result may hold, for `recordedFollow`; nothing when
  // no input may hold text.
  std::optional<std::string> followRecord(const MirFunctionInstance &function);
  // Whether an input of this type may carry text, for each class once.
  // mayStoreText, answered once for each class instance. A reference to a
  // class answers as the class does.
  bool storesText(const SemanticType &type, bool references = false) const;
  bool mayCarryText(const SemanticType &type) const {
    return storesText(type, true);
  }
  mutable std::map<std::pair<const MirClassInstance *, bool>, bool>
      classStoresText;

  // The ownerless inputs that the constructor's text field initializers
  // require, and the formals that alone initialize one direct text field or
  // one text payload of a payload-enum field each, keyed to that path.
  struct InitializerTextInputs {
    std::set<std::size_t> requirements;
    std::map<std::size_t, TextFieldPath> fields;
    // A class formal's text field that alone fills one text field path, or,
    // keyed by field 0, a class formal stored whole at one path.
    std::map<std::pair<std::size_t, SymbolId>, TextFieldPath> fieldRelays;
    // The instructions passing a formal stored whole to its initializer:
    // that use is the relay itself, not a use letting its text escape.
    std::set<MirInstructionId> wholeRelayProducers;
  };
  InitializerTextInputs initializerTextInputs(
      const MirConstructorInstance &constructor, bool diagnose,
      const std::map<TextFieldPath, std::size_t> *published = nullptr);

private:
  const MirProgram &program;
  // Whole-program verification's analysis when this runs inside it.
  std::unique_ptr<MirCarrierAnalysis> ownAnalysis;
  MirCarrierAnalysis &carrierAnalysis;
  MirVerificationResult result;
  // The program is read-only throughout this verifier. Retain every Stored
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
  std::vector<std::set<std::size_t>> requirements;
  // Derived per function: the formal and receiver text fields it lets
  // outlive the call (L-OWN-02).
  std::vector<std::set<OwnerlessTextField>> fieldRequirements;
  std::vector<std::set<std::size_t>> constructorRequirements;
  std::map<HirConstructorInstanceId, std::set<std::size_t>> bodyStores;
  // Per constructor: the formals that initialize exactly one text field path
  // and reach no other text initializer, keyed to that path.
  std::vector<std::map<std::size_t, TextFieldPath>> constructorTextFields;
  // Per constructor: each publishable text field path and the formal that
  // initializes it, before excluding fields read back through `this`.
  std::vector<std::map<TextFieldPath, std::size_t>> constructorPublishedFields;
  // Formals whose text a construction published under its result's loan; the
  // constructor body must not also store them as ownerless text.
  std::set<std::pair<std::size_t, std::size_t>> publishedFormals;
  // Per constructor: a class formal's text field that alone fills a text
  // field path, which a construction re-roots its argument's owner at.
  std::vector<std::map<std::pair<std::size_t, SymbolId>, TextFieldPath>>
      constructorFieldRelays;
  std::vector<std::set<MirInstructionId>> constructorRelayProducers;
  // Per constructor: the formal text fields its body lets outlive the call.
  std::vector<std::set<OwnerlessTextField>> constructorBodyFieldNeeds;
  // (constructor, formal, field) re-rooted under some construction's loan;
  // the body must not also store the field as ownerless text.
  std::set<std::tuple<std::size_t, std::size_t, SymbolId>> publishedFieldRelays;
  // Derived per function: the formals a returned fresh value holds in a
  // direct text field, which each call then publishes (L-OWN-02).
  std::vector<std::set<PublishedTextField>> relays;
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

  // Whether a Return of this body yields exactly `value`.
  static bool returnsValue(const MirBody &body, MirValueId value) {
    return std::any_of(
        body.blocks.begin(), body.blocks.end(), [&](const MirBlock &block) {
          return block.terminator.kind == MirTerminatorKind::Return &&
                 block.terminator.value &&
                 block.terminator.value->kind == MirOperandKind::Value &&
                 block.terminator.value->value == value;
        });
  }

  // Whether `instruction` produces this function's returned fresh value of
  // its own return type, whose text fields may then relay formals.
  bool returnedFreshValue(const TextBody &context,
                          const MirInstruction &instruction) const {
    return context.function && instruction.result &&
           instruction.info.type == context.function->returnType &&
           textPublishableClass(program, instruction.info.type) &&
           returnsValue(context.body, *instruction.result);
  }

  // The by-value text formal an operand reads directly, through its call
  // stage and an exact load or move of the formal's binding.
  std::optional<std::size_t> exactTextFormal(const TextBody &context,
                                             const MirOperand &operand) const {
    const auto index = exactFormal(context, operand);
    return index && textType(context.types[*index]) ? index : std::nullopt;
  }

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

  // A call that publishes a dynamic argument at a callee's published text
  // field carries its own read-only Stored loan designating that field.
  static bool publishesCallText(const TextBody &context,
                                const MirInstruction &call,
                                const PublishedTextField &entry) {
    const auto *loan = call.loan ? context.body.findLoan(*call.loan) : nullptr;
    const BorrowedFieldOrigin expected{.resultFields = {entry.field},
                                       .origin = BorrowOriginKind::Argument,
                                       .parameter = entry.parameter,
                                       .access = AccessMode::ReadOnly};
    return call.dependentTextPublication && loan &&
           loan->kind == MirLoanKind::Stored &&
           loan->access == AccessMode::ReadOnly &&
           sharedGroupDesignates(*loan, TextFieldPath{entry.field}) &&
           std::find(call.borrowFields.begin(), call.borrowFields.end(),
                     expected) != call.borrowFields.end();
  }

  // A call that publishes a dependent class argument, which its callee
  // returns whole in a field of its fresh result, nests the argument's path
  // `held` under that field in its own read-only Stored loan (L-OWN-02
  // phase 3).
  bool publishesWholeCallText(const TextBody &context,
                              const MirInstruction &call, std::size_t parameter,
                              std::span<const SymbolId> held) const {
    const auto *target =
        call.kind == MirInstructionKind::Call && call.functionTarget
            ? program.findFunctionInstance(*call.functionTarget)
            : nullptr;
    const auto *loan = call.loan ? context.body.findLoan(*call.loan) : nullptr;
    if (target == nullptr || !call.dependentTextPublication || !loan ||
        held.empty() || parameter >= target->parameterTypes.size() ||
        target->parameterTypes[parameter].kind != SemanticType::Class ||
        loan->kind != MirLoanKind::Stored ||
        loan->access != AccessMode::ReadOnly ||
        !loan->additionalDependencies.empty() ||
        loan->designatedFields.size() != held.size() + 1 ||
        !std::equal(held.begin(), held.end(),
                    loan->designatedFields.begin() + 1) ||
        !std::binary_search(
            target->publishedTextFields.begin(),
            target->publishedTextFields.end(),
            PublishedTextField{.parameter = parameter,
                               .field = loan->designatedFields.front()}))
      return false;
    const BorrowedFieldOrigin expected{
        .resultFields = loan->designatedFields,
        .origin = BorrowOriginKind::Argument,
        .parameter = parameter,
        .sourceFields = TextFieldPath(held.begin(), held.end()),
        .access = AccessMode::ReadOnly};
    return std::find(call.borrowFields.begin(), call.borrowFields.end(),
                     expected) != call.borrowFields.end();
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
      const auto instance = std::find_if(
          program.classInstances().begin(), program.classInstances().end(),
          [&](const auto &candidate) { return candidate.type == type; });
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
    const auto instance = std::find_if(
        program.classInstances().begin(), program.classInstances().end(),
        [&](const auto &candidate) { return candidate.type == type; });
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

  // The direct text fields of a formal's or the receiver's class, and the
  // text payloads of its payload-enum fields.
  std::vector<OwnerlessTextField>
  formalTextFields(const TextBody &context,
                   const OwnerlessTextField &formal) const {
    const SemanticType type = fieldOwnerType(context, formal);
    std::vector<OwnerlessTextField> fields;
    const auto instance = std::find_if(
        program.classInstances().begin(), program.classInstances().end(),
        [&](const auto &candidate) { return candidate.type == type; });
    if (instance == program.classInstances().end())
      return fields;
    for (const auto &field : instance->declaredFields) {
      // A static text field holds only ownerless text (L-OWN-02).
      if (inlineTextType(field.type) && !field.staticText)
        fields.push_back({.receiver = formal.receiver,
                          .parameter = formal.parameter,
                          .field = field.symbol});
      if (instance->traits.containsBorrowedState)
        continue;
      if (const auto *enumeration = program.findPayloadEnum(field.type))
        for (const auto &variant : enumeration->variants)
          for (const SymbolId payload : variant.payloadSymbols)
            if (directTextPayload(program, field.type, payload))
              fields.push_back({.receiver = formal.receiver,
                                .parameter = formal.parameter,
                                .field = field.symbol,
                                .payload = payload});
    }
    return fields;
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

  void fail(const TextBody &context, std::size_t owner,
            const MirInstruction *instruction, std::string message) {
    result.errors.push_back({.bodyKind = context.body.kind,
                             .owner = owner,
                             .instruction = instruction ? instruction->id : 0,
                             .message = std::move(message)});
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
      // A published field read back through `this` inside its constructor
      // holds that formal's text, not ownerless text.
      if (context.publishedFields && place->root == MirPlaceRootKind::This &&
          place->projections.size() == 1 &&
          place->projections.front().kind == MirProjectionKind::Field) {
        const auto published = context.publishedFields->find(
            TextFieldPath{place->projections.front().field});
        if (published != context.publishedFields->end())
          return {.known = true, .parameters = {published->second}};
      }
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
               (instruction->intrinsic == IntrinsicKind::SyntaxText ||
                instruction->intrinsic == IntrinsicKind::SyntaxKind) &&
               instruction->info.type == SemanticType::StringView &&
               instruction->operands.size() ==
                   (instruction->intrinsic == IntrinsicKind::SyntaxText ? 1
                                                                        : 2)) {
      // Syntax inspection copies text into an owning ConstantValue in the
      // verified-MIR executor. It lends no view into its input arena. These
      // operations are forbidden at the runtime backend boundary; this is not
      // an ownerless result rule for ordinary runtime string-producing calls.
      const auto &input = instruction->operands.front().type;
      answer.known =
          std::any_of(program.classInstances().begin(),
                      program.classInstances().end(),
                      [&](const auto &type) {
                        return type.type == input &&
                               type.syntaxKind == CompileTimeSyntaxKind::Tokens;
                      }) &&
          (instruction->intrinsic == IntrinsicKind::SyntaxText ||
           instruction->operands[1].type == SemanticType::UInt64);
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

  // What an invocation through a GTI function pointer returns: the text one
  // of its targets returns. A pointer value only comes from a forming site,
  // which names one stateless function or lambda, so the program's forming
  // sites of the pointer's type are every target the invocation can reach. A
  // target's returned formal or field has no relay through the pointer, and
  // is unknown text, as it is for a lambda.
  //
  // Each program checks the targets it forms pointers from
  // (`verifyPointerTargets`), so a pointer that another program formed, as a
  // package's caller does, returns ownerless text too.
  TextSources pointerResultSources(const MirInstruction &call) {
    if (call.parameterTypes.empty() ||
        call.parameterTypes.front().kind != SemanticType::Reference ||
        call.parameterTypes.front().arguments.size() != 1)
      return {};
    return {.known = true};
  }

  // What the target of a GTI function pointer formed here returns: known
  // and ownerless, or the formation is invalid.
  TextSources pointerTargetSources(const MirInstruction &forming) {
    if (forming.functionPointerFunctionTarget) {
      const auto *target =
          program.findFunctionInstance(*forming.functionPointerFunctionTarget);
      if (target == nullptr || !program.definedFunction(*target))
        return {};
      auto returned = returnSources(*target);
      if (!returned.parameters.empty() || !returned.fields.empty())
        return {};
      return returned;
    }
    if (forming.functionPointerLambdaTarget)
      return lambdaResultSources(*forming.functionPointerLambdaTarget);
    return {};
  }

  // Every GTI function pointer with a text result that this program forms
  // has a target whose result is ownerless text.
  void verifyPointerTargets() {
    const auto visit = [&](const MirBody &body, std::size_t owner) {
      const TextBody context{.body = body};
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.kind != MirInstructionKind::Call ||
              instruction.intrinsic != IntrinsicKind::FunctionPointerFromItem)
            continue;
          const auto *signature =
              functionPointerSignature(program, instruction.info.type);
          if (signature == nullptr || signature->arguments.empty() ||
              !textType(signature->arguments.front()))
            continue;
          if (!pointerTargetSources(instruction).known)
            fail(context, owner, &instruction,
                 "GTI function pointer target's text result is not "
                 "ownerless");
        }
    };
    visit(program.module(), 0);
    for (const auto &instance : program.classInstances()) {
      visit(instance.fieldInitializers, instance.id);
      visit(instance.staticFieldInitializers, instance.id);
    }
    for (const auto &function : program.functionInstances())
      visit(function.body, function.id);
    for (const auto &constructor : program.constructorInstances())
      visit(constructor.body, constructor.id);
    for (const auto &destructor : program.destructorInstances())
      visit(destructor.body, destructor.id);
    for (const auto &lambda : program.lambdaInstances())
      visit(lambda.body, lambda.id);
    for (const auto &storage : program.threadLocalStorage())
      visit(storage.initializer, 0);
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

  // The position of a formal's text field in its class, as a record names it.
  std::optional<std::size_t>
  formalFieldPosition(const MirFunctionInstance &function,
                      const OwnerlessTextField &field) const {
    const auto *owner = formalClass(function, field.parameter, field.receiver);
    if (owner == nullptr)
      return std::nullopt;
    for (std::size_t index = 0; index < owner->declaredFields.size(); ++index)
      if (owner->declaredFields[index].symbol == field.field)
        return index;
    return std::nullopt;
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

  // The record of the receiver field every return of a source method reads
  // whole, by its position in the class, for `recordedReceiverField`.
  std::optional<std::string>
  receiverFieldRecord(const MirFunctionInstance &function) const {
    const auto *owner = function.owner && !function.staticMember
                            ? program.findClassInstance(*function.owner)
                            : nullptr;
    const auto field = owner ? returnedReceiverField(function) : std::nullopt;
    if (!field)
      return std::nullopt;
    for (std::size_t index = 0; index < owner->declaredFields.size(); ++index)
      if (owner->declaredFields[index].symbol == *field)
        return "r:" + std::to_string(index);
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

  // The loans an accessor body returns when every return borrows a field of
  // its own receiver, directly or through forwarding: a read-only,
  // non-virtual method returning a reference, as semantics'
  // `accessorReceiverFields` admits. Callers keep the result dependent on
  // every returned field.
  std::unordered_set<MirLoanId> accessorReturnLoans(const TextBody &context) {
    std::unordered_set<MirLoanId> loans;
    const auto *function = context.fieldContracts;
    if (function == nullptr || !function->owner || function->staticMember ||
        function->virtualMethod || function->overrideMethod ||
        function->receiverMutability != ReceiverMutability::ReadOnly ||
        function->returnType.kind != SemanticType::Reference)
      return loans;
    bool designated = false;
    for (const auto &block : context.body.blocks) {
      const auto &terminator = block.terminator;
      if (terminator.kind != MirTerminatorKind::Return)
        continue;
      if (!terminator.value || terminator.value->kind != MirOperandKind::Loan)
        return {};
      std::vector<MirLoanId> chain{terminator.value->loan};
      for (std::size_t depth = 0; depth < context.body.loans.size(); ++depth) {
        const auto *forwarded = forwardedLoan(context.body, chain.back());
        if (forwarded == nullptr)
          break;
        chain.push_back(*forwarded);
      }
      const auto *record = context.body.findLoan(chain.back());
      const auto *source =
          record ? context.body.findPlace(record->source) : nullptr;
      if (source == nullptr || source->root != MirPlaceRootKind::This ||
          source->projections.size() != 1 ||
          source->projections.front().kind != MirProjectionKind::Field)
        return {};
      designated = true;
      loans.insert(chain.begin(), chain.end());
    }
    return designated ? loans : std::unordered_set<MirLoanId>{};
  }

  // The class type of a formal or the receiver.
  SemanticType fieldOwnerType(const TextBody &context,
                              const OwnerlessTextField &formal) const {
    if (formal.receiver) {
      const auto owner = context.fieldContracts
                             ? context.fieldContracts->owner
                             : std::optional<HirClassInstanceId>{};
      const auto *instance =
          owner ? program.findClassInstance(*owner) : nullptr;
      return instance ? instance->type : SemanticType(SemanticType::Unknown);
    }
    SemanticType type = formal.parameter < context.types.size()
                            ? context.types[formal.parameter]
                            : SemanticType(SemanticType::Unknown);
    if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
      type = SemanticType(type.arguments.front());
    return type;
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

  // A construction whose read-only Stored loan designates the path at which
  // its constructor stores the part of formal `parameter` that the
  // argument's designated path `held` goes through, one of its fields or the
  // whole value, re-roots the argument's dependency there (L-OWN-02).
  bool publishesFieldRelay(const TextBody &context,
                           const MirInstruction &instruction,
                           std::size_t parameter,
                           std::span<const SymbolId> held) {
    if (!instruction.constructorTarget || *instruction.constructorTarget == 0 ||
        *instruction.constructorTarget > constructorFieldRelays.size() ||
        !instruction.dependentTextPublication || !instruction.loan ||
        held.empty())
      return false;
    const auto constructor = *instruction.constructorTarget;
    const auto *loan = context.body.findLoan(*instruction.loan);
    if (!loan || loan->kind != MirLoanKind::Stored ||
        loan->access != AccessMode::ReadOnly)
      return false;
    const auto path = rerootedTextPath(constructor, parameter, held);
    if (!path || !sharedGroupDesignates(*loan, path->first) ||
        !directTextPath(program, instruction.info.type, path->first))
      return false;
    const BorrowedFieldOrigin expected{
        .resultFields = path->first,
        .origin = BorrowOriginKind::Argument,
        .parameter = parameter,
        .sourceFields = TextFieldPath(held.begin(), held.end()),
        .access = AccessMode::ReadOnly};
    if (std::find(instruction.borrowFields.begin(),
                  instruction.borrowFields.end(),
                  expected) == instruction.borrowFields.end())
      return false;
    publishedFieldRelays.emplace(constructor, parameter, path->second);
    return true;
  }

  // The path at which constructor `constructor` stores the text that formal
  // `parameter` holds at `held`, and the relay key it uses: the field of the
  // formal that `held` starts with, or 0 for the whole formal.
  std::optional<std::pair<TextFieldPath, SymbolId>>
  rerootedTextPath(std::size_t constructor, std::size_t parameter,
                   std::span<const SymbolId> held) const {
    const auto &relays = constructorFieldRelays[constructor - 1];
    for (const SymbolId key : {held.front(), SymbolId{0}}) {
      const auto relay = relays.find({parameter, key});
      if (relay == relays.end())
        continue;
      TextFieldPath path = relay->second;
      path.insert(path.end(), held.begin() + (key == 0 ? 0 : 1), held.end());
      return std::pair{std::move(path), key};
    }
    return std::nullopt;
  }

  // The read-only Stored loan that `instruction` publishes at a direct text
  // field or payload path of its result: a construction, payload
  // construction or call over a local owner's dynamic text (L-OWN-02).
  const MirLoan *textPublicationLoan(const MirBody &body,
                                     const MirInstruction &instruction) const {
    const auto *loan = instruction.loan && instruction.result
                           ? body.findLoan(*instruction.loan)
                           : nullptr;
    if (!loan || loan->kind != MirLoanKind::Stored ||
        loan->access != AccessMode::ReadOnly || loan->designatedFields.empty())
      return nullptr;
    const auto &type = instruction.info.type;
    const auto &path = loan->designatedFields;
    return (type.kind == SemanticType::Enum && path.size() == 1 &&
            directTextPayload(program, type, path.front())) ||
                   (type.kind == SemanticType::Class &&
                    directTextPath(program, type, path))
               ? loan
               : nullptr;
  }

  // A text result that a call returns by value under a loan keeps that
  // loan's source borrowed, so it carries borrowed state whenever the source
  // may hold owner-dependent text. Lowering also keeps a conservative loan on
  // the argument of a call relaying ownerless text, as `relay(text)` does
  // over a literal-backed `text`, and that result carries none. The source's
  // ownerless provenance tells them apart: text known to hold no formal's
  // text or text field needs no borrowed state; any other source does.
  void verifyTextCallBorrowedState(const TextBody &context, std::size_t owner) {
    for (const auto &block : context.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Call ||
            !instruction.result || !instruction.loan ||
            !textType(instruction.info.type) ||
            instruction.info.category != ValueCategory::Value ||
            instruction.info.traits.containsBorrowedState)
          continue;
        const auto *loan = context.body.findLoan(*instruction.loan);
        const auto *source =
            loan ? context.body.findPlace(loan->source) : nullptr;
        if (!source)
          continue;
        const auto held = sources(context, {.kind = MirOperandKind::Loan,
                                            .loan = loan->id,
                                            .type = source->type});
        if (held.known && held.parameters.empty() && held.fields.empty())
          continue;
        fail(context, owner, &instruction,
             "text call result keeps a loan on owner-dependent text but "
             "carries no borrowed state");
      }
  }

  // Which local bindings hold a published owner's dynamic text (L-OWN-02),
  // derived from each publication through copies, moves, field reads,
  // payload extraction, calls returning a formal's text or text field,
  // borrows and loads through returned references; never from the loans'
  // carrier lists, which semantics chose. Each such binding must carry a
  // loan that keeps the owner borrowed: the publication's loan, a loan whose
  // stored dependency chain reaches it, or the relaying call's own Stored
  // loan on that owner.
  void verifyDependentTextCarriers(const TextBody &context, std::size_t owner) {
    const MirBody &body = context.body;
    std::set<MirLoanId> published;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (const auto *loan = textPublicationLoan(body, instruction))
          published.insert(loan->id);
    if (published.empty())
      return;
    std::map<MirValueId, HeldTexts> values;
    std::map<HirBindingId, HeldTexts> bindings;
    std::map<MirTemporaryId, HeldTexts> temporaries;
    // What the referent of a loan from a Borrow or a reference-returning
    // call holds.
    std::map<MirLoanId, HeldTexts> referents;
    std::map<HirBindingId, const MirInstruction *> writers;
    bool changed = true;
    // A view, or a reference to one, holds owner text only as a whole; a
    // class or payload-enum value only at a designated path. Other types,
    // such as an int read through a carrier's reference, hold none.
    const auto holds = [&](const SemanticType &type, const HeldText &text) {
      const auto &held =
          type.kind == SemanticType::Reference && type.arguments.size() == 1
              ? type.arguments.front()
              : type;
      return text.path.empty() ? textType(held)
                               : held.kind == SemanticType::Class ||
                                     held.kind == SemanticType::Enum;
    };
    const auto add = [&](HeldTexts &target, const HeldTexts &held,
                         const SemanticType &type) {
      for (const auto &text : held)
        if (holds(type, text))
          changed = target.insert(text).second || changed;
    };
    // A loan's referent also holds the owner text of each publication its
    // stored dependency chain reaches: a reference to a dependent view or
    // to a carrier's designated field.
    const auto referentTexts = [&](MirLoanId id) {
      HeldTexts held;
      if (const auto found = referents.find(id); found != referents.end())
        held = found->second;
      const auto *loan = body.findLoan(id);
      for (std::size_t depth = 0;
           loan && loan->storedDependency != 0 && depth <= body.loans.size();
           ++depth) {
        if (published.contains(loan->storedDependency))
          held.insert({.loan = loan->storedDependency});
        loan = body.findLoan(loan->storedDependency);
      }
      return held;
    };
    // A reference binding's texts are its referent's, so a dereference
    // keeps them; a field keeps those designated within it.
    const auto placeTexts = [&](const MirPlace &place) {
      HeldTexts held;
      const auto copy = [&](const auto &map, const auto &key) {
        if (const auto found = map.find(key); found != map.end())
          held = found->second;
      };
      if (place.root == MirPlaceRootKind::Binding)
        copy(bindings, place.binding);
      else if (place.root == MirPlaceRootKind::Temporary)
        copy(temporaries, place.temporary);
      else if (place.root == MirPlaceRootKind::Value)
        copy(values, place.value);
      else if (place.root == MirPlaceRootKind::Loan)
        held = referentTexts(place.loan);
      for (const auto &projection : place.projections) {
        if (projection.kind == MirProjectionKind::Dereference)
          continue;
        HeldTexts inner;
        if (projection.kind == MirProjectionKind::Field)
          for (const auto &text : held)
            if (!text.path.empty() && text.path.front() == projection.field)
              inner.insert({.loan = text.loan,
                            .path = TextFieldPath(text.path.begin() + 1,
                                                  text.path.end()),
                            .substitutes = text.substitutes});
        held = std::move(inner);
      }
      std::erase_if(
          held, [&](const HeldText &text) { return !holds(place.type, text); });
      return held;
    };
    const auto operandTexts = [&](const MirOperand &operand) {
      HeldTexts held;
      const auto *place = body.findPlace(operand.place);
      switch (operand.kind) {
      case MirOperandKind::Value:
        if (const auto found = values.find(operand.value);
            found != values.end())
          held = found->second;
        break;
      case MirOperandKind::Loan:
        held = referentTexts(operand.loan);
        if (place)
          for (const auto &text : placeTexts(*place))
            held.insert(text);
        break;
      case MirOperandKind::Copy:
      case MirOperandKind::Move:
      case MirOperandKind::BorrowRead:
      case MirOperandKind::BorrowWrite:
        if (place)
          held = placeTexts(*place);
        break;
      case MirOperandKind::Address:
      case MirOperandKind::Constant:
        break;
      }
      return held;
    };
    // The publication and a relay's own Stored loan name the same owner.
    const auto sameOwner = [&](const MirLoan &relay, const MirLoan &loan) {
      const auto *first = body.findPlace(relay.source);
      const auto *second = body.findPlace(loan.source);
      return first && second && relay.access == loan.access &&
             relay.additionalDependencies.empty() &&
             loan.additionalDependencies.empty() &&
             first->root == second->root && first->binding == second->binding &&
             first->symbol == second->symbol &&
             first->capture == second->capture &&
             first->temporary == second->temporary &&
             first->value == second->value && first->loan == second->loan &&
             first->projections == second->projections;
    };
    // What a source call's text result, or the referent of its returned
    // reference to text, holds: the callee's body-derived returns mapped
    // through the call's arguments and receiver.
    const auto callTexts = [&](const MirInstruction &call) {
      HeldTexts held;
      const auto *target =
          call.functionTarget
              ? program.findFunctionInstance(*call.functionTarget)
              : nullptr;
      if (!target || !program.definedFunction(*target))
        return held;
      const auto &type = target->returnType;
      const bool reference = type.kind == SemanticType::Reference &&
                             type.arguments.size() == 1 &&
                             textType(type.arguments.front());
      if (!textType(type) && !reference)
        return held;
      const auto returned = returnSources(*target);
      for (const auto parameter : returned.parameters)
        if (parameter < call.operands.size())
          for (const auto &text : operandTexts(call.operands[parameter]))
            if (text.path.empty())
              held.insert(text);
      for (const auto &field : returned.fields) {
        const MirOperand *origin =
            field.receiver ? (call.receiver ? &*call.receiver : nullptr)
            : field.parameter < call.operands.size()
                ? &call.operands[field.parameter]
                : nullptr;
        const TextFieldPath path =
            field.payload == 0 ? TextFieldPath{field.field}
                               : TextFieldPath{field.field, field.payload};
        if (origin)
          for (const auto &text : operandTexts(*origin))
            if (text.path == path)
              held.insert({.loan = text.loan, .substitutes = text.substitutes});
      }
      if (reference) {
        if (call.loan)
          add(referents[*call.loan], held, type);
        return held;
      }
      const auto *own = call.loan ? body.findLoan(*call.loan) : nullptr;
      if (!own || own->kind != MirLoanKind::Stored)
        return held;
      HeldTexts relayed;
      for (auto text : held) {
        if (const auto *loan = body.findLoan(text.loan);
            loan && sameOwner(*own, *loan) &&
            (own->designatedFields.empty() ||
             own->designatedFields == loan->designatedFields))
          text.substitutes.insert(own->id);
        relayed.insert(std::move(text));
      }
      return relayed;
    };
    while (changed) {
      changed = false;
      for (const auto &block : body.blocks) {
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone)
            continue;
          HeldTexts produced;
          if (const auto *loan = textPublicationLoan(body, instruction)) {
            produced.insert({.loan = loan->id, .path = loan->designatedFields});
            for (const auto &dependency : loan->additionalDependencies)
              if (dependency.access == AccessMode::ReadOnly &&
                  directTextPath(program, instruction.info.type,
                                 dependency.designatedFields))
                produced.insert(
                    {.loan = loan->id, .path = dependency.designatedFields});
          }
          const bool single = instruction.operands.size() == 1;
          const auto forward = [&] {
            if (single)
              for (const auto &text : operandTexts(instruction.operands[0]))
                produced.insert(text);
          };
          switch (instruction.kind) {
          case MirInstructionKind::Load:
          case MirInstructionKind::Move:
          case MirInstructionKind::CallInput:
          case MirInstructionKind::Initialize:
          case MirInstructionKind::Assign:
            forward();
            break;
          case MirInstructionKind::Borrow:
            if (single && instruction.loan)
              add(referents[*instruction.loan],
                  operandTexts(instruction.operands[0]),
                  instruction.operands[0].type);
            break;
          case MirInstructionKind::Compute:
            if (instruction.operation == MirOperation::Identity) {
              forward();
            } else if (instruction.operation == MirOperation::PayloadExtract &&
                       single && instruction.enumVariant &&
                       instruction.payloadIndex) {
              const auto &subject = instruction.operands[0];
              const auto *enumeration = program.findPayloadEnum(
                  subject.type.kind == SemanticType::Reference &&
                          subject.type.arguments.size() == 1
                      ? subject.type.arguments.front()
                      : subject.type);
              const auto *variant =
                  enumeration && *instruction.enumVariant <
                                     enumeration->variants.size()
                      ? &enumeration->variants[*instruction.enumVariant]
                      : nullptr;
              if (variant &&
                  *instruction.payloadIndex < variant->payloadSymbols.size()) {
                const TextFieldPath payload{
                    variant->payloadSymbols[*instruction.payloadIndex]};
                for (const auto &text : operandTexts(subject))
                  if (text.path == payload)
                    produced.insert(
                        {.loan = text.loan, .substitutes = text.substitutes});
              }
            }
            break;
          case MirInstructionKind::Call:
            if (instruction.intrinsic == IntrinsicKind::Move)
              forward();
            else
              for (const auto &text : callTexts(instruction))
                produced.insert(text);
            break;
          default:
            break;
          }
          if (produced.empty())
            continue;
          if (instruction.result)
            add(values[*instruction.result], produced, instruction.info.type);
          const auto *destination =
              instruction.destination ? body.findPlace(*instruction.destination)
                                      : nullptr;
          if (!destination || !destination->projections.empty())
            continue;
          if (destination->root == MirPlaceRootKind::Binding) {
            add(bindings[destination->binding], produced, destination->type);
            writers.emplace(destination->binding, &instruction);
          } else if (destination->root == MirPlaceRootKind::Temporary) {
            add(temporaries[destination->temporary], produced,
                destination->type);
          }
        }
        // A block parameter holds what each incoming argument holds.
        const auto edge = [&](MirBlockId target,
                              const std::vector<MirOperand> &arguments) {
          const auto *successor = body.findBlock(target);
          for (std::size_t index = 0; successor && index < arguments.size() &&
                                      index < successor->parameters.size();
               ++index)
            add(values[successor->parameters[index].value],
                operandTexts(arguments[index]),
                successor->parameters[index].type);
        };
        edge(block.terminator.target, block.terminator.targetArguments);
        edge(block.terminator.elseTarget, block.terminator.elseArguments);
        for (const auto &target : block.terminator.switchTargets)
          edge(target.target, target.arguments);
      }
    }
    for (const auto &[binding, held] : bindings)
      for (const auto &text : held) {
        const auto retains = [&](const MirLoan &candidate) {
          if (std::find(candidate.carriers.begin(), candidate.carriers.end(),
                        binding) == candidate.carriers.end())
            return false;
          const MirLoan *loan = &candidate;
          for (std::size_t depth = 0; loan && depth <= body.loans.size();
               ++depth) {
            if (loan->id == text.loan || text.substitutes.contains(loan->id))
              return true;
            loan = loan->storedDependency != 0
                       ? body.findLoan(loan->storedDependency)
                       : nullptr;
          }
          return false;
        };
        if (std::none_of(body.loans.begin(), body.loans.end(), retains)) {
          fail(context, owner, writers[binding],
               "local binding holding dependent text does not carry a loan "
               "that retains its owner");
          break;
        }
      }
  }

  // The payload construction that is a constructor field initializer's
  // whole argument, whose stored text that initializer accounts for.
  bool fieldInitializerValue(const TextBody &context,
                             const MirInstruction &instruction) const {
    const auto *value = context.constructor && instruction.result
                            ? context.body.findValue(*instruction.result)
                            : nullptr;
    return value != nullptr &&
           std::any_of(context.constructor->initializers.begin(),
                       context.constructor->initializers.end(),
                       [&](const auto &initializer) {
                         return initializer.kind ==
                                    ConstructorInitializerTargetKind::Field &&
                                initializer.arguments.size() == 1 &&
                                initializer.arguments.front() ==
                                    value->sourceValue &&
                                initializer.targetType == value->info.type;
                       });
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
    for (const MirOperand *current = &operand;
         current->kind == MirOperandKind::Value;) {
      const auto *producer = definition(context.body, current->value);
      if (producer == nullptr || producer->operands.size() != 1)
        break;
      inputs.wholeRelayProducers.insert(producer->id);
      current = &producer->operands.front();
    }
  }

  void payloadInitializerTextInputs(
      const TextBody &context, const MirConstructorInitializer &initializer,
      bool diagnose, InitializerTextInputs &inputs,
      std::map<std::size_t, std::size_t> &uses, FieldUses &fieldUses) {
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
      if (!source.known && diagnose)
        fail(context, context.constructor->id, producer,
             "text payload initializer has no independent ownerless input "
             "proof");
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

  // A construction whose result carries a read-only Stored loan designating
  // one direct text field publishes the argument for that field as dependent
  // text: the loan, not an ownerless proof, keeps the text valid.
  bool publishesText(const TextBody &context, const MirInstruction &instruction,
                     std::size_t index) {
    const auto constructor = *instruction.constructorTarget;
    const auto &fields = constructorTextFields[constructor - 1];
    const auto field = fields.find(index);
    const auto *loan =
        instruction.loan ? context.body.findLoan(*instruction.loan) : nullptr;
    if (!instruction.dependentTextPublication || field == fields.end() ||
        !loan || loan->kind != MirLoanKind::Stored ||
        loan->access != AccessMode::ReadOnly ||
        !sharedGroupDesignates(*loan, field->second) ||
        !directTextPath(program, instruction.info.type, field->second))
      return false;
    const BorrowedFieldOrigin expected{.resultFields = field->second,
                                       .origin = BorrowOriginKind::Argument,
                                       .parameter = index,
                                       .access = AccessMode::ReadOnly};
    if (std::find(instruction.borrowFields.begin(),
                  instruction.borrowFields.end(),
                  expected) == instruction.borrowFields.end())
      return false;
    publishedFormals.emplace(constructor, index);
    return true;
  }

  // A checked accessor can store dependent text in a local owned container.
  // This discharges the ownerless-text obligation only: ordinary MIR borrow
  // verification still proves access, loan validity and destination lifetime.
  bool retainedLocalAccessorWrite(const TextBody &context,
                                  const MirInstruction &instruction) {
    const auto &body = context.body;
    const auto *destination = instruction.destination
                                  ? body.findPlace(*instruction.destination)
                                  : nullptr;
    if (!destination || destination->root != MirPlaceRootKind::Loan ||
        !destination->projections.empty())
      return false;
    const auto *loan = body.findLoan(destination->loan);
    const auto *owner = loan ? body.findPlace(loan->source) : nullptr;
    if (!loan || loan->kind != MirLoanKind::CallResult ||
        loan->access != AccessMode::Mutable || !owner ||
        owner->root != MirPlaceRootKind::Binding ||
        !owner->projections.empty() ||
        owner->type.kind == SemanticType::Reference ||
        std::find(context.bindings.begin(), context.bindings.end(),
                  owner->binding) != context.bindings.end())
      return false;
    const MirInstruction *producer = nullptr;
    for (const auto &block : body.blocks)
      for (const auto &candidate : block.instructions)
        if (candidate.loan == loan->id &&
            candidate.hirValue == loan->producedBy &&
            candidate.kind == MirInstructionKind::Call) {
          if (producer)
            return false;
          producer = &candidate;
        }
    if (!producer || producer->dispatch != CallDispatch::Static ||
        !producer->functionTarget || !producer->receiver ||
        producer->borrowOrigin != BorrowOriginKind::Receiver ||
        !producer->borrowFields.empty() || !producer->borrowArguments.empty() ||
        borrowSourceForOperand(body, *producer->receiver, 0) != owner->id)
      return false;
    const auto *callee =
        program.findFunctionInstance(*producer->functionTarget);
    if (!callee || callee->definitionKind != MirDefinitionKind::Source ||
        !std::any_of(callee->body.loans.begin(), callee->body.loans.end(),
                     [&](const auto &entry) {
                       const auto *formal =
                           callee->body.findPlace(entry.source);
                       return formal &&
                              formal->root == MirPlaceRootKind::This &&
                              ownedContentEntry(callee->body, entry, &program);
                     }))
      return false;
    auto [cached, fresh] = retainingInputFlows.try_emplace(&body);
    if (fresh)
      cached->second = carrierAnalysis.flow(body);
    const auto &flow = cached->second;
    const auto inputs = flow.storeInputs.find(instruction.id);
    const auto targets = flow.storeTargets.find(instruction.id);
    if (!flow.effectsComplete || inputs == flow.storeInputs.end() ||
        !inputs->second || inputs->second->empty() ||
        targets == flow.storeTargets.end() || targets->second.size() != 1 ||
        targets->second.front() !=
            MirCarrierRoot{MirPlaceRootKind::Binding, owner->binding})
      return false;
    return std::all_of(inputs->second->begin(), inputs->second->end(),
                       [&](MirLoanId id) {
                         const auto *held = body.findLoan(id);
                         return held && held->kind == MirLoanKind::Stored &&
                                held->access == AccessMode::ReadOnly &&
                                !held->parent && !held->storedDependency &&
                                !held->lifecycleBound && !held->escapes;
                       });
  }

  // Array construction carries its operands' owners by value. Discharge the
  // ownerless-only storage rule only when independent flow reconstructs live
  // shared groups for this exact aggregate. Subsequent stores, indexed reads
  // and return publication still undergo ordinary lifetime verification.
  bool retainedInlineTextAggregate(const TextBody &context,
                                   const MirInstruction &instruction) {
    if (!context.function || instruction.kind != MirInstructionKind::Compute ||
        instruction.operation != MirOperation::Aggregate ||
        !instruction.result || instruction.loan ||
        instruction.info.type.kind != SemanticType::Array ||
        !inlineTextType(instruction.info.type))
      return false;
    auto [cached, fresh] = retainingInputFlows.try_emplace(&context.body);
    if (fresh)
      cached->second = carrierAnalysis.flow(context.body);
    const auto &flow = cached->second;
    const auto inputs = flow.reads.find(instruction.id);
    const auto expired = flow.unavailableReads.find(instruction.id);
    if (!flow.effectsComplete || inputs == flow.reads.end() ||
        !inputs->second || inputs->second->empty() ||
        expired == flow.unavailableReads.end() || !expired->second ||
        !expired->second->empty())
      return false;
    return std::all_of(
        inputs->second->begin(), inputs->second->end(), [&](MirLoanId id) {
          const auto *held = context.body.findLoan(id);
          return held && held->kind == MirLoanKind::Stored &&
                 held->access == AccessMode::ReadOnly && !held->parent &&
                 !held->storedDependency && !held->lifecycleBound &&
                 !held->escapes && !held->twoPhase &&
                 std::all_of(held->additionalDependencies.begin(),
                             held->additionalDependencies.end(),
                             [](const auto &part) {
                               return !part.parent &&
                                      part.access == AccessMode::ReadOnly;
                             });
        });
  }

  bool retainedTextWrite(const TextBody &context,
                         const MirInstruction &instruction) {
    const auto *function = context.function;
    if (!function || instruction.kind != MirInstructionKind::Assign ||
        instruction.operands.size() != 1)
      return false;
    if (retainedLocalAccessorWrite(context, instruction))
      return true;
    const auto source = sources(context, instruction.operands.front());
    if (!source.known || source.parameters.empty() || !source.fields.empty())
      return false;
    // Preserve explicitly declared ownerless obligations. A modeled write
    // only discharges its own use; a different escape in this body still
    // contributes to the independently derived requirement set.
    for (const auto parameter : source.parameters)
      if (parameter >= function->parameterTypes.size() ||
          !textType(function->parameterTypes[parameter]) ||
          std::find(function->ownerlessTextParameters.begin(),
                    function->ownerlessTextParameters.end(),
                    parameter) != function->ownerlessTextParameters.end())
        return false;
    auto [cached, fresh] = retainingWrites.try_emplace(function->id);
    if (fresh)
      cached->second = carrierAnalysis.retainingStores(function->id);
    if (!cached->second.complete)
      return false;
    const auto write = cached->second.writeEffects.find(instruction.id);
    if (write == cached->second.writeEffects.end())
      return false;
    return std::all_of(source.parameters.begin(), source.parameters.end(),
                       [&](std::size_t parameter) {
                         return std::any_of(
                             write->second.begin(), write->second.end(),
                             [&](const auto &effect) {
                               return mirRetainingParameterIndex(
                                          function->body,
                                          function->parameterTypes,
                                          function->parameterBindings,
                                          effect.source) == parameter;
                             });
                       });
  }

  void unrepresentedRetention(const TextBody &context, std::size_t owner,
                              MirBlockId block,
                              const MirInstruction &instruction,
                              std::string message) {
    result.errors.push_back(
        {.bodyKind = context.body.kind,
         .owner = owner,
         .block = block,
         .instruction = instruction.id,
         .message = std::move(message),
         .borrow = {.kind = MirBorrowRejectionKind::UnrepresentedRetention}});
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

  // The binding or receiver that an operand reads or borrows from.
  std::optional<MirCarrierRoot> operandRoot(const MirBody &body,
                                            const MirOperand &operand,
                                            std::size_t depth) {
    const auto placeRoot =
        [&](const auto &self, MirPlaceId id,
            std::size_t limit) -> std::optional<MirCarrierRoot> {
      const auto *place = body.findPlace(id);
      if (!place || place->capture || limit == 0)
        return std::nullopt;
      if (place->root == MirPlaceRootKind::Binding)
        return MirCarrierRoot{place->root, place->binding};
      if (place->root == MirPlaceRootKind::This)
        return MirCarrierRoot{place->root, 0};
      if (place->root == MirPlaceRootKind::Loan)
        if (const auto *loan = body.findLoan(place->loan))
          return self(self, loan->source, limit - 1);
      if (place->root == MirPlaceRootKind::Value)
        return operandRoot(
            body, {.kind = MirOperandKind::Value, .value = place->value},
            limit - 1);
      return std::nullopt;
    };
    if (depth == 0)
      return std::nullopt;
    if (operand.kind == MirOperandKind::Loan) {
      const auto *loan = body.findLoan(operand.loan);
      return loan ? placeRoot(placeRoot, loan->source, depth) : std::nullopt;
    }
    if (operand.kind == MirOperandKind::Value) {
      const auto *producer = definition(body, operand.value);
      if (!producer || producer->operands.empty())
        return std::nullopt;
      return operandRoot(body, producer->operands.front(), depth - 1);
    }
    return placeRoot(placeRoot, operand.place, depth);
  }

  // A body stores an input only where its signature's lifetimes allow (RFC
  // 0004). The stores are derived from the body, so a helper's count too.
  void verifyDeclaredStores(const MirFunctionInstance &function) {
    if (function.declaredStores.empty() ||
        function.definitionKind != MirDefinitionKind::Source ||
        program.checkedPackageDefinition(function.id))
      return;
    const auto input =
        [&](const MirCarrierRoot &root) -> std::optional<std::size_t> {
      if (root.kind == MirPlaceRootKind::This)
        return 0;
      const auto index =
          mirRetainingParameterIndex(function.body, function.parameterTypes,
                                     function.parameterBindings, root);
      return index ? std::optional{*index + 1} : std::nullopt;
    };
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto &writes = retainedBy(function).writeEffects;
        const auto found = writes.find(instruction.id);
        if (instruction.tombstone || found == writes.end())
          continue;
        for (const auto &effect : found->second)
          for (const auto &store : function.declaredStores)
            if (!store.permitted &&
                (store.source == 0 ||
                 (store.source <= function.parameterTypes.size() &&
                  mirTypeMayHoldBorrow(
                      program, function.parameterTypes[store.source - 1]))) &&
                input(effect.destination) == store.destination &&
                input(effect.source) == store.source) {
              result.errors.push_back(
                  {.bodyKind = function.body.kind,
                   .owner = function.id,
                   .block = block.id,
                   .instruction = instruction.id,
                   .message = "a body stores an input its signature's "
                              "lifetimes do not allow",
                   .borrow = {.kind = MirBorrowRejectionKind::UndeclaredStore,
                              .storeDestination = store.destination,
                              .storeSource = store.source}});
              return;
            }
      }
    // A call whose stores are unknown, given both a destination and an input
    // that may not be stored in it, could store it. So could a call whose
    // writes only this body's flow assumes, as for a lambda: the signature
    // check above sees only the writes its summary states.
    const auto &flow = carriers(function.body);
    const auto &stated = retainedBy(function).writeEffects;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const bool unknown =
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) !=
            flow.incompleteEffectInstructions.end();
        const auto assumed = flow.storeTargets.find(instruction.id);
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Call ||
            (!unknown &&
             (assumed == flow.storeTargets.end() || assumed->second.empty() ||
              stated.contains(instruction.id))))
          continue;
        std::set<std::size_t> inputs;
        const auto add = [&](const MirOperand &operand) {
          if (const auto root = operandRoot(function.body, operand, 8))
            if (const auto index = input(*root))
              inputs.insert(*index);
        };
        for (const auto &operand : instruction.operands)
          add(operand);
        if (instruction.receiver)
          add(*instruction.receiver);
        for (const auto &store : function.declaredStores)
          if (!store.permitted && inputs.contains(store.destination) &&
              inputs.contains(store.source) &&
              (store.source == 0 ||
               mirTypeMayHoldBorrow(
                   program, function.parameterTypes[store.source - 1]))) {
            result.errors.push_back(
                {.bodyKind = function.body.kind,
                 .owner = function.id,
                 .block = block.id,
                 .instruction = instruction.id,
                 .message = "unresolved stores may break declared lifetimes",
                 .borrow = {.kind = MirBorrowRejectionKind::UnresolvedStore}});
            return;
          }
      }
  }

  // A callee whose signature lets it keep a borrow of a reference argument
  // needs that argument kept borrowed. Only two kinds can be: this body's own
  // local, held by a Stored loan and kept in another local, and a read-only
  // reference formal, whose caller answers for it. Anything else is rejected.
  void verifyReferentStores(const TextBody &context, std::size_t owner) {
    const MirBody &body = context.body;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *target =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target ||
            target->parameterBindings.size() != target->parameterTypes.size())
          continue;
        for (const auto &store : target->declaredStores) {
          // An override's body is unknown, so a store it may perform needs a
          // known input and destination here.
          const bool unresolved =
              instruction.dispatch == CallDispatch::Virtual && store.assumed &&
              !store.referent &&
              !declaredStoreResolved(context, instruction, *target, store);
          if (!unresolved &&
              (!store.referent ||
               referentProtected(body, instruction, *target, store)))
            continue;
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "a call may keep a borrow that nothing protects",
               .borrow = {.kind = MirBorrowRejectionKind::UnprotectedStore}});
          break;
        }
      }
  }

  bool declaredStoreResolved(const TextBody &context,
                             const MirInstruction &call,
                             const MirFunctionInstance &target,
                             const DeclaredStore &store) {
    if (store.source == 0 || store.source > call.operands.size())
      return false;
    const auto &type = target.parameterTypes[store.source - 1];
    if (!mirTypeMayHoldBorrow(program, type))
      return true;
    if (textType(type) && context.body.kind != MirBodyKind::Lambda &&
        sources(context, call.operands[store.source - 1]).known)
      return true;
    const auto &flow = carriers(context.body);
    const auto inputs = flow.retainingInputs.find(call.id);
    const auto targets = flow.storeTargets.find(call.id);
    if (inputs == flow.retainingInputs.end() ||
        targets == flow.storeTargets.end() || targets->second.empty())
      return false;
    const auto input =
        inputs->second.find({MirPlaceRootKind::Binding,
                             target.parameterBindings[store.source - 1]});
    return input != inputs->second.end() && input->second &&
           !input->second->empty();
  }

  bool referentProtected(const MirBody &body, const MirInstruction &call,
                         const MirFunctionInstance &target,
                         const DeclaredStore &store) {
    if (store.source == 0 || store.source > call.operands.size() ||
        store.source > target.parameterBindings.size())
      return false;
    const auto &flow = carriers(body);
    const auto writes = flow.storeInputsByTarget.find(call.id);
    const bool resolved =
        writes != flow.storeInputsByTarget.end() && !writes->second.empty();
    const MirOperand *argument = &call.operands[store.source - 1];
    if (argument->kind == MirOperandKind::Value)
      if (const auto *stage = definition(body, argument->value);
          stage && stage->kind == MirInstructionKind::CallInput &&
          stage->operands.size() == 1)
        argument = &stage->operands.front();
    const auto formal = argument->kind == MirOperandKind::Loan
                            ? mirReferentFormal(body, argument->loan)
                        : argument->kind == MirOperandKind::BorrowRead
                            ? mirReferentFormalPlace(body, argument->place)
                            : std::nullopt;
    const auto *loan = argument->kind == MirOperandKind::Loan
                           ? body.findLoan(argument->loan)
                           : nullptr;
    const auto *source = loan ? body.findPlace(loan->source) : nullptr;
    const bool local =
        loan && loan->kind == MirLoanKind::Stored &&
        loan->access == AccessMode::ReadOnly && !loan->entry && source &&
        source->root == MirPlaceRootKind::Binding && !source->capture &&
        std::all_of(source->projections.begin(), source->projections.end(),
                    [](const auto &part) {
                      return part.kind == MirProjectionKind::Field;
                    });
    if (!formal && !local)
      return false;
    const auto declared = [&](const MirCarrierRoot &root) {
      return formal &&
             std::any_of(body.referentStores.begin(), body.referentStores.end(),
                         [&](const MirReferentStore &row) {
                           return row.source == *formal &&
                                  (row.destination == 0
                                       ? root.kind == MirPlaceRootKind::This
                                       : root.kind ==
                                                 MirPlaceRootKind::Binding &&
                                             root.identity == row.destination);
                         });
    };
    // This body passes both on, and its own signature declares the store.
    if (!resolved) {
      const MirOperand *destination =
          store.destination == 0 ? (call.receiver ? &*call.receiver : nullptr)
          : store.destination <= call.operands.size()
              ? &call.operands[store.destination - 1]
              : nullptr;
      const auto root =
          destination ? operandRoot(body, *destination, 8) : std::nullopt;
      return root && declared(*root);
    }
    return std::all_of(
        writes->second.begin(), writes->second.end(), [&](const auto &write) {
          const MirCarrierRoot &root = write.first;
          if (root.kind != MirPlaceRootKind::This &&
              root.kind != MirPlaceRootKind::Binding)
            return false;
          const bool held =
              formal || (write.second &&
                         std::find(write.second->begin(), write.second->end(),
                                   loan->id) != write.second->end());
          if (!mirCallerStorage(body, root) && !mirMovedFormal(body, root))
            return held;
          return declared(root);
        });
  }

  // Text that an object carries moves with it. A callee whose stores are not
  // resolved may keep the object, and this body would no longer know it.
  void verifyMovedText(const TextBody &context, std::size_t owner,
                       MirBlockId block, const MirInstruction &instruction) {
    if (instruction.kind != MirInstructionKind::Call ||
        instruction.dispatch != CallDispatch::Static ||
        !instruction.functionTarget)
      return;
    // Callers pass only ownerless text where a formal requires it.
    const auto stored = [&](const MirLoan &loan) {
      const auto *source =
          loan.entry ? context.body.findPlace(loan.source) : nullptr;
      const auto index =
          context.function && source && source->projections.empty() &&
                  source->root == MirPlaceRootKind::Binding &&
                  textType(source->type)
              ? mirRetainingParameterIndex(context.body,
                                           context.function->parameterTypes,
                                           context.function->parameterBindings,
                                           {source->root, source->binding})
              : std::nullopt;
      return loan.kind == MirLoanKind::Stored &&
             !(index &&
               std::find(context.function->ownerlessTextParameters.begin(),
                         context.function->ownerlessTextParameters.end(),
                         *index) !=
                   context.function->ownerlessTextParameters.end());
    };
    if (std::none_of(context.body.loans.begin(), context.body.loans.end(),
                     stored))
      return;
    const auto *target =
        program.findFunctionInstance(*instruction.functionTarget);
    if (!target)
      return;
    for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                index < instruction.operands.size();
         ++index) {
      if (target->parameterTypes[index].kind != SemanticType::Class)
        continue;
      const auto &operand = instruction.operands[index];
      const auto *producer = operand.kind == MirOperandKind::Value
                                 ? definition(context.body, operand.value)
                                 : nullptr;
      if (!producer || retainedBy(*target).complete)
        continue;
      const auto &flow = carriers(context.body);
      const auto read = flow.reads.find(producer->id);
      if (read == flow.reads.end() || !read->second ||
          std::none_of(read->second->begin(), read->second->end(),
                       [&](MirLoanId id) {
                         const auto *loan = context.body.findLoan(id);
                         return loan && stored(*loan);
                       }) ||
          !storesText(target->parameterTypes[index]) ||
          !hasMutableRetainingDestination(program, *target))
        continue;
      unrepresentedRetention(context, owner, block, instruction,
                             "moved text crosses unresolved retaining effects");
    }
  }

  // Whether a function may leave a text input somewhere that outlives the call,
  // following that input alone. Other things the function does may be unknown.
  bool mayKeep(const MirFunctionInstance &function, std::size_t input) {
    if (program.checkedPackageDefinition(function.id))
      if (const auto recorded = recordedFollow(function, input + 1))
        return recorded->kept;
    if (input >= function.parameterBindings.size() ||
        function.parameterBindings.size() != function.parameterTypes.size())
      return true;
    return follow(KeptInput{.function = function.id, .parameter = input + 1})
        .kept;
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
    if (constructor && program.packageConstructor(constructor->id))
      return {.result = true}; // It writes only the new object.
    if (function && program.checkedPackageDefinition(function->id))
      if (const auto recorded = recordedFollow(*function, input.parameter))
        return *recorded;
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

  // Whether a loan borrows something for an object to hold, for this body only.
  static bool heldHere(const MirBody &body, MirLoanId id) {
    const auto *loan = body.findLoan(id);
    return loan && loan->kind == MirLoanKind::Stored && !loan->entry &&
           loan->access == AccessMode::ReadOnly && mirBodyDependency(body, id);
  }

  // Text or a reference must stay borrowed for as long as something holds it.
  // That needs the holder's contents to be known, or the loan to name it.
  void verifyHeldBorrows(const TextBody &context, std::size_t owner) {
    const auto &body = context.body;
    if (std::none_of(
            body.loans.begin(), body.loans.end(),
            [&](const MirLoan &loan) { return heldHere(body, loan.id); }))
      return;
    const auto &flow = carriers(body);
    const auto holds = [&](const MirCarriedLoans &held) {
      return held && std::any_of(held->begin(), held->end(), [&](MirLoanId id) {
               return heldHere(body, id);
             });
    };
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        bool lost = false;
        if (const auto hidden = flow.hiddenStores.find(instruction.id);
            hidden != flow.hiddenStores.end())
          for (const auto &[root, held] : hidden->second)
            lost = lost ||
                   (root.kind == MirPlaceRootKind::Binding && held &&
                    std::any_of(held->begin(), held->end(), [&](MirLoanId id) {
                      const auto *loan = body.findLoan(id);
                      return heldHere(body, id) &&
                             std::find(loan->carriers.begin(),
                                       loan->carriers.end(),
                                       root.identity) == loan->carriers.end();
                    }));
        // An object moved into a result whose contents are unknown.
        if (!lost && !instruction.loan &&
            std::find(flow.unknownResults.begin(), flow.unknownResults.end(),
                      instruction.id) != flow.unknownResults.end() &&
            storesText(instruction.info.type, true))
          for (const auto &operand : instruction.operands) {
            const auto *producer = operand.kind == MirOperandKind::Value
                                       ? definition(body, operand.value)
                                       : nullptr;
            if (!producer || operand.type.kind != SemanticType::Class)
              continue;
            const auto read = flow.reads.find(producer->id);
            lost = lost || (read != flow.reads.end() && holds(read->second) &&
                            storesText(operand.type, true));
          }
        if (lost)
          unrepresentedRetention(context, owner, block.id, instruction,
                                 "held borrow is hidden by unknown contents");
      }
  }

  // An object whose only borrow would be text in a field of its own.
  bool textRecord(const SemanticType &root) const {
    if (root.kind != SemanticType::Class || !root.arguments.empty())
      return false;
    std::vector<const SemanticType *> pending{&root};
    std::set<const SemanticType *> visited;
    while (!pending.empty()) {
      const auto *type = pending.back();
      pending.pop_back();
      if (!visited.insert(type).second || textType(*type) ||
          !storesText(*type, true))
        continue;
      if (const auto *choice = program.findPayloadEnum(*type);
          choice && type->arguments.empty()) {
        for (const auto &variant : choice->variants)
          for (const auto &payload : variant.payloadTypes)
            pending.push_back(&payload);
        continue;
      }
      const auto *record =
          type->kind == SemanticType::Class && type->arguments.empty()
              ? findMirClassByType(program, *type, MirClassTypeMatch::First)
              : nullptr;
      if (!record || !record->bases.empty())
        return false;
      for (const auto &field : record->declaredFields)
        pending.push_back(&field.type);
    }
    return true;
  }

  // A record formal that the function's contract requires to hold only text
  // without an owner.
  bool contractRecord(const TextBody &context, const MirOperand &operand) {
    if (!context.fieldContracts)
      return false;
    const auto *place = context.body.findPlace(operand.place);
    for (auto value = place ? 0 : operand.value; value && !place;) {
      const auto *producer = definition(context.body, value);
      if (!producer || producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::CallInput &&
           producer->kind != MirInstructionKind::Move &&
           producer->kind != MirInstructionKind::Load))
        return false;
      place = context.body.findPlace(producer->operands.front().place);
      value = producer->operands.front().value;
    }
    if (!place || place->root != MirPlaceRootKind::Binding ||
        !place->projections.empty())
      return false;
    const auto formal = std::find(context.bindings.begin(),
                                  context.bindings.end(), place->binding);
    const auto index = std::size_t(formal - context.bindings.begin());
    const auto &fields = context.fieldContracts->ownerlessTextFields;
    return index < context.types.size() && textRecord(context.types[index]) &&
           std::any_of(
               fields.begin(), fields.end(),
               [&](const auto &field) {
                 return !field.receiver && field.parameter == index;
               });
  }

  // A record passed under such a contract must not hold text borrowed here.
  void verifyContractRecords(const TextBody &context, std::size_t owner,
                             MirBlockId block,
                             const MirInstruction &instruction) {
    const auto *target =
        instruction.kind == MirInstructionKind::Call &&
                instruction.dispatch == CallDispatch::Static &&
                instruction.functionTarget
            ? program.findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    if (!target || target->ownerlessTextFields.empty())
      return;
    const auto &body = context.body;
    const auto heldText = [&](MirLoanId id) {
      const auto *loan = body.findLoan(id);
      return heldHere(body, id) && loan->producedBy != 0 &&
             std::any_of(body.values.begin(), body.values.end(),
                         [&](const MirValue &value) {
                           return value.sourceValue == loan->producedBy &&
                                  textType(value.info.type);
                         });
    };
    for (const auto &field : target->ownerlessTextFields) {
      const auto *operand =
          field.receiver
              ? (instruction.receiver ? &*instruction.receiver : nullptr)
          : field.parameter < instruction.operands.size()
              ? &instruction.operands[field.parameter]
              : nullptr;
      const auto *producer = operand && operand->kind == MirOperandKind::Value
                                 ? definition(body, operand->value)
                                 : nullptr;
      if (!producer)
        continue;
      const auto &flow = carriers(body);
      const auto read = flow.reads.find(producer->id);
      if (read == flow.reads.end() || !read->second)
        continue;
      // Through a reference, also what was stored in the owner it reaches.
      const auto reaches = [&](MirLoanId id) {
        if (heldText(id))
          return true;
        std::set<MirLoanId> visited;
        std::vector<MirLoanId> pending{id};
        while (!pending.empty()) {
          const auto *loan = body.findLoan(pending.back());
          pending.pop_back();
          if (!loan || !visited.insert(loan->id).second)
            continue;
          pending.push_back(loan->parent);
          const auto *place = body.findPlace(loan->source);
          if (place && place->root == MirPlaceRootKind::Loan)
            pending.push_back(place->loan);
          if (!place || place->root != MirPlaceRootKind::Binding)
            continue;
          const MirCarrierRoot root{MirPlaceRootKind::Binding, place->binding};
          for (const auto &[store, targets] : flow.storeInputsByTarget) {
            (void)store;
            if (const auto held = targets.find(root);
                held != targets.end() && held->second &&
                std::any_of(held->second->begin(), held->second->end(),
                            heldText))
              return true;
          }
        }
        return false;
      };
      if (std::none_of(read->second->begin(), read->second->end(), reaches))
        continue;
      unrepresentedRetention(context, owner, block, instruction,
                             "a record's borrowed text outlives the call");
      return;
    }
  }

  bool guardType(const SemanticType &type) const {
    return mirGuardType(program, type);
  }

  // Whether an operand addresses something that a guard points to.
  bool guardedStorage(const MirBody &body, const MirOperand &operand) const {
    std::set<MirValueId> values;
    std::set<MirPlaceId> places;
    std::set<MirLoanId> loans;
    const auto visit = [&](const auto &self, const MirOperand &input) -> bool {
      const auto loan = [&](MirLoanId id) {
        const auto *borrow = body.findLoan(id);
        if (!borrow || !loans.insert(id).second)
          return false;
        const auto source = [&](MirPlaceId place) {
          return self(self, {.kind = MirOperandKind::Copy, .place = place});
        };
        return source(borrow->source) ||
               std::any_of(
                   borrow->additionalDependencies.begin(),
                   borrow->additionalDependencies.end(),
                   [&](const auto &part) { return source(part.source); });
      };
      if (input.loan && loan(input.loan))
        return true;
      if (const auto *place = body.findPlace(input.place)) {
        if (!places.insert(place->id).second)
          return false;
        if (guardType(place->type))
          return true;
        if (place->root == MirPlaceRootKind::Binding)
          // The root of a field, or what a reference binding refers to.
          for (const auto &other : body.places)
            if (other.root == MirPlaceRootKind::Binding &&
                other.binding == place->binding && other.projections.empty() &&
                guardType(other.type))
              return true;
        if (place->root == MirPlaceRootKind::Binding &&
            !place->projections.empty() &&
            place->projections.front().kind == MirProjectionKind::Dereference)
          for (const auto &held : body.loans)
            if (std::find(held.carriers.begin(), held.carriers.end(),
                          place->binding) != held.carriers.end() &&
                loan(held.id))
              return true;
        if (place->root == MirPlaceRootKind::Loan)
          return loan(place->loan);
        return place->root == MirPlaceRootKind::Value &&
               self(self,
                    {.kind = MirOperandKind::Value, .value = place->value});
      }
      if (input.kind != MirOperandKind::Value ||
          !values.insert(input.value).second)
        return false;
      const auto *producer = definition(body, input.value);
      return producer &&
             ((producer->loan && loan(*producer->loan)) ||
              (producer->kind == MirInstructionKind::CallInput &&
               std::any_of(
                   producer->operands.begin(), producer->operands.end(),
                   [&](const auto &part) { return self(self, part); })));
    };
    return visit(visit, operand);
  }

  // What a guard points to outlives the guard, and no borrow of the guard lasts
  // as long. So nothing borrowed may be stored there.
  void verifyGuardedStores(const TextBody &context, std::size_t owner) {
    const auto &body = context.body;
    if (std::none_of(body.places.begin(), body.places.end(),
                     [&](const auto &place) { return guardType(place.type); }))
      return;
    const auto reportGuarded = [&](MirBlockId block,
                                   MirInstructionId instruction) {
      // This explains any other rejection of the same store.
      std::erase_if(result.errors, [&](const auto &error) {
        return error.bodyKind == body.kind && error.owner == owner &&
               error.block == block && error.instruction == instruction &&
               error.borrow.kind ==
                   MirBorrowRejectionKind::UnrepresentedRetention;
      });
      result.errors.push_back(
          {.bodyKind = body.kind,
           .owner = owner,
           .block = block,
           .instruction = instruction,
           .message = "guarded storage keeps a borrow",
           .borrow = {.kind = MirBorrowRejectionKind::GuardedRetention}});
    };
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        // A whole object assigned there must be known to hold no borrow. Text
        // itself has its own contract.
        if (!instruction.tombstone &&
            instruction.kind == MirInstructionKind::Assign &&
            instruction.destination && instruction.operands.size() == 1) {
          const auto *place = body.findPlace(*instruction.destination);
          const auto &input = instruction.operands.front();
          const auto &stored = carriers(body).storeInputs;
          const auto held = stored.find(instruction.id);
          if (place && !textType(place->type) &&
              place->type.kind != SemanticType::Reference &&
              storesText(place->type, true) &&
              (place->root == MirPlaceRootKind::Loan ||
               !place->projections.empty()) &&
              guardedStorage(body, {.kind = MirOperandKind::Copy,
                                    .place = *instruction.destination}) &&
              (held == stored.end() || !held->second ||
               !held->second->empty()) &&
              mayBorrow(body, input) && !guardedStorage(body, input) &&
              !contractRecord(context, input)) {
            reportGuarded(block.id, instruction.id);
            continue;
          }
        }
        const auto *callee =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.dispatch == CallDispatch::Static &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!callee)
          continue;
        const auto actual = [&](const MirCarrierRoot &root) {
          if (root.kind == MirPlaceRootKind::This)
            return instruction.receiver ? &*instruction.receiver : nullptr;
          const auto index =
              mirRetainingParameterIndex(callee->body, callee->parameterTypes,
                                         callee->parameterBindings, root);
          return index && *index < instruction.operands.size()
                     ? &instruction.operands[*index]
                     : nullptr;
        };
        const auto mayLend = [&](const MirCarrierRoot &root) {
          const auto *input = actual(root);
          const auto *type = inputType(*callee, root);
          if (!input || !type || !storesText(*type, true))
            return false;
          if (textType(*type)) {
            const auto origin = sources(context, *input);
            return !origin.known || !origin.parameters.empty() ||
                   !origin.fields.empty();
          }
          if (contractRecord(context, *input))
            return false;
          // What another guard points to holds nothing borrowed either.
          return mayBorrow(body, *input) && !guardedStorage(body, *input);
        };
        const auto &retained = retainedBy(*callee);
        bool stores = std::any_of(
            retained.effects.begin(), retained.effects.end(),
            [&](const auto &effect) {
              const auto *destination = actual(effect.destination);
              const auto *type = inputType(*callee, effect.destination);
              return effect.source != effect.destination && destination &&
                     type && storesText(*type, true) &&
                     mayLend(effect.source) &&
                     guardedStorage(body, *destination);
            });
        // A callee whose stores are not resolved may store any of its text.
        if (!stores && !retained.complete &&
            hasMutableRetainingDestination(program, *callee)) {
          std::vector<MirCarrierRoot> inputs;
          bool text = false;
          for (std::size_t index = 0;
               index < callee->parameterBindings.size() &&
               index < callee->parameterTypes.size();
               ++index) {
            const MirCarrierRoot root{MirPlaceRootKind::Binding,
                                      callee->parameterBindings[index]};
            inputs.push_back(root);
            const auto &type = callee->parameterTypes[index];
            text = text ||
                   (textType(type)
                        ? mayLend(root) && mayKeep(*callee, index)
                        : type.kind == SemanticType::Class && mayLend(root));
          }
          inputs.push_back({MirPlaceRootKind::This, 0});
          stores =
              text &&
              std::any_of(inputs.begin(), inputs.end(), [&](const auto &root) {
                const auto *input = actual(root);
                return input && guardedStorage(body, *input);
              });
        }
        if (stores)
          reportGuarded(block.id, instruction.id);
      }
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

  // A span or other view over text reaches the text of the owner it borrows.
  // When this body borrowed that owner, no caller of it can keep the owner
  // unchanged while the text is stored, even if a helper does the storing.
  // A lambda's signature says nothing about what its call stores, so neither
  // can what one of its own formals reaches be kept.
  void verifyViewedText(const TextBody &context, std::size_t owner,
                        std::optional<HirClassInstanceId> receiver) {
    const auto &body = context.body;
    const auto view = [&](const SemanticType &type) {
      return type.kind == SemanticType::Class && storesText(type);
    };
    // Follow a view borrowed through another to the first one. A formal that
    // is itself a view brought its owner in.
    const auto borrowedHere = [&](const MirLoan &view) {
      if (view.kind != MirLoanKind::Stored || view.entry || view.escapes)
        return false;
      std::set<MirLoanId> visited;
      std::vector<MirLoanId> pending{view.parent, view.storedDependency};
      while (!pending.empty()) {
        const auto *loan = body.findLoan(pending.back());
        pending.pop_back();
        if (!loan || !visited.insert(loan->id).second)
          continue;
        if (loan->kind == MirLoanKind::Stored && loan->entry)
          return false;
        pending.push_back(loan->parent);
        pending.push_back(loan->storedDependency);
      }
      return true;
    };
    std::set<MirLoanId> views;
    for (const auto &loan : body.loans)
      if (loan.producedBy != 0 && borrowedHere(loan) &&
          std::any_of(body.values.begin(), body.values.end(),
                      [&](const MirValue &value) {
                        return value.sourceValue == loan.producedBy &&
                               view(value.info.type);
                      }))
        views.insert(loan.id);
    // A reference to a view, container or other object that holds text.
    const auto reference = [&](const SemanticType &type) {
      return type.kind == SemanticType::Reference &&
             type.arguments.size() == 1 && view(type.arguments.front());
    };
    const auto formalView = [&](const SemanticType &type) {
      return view(type) || reference(type);
    };
    const bool viewFormal =
        context.lambda &&
        std::any_of(context.types.begin(), context.types.end(), formalView);
    // A callee that stores what a reference argument or its receiver holds,
    // as a swap does, into storage that this body cannot name.
    const auto storesUnnamed = [&](const MirInstruction &instruction) {
      const auto *callee =
          !instruction.tombstone &&
                  instruction.kind == MirInstructionKind::Call &&
                  instruction.dispatch == CallDispatch::Static &&
                  instruction.functionTarget
              ? program.findFunctionInstance(*instruction.functionTarget)
              : nullptr;
      if (!callee)
        return false;
      const auto formal = [&](const MirCarrierRoot &root) {
        return mirRetainingParameterIndex(callee->body, callee->parameterTypes,
                                          callee->parameterBindings, root);
      };
      const auto &effects = retainedBy(*callee).effects;
      return std::any_of(
          effects.begin(), effects.end(), [&](const auto &effect) {
            if (effect.source == effect.destination ||
                !holdsText(*callee, effect.source))
              return false;
            if (const auto source = formal(effect.source);
                source &&
                callee->parameterTypes[*source].kind != SemanticType::Reference)
              return false;
            const auto index = formal(effect.destination);
            const MirOperand *destination =
                effect.destination.kind == MirPlaceRootKind::This &&
                        instruction.receiver
                    ? &*instruction.receiver
                : index && *index < instruction.operands.size()
                    ? &instruction.operands[*index]
                    : nullptr;
            std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
                visited;
            return (!destination || !namedStorage(body, *destination)) &&
                   keepsText(*callee, effect, visited);
          });
    };
    std::set<MirInstructionId> reported;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (storesUnnamed(instruction)) {
          reported.insert(instruction.id);
          unrepresentedRetention(context, owner, block.id, instruction,
                                 "held text crosses unnamed storage");
        }
    if (views.empty() && !viewFormal)
      return;
    const auto outer = carrierAnalysis.outerStores(
        body, {context.types.begin(), context.types.end()},
        {context.bindings.begin(), context.bindings.end()}, receiver);
    for (const auto &store : outer.stores) {
      const bool formal =
          viewFormal && store.formal &&
          formalView(context.types[*store.formal]) &&
          // A formal may move its own contents around.
          store.target != MirCarrierRoot{MirPlaceRootKind::Binding,
                                         context.bindings[*store.formal]};
      if ((!formal && !views.contains(store.loan)) ||
          reported.contains(store.instruction))
        continue;
      // A constructor's initializers publish what they store.
      const auto &instructions = body.findBlock(store.block)->instructions;
      std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
          visited;
      if (std::any_of(instructions.begin(), instructions.end(),
                      [&](const MirInstruction &instruction) {
                        return instruction.id == store.instruction &&
                               instruction.constructorInitializer;
                      }) ||
          !keepsText(body, store, visited))
        continue;
      reported.insert(store.instruction);
      result.errors.push_back(
          {.bodyKind = body.kind,
           .owner = owner,
           .block = store.block,
           .instruction = store.instruction,
           .message = "caller storage keeps text reached through a view",
           .borrow = {.kind = MirBorrowRejectionKind::CallerRetention}});
    }
    const bool viewed =
        context.lambda &&
        std::any_of(context.types.begin(), context.types.end(), view);
    for (const auto &[block, id, inputs] : outer.unknownCalls) {
      if (!viewed && (views.empty() ||
                      (inputs && std::none_of(inputs->begin(), inputs->end(),
                                              [&](MirLoanId loan) {
                                                return views.contains(loan);
                                              }))))
        continue;
      const auto &instructions = body.findBlock(block)->instructions;
      const auto call =
          std::find_if(instructions.begin(), instructions.end(),
                       [&](const auto &each) { return each.id == id; });
      const auto *callee =
          call->dispatch == CallDispatch::Static && call->functionTarget
              ? program.findFunctionInstance(*call->functionTarget)
              : nullptr;
      if (!callee || reported.contains(id))
        continue;
      const auto effects = retainedBy(*callee).effects;
      if (std::any_of(effects.begin(), effects.end(), [&](const auto &effect) {
            const auto index = mirRetainingParameterIndex(
                callee->body, callee->parameterTypes, callee->parameterBindings,
                effect.source);
            std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
                visited;
            if (!index || !view(callee->parameterTypes[*index]))
              return false;
            if (!context.lambda && *index < call->operands.size() &&
                !mayBorrow(body, call->operands[*index]))
              return false;
            return keepsText(*callee, effect, visited);
          })) {
        reported.insert(id);
        unrepresentedRetention(context, owner, block, *call,
                               "viewed text crosses unresolved storage");
      }
    }
    for (const auto &[block, loan] : outer.returns)
      if (views.contains(loan)) {
        result.errors.push_back(
            {.bodyKind = body.kind,
             .owner = owner,
             .block = block,
             .message = "returned value carries unavailable dependency loan " +
                        std::to_string(loan),
             .borrow = {.kind = MirBorrowRejectionKind::Escape, .loan = loan}});
        break;
      }
  }

  // Whether every virtual call that can reach `function` is told of `effect`
  // by the lifetimes of the method it names: this one, or one it overrides.
  bool dispatchDeclares(const MirFunctionInstance &function,
                        const MirRetainingStoreEffect &effect) {
    const auto input =
        [&](const MirCarrierRoot &root) -> std::optional<std::size_t> {
      if (root.kind == MirPlaceRootKind::This)
        return 0;
      const auto index =
          mirRetainingParameterIndex(function.body, function.parameterTypes,
                                     function.parameterBindings, root);
      return index ? std::optional{*index + 1} : std::nullopt;
    };
    const auto destination = input(effect.destination);
    const auto source = input(effect.source);
    return destination && source &&
           dispatchDeclares(function, *destination, *source, false);
  }

  // The same for inputs numbered as in DeclaredStore. A referent store also
  // needs each method to let the body keep a borrow of the referent.
  bool dispatchDeclares(const MirFunctionInstance &function,
                        std::size_t destinationInput, std::size_t sourceInput,
                        bool referent) {
    const std::optional<std::size_t> destination = destinationInput;
    const std::optional<std::size_t> source = sourceInput;
    if (!function.owner)
      return false;
    const auto declares = [&](const MirFunctionInstance &method) {
      return std::any_of(method.declaredStores.begin(),
                         method.declaredStores.end(), [&](const auto &store) {
                           return store.destination == *destination &&
                                  store.source == *source && store.permitted &&
                                  store.assumed &&
                                  (!referent || store.referent);
                         });
    };
    if (!declares(function))
      return false;
    std::set<HirClassInstanceId> ancestors;
    std::vector<HirClassInstanceId> pending{*function.owner};
    while (!pending.empty()) {
      const auto *record = program.findClassInstance(pending.back());
      pending.pop_back();
      if (!record)
        return false;
      for (const auto *bases : {&record->bases, &record->structuralBases})
        for (const auto &base : *bases)
          if (ancestors.insert(base.instance).second)
            pending.push_back(base.instance);
    }
    // A root missing here may still be called from another package.
    std::set<FunctionId> roots(function.virtualRoots.begin(),
                               function.virtualRoots.end());
    roots.erase(function.declaration);
    for (const auto &method : program.functionInstances()) {
      if (method.id == function.id || !method.owner ||
          !ancestors.contains(*method.owner))
        continue;
      const bool related =
          roots.contains(method.declaration) ||
          std::any_of(method.virtualRoots.begin(), method.virtualRoots.end(),
                      [&](FunctionId root) {
                        return std::find(function.virtualRoots.begin(),
                                         function.virtualRoots.end(),
                                         root) != function.virtualRoots.end();
                      });
      if (!related)
        continue;
      if (!declares(method))
        return false;
      roots.erase(method.declaration);
    }
    return roots.empty();
  }

  // A virtual call cannot tell which override it reaches, so what one keeps
  // has no owner its caller could hold unchanged.
  void verifyDispatchedText(const TextBody &context,
                            const MirFunctionInstance &function) {
    if ((!function.virtualMethod && !function.overrideMethod) ||
        function.definitionKind != MirDefinitionKind::Source ||
        program.checkedPackageDefinition(function.id))
      return;
    // A store of what a reference argument refers to is protected only by
    // the method a virtual call names. Every one that can reach this body
    // must declare it.
    for (const auto &store : function.declaredStores)
      if (store.referent &&
          !dispatchDeclares(function, store.destination, store.source, true)) {
        result.errors.push_back(
            {.bodyKind = context.body.kind,
             .owner = function.id,
             .block = function.body.entry,
             .message = "override keeps a referent its base does not declare",
             .borrow = {.kind = MirBorrowRejectionKind::DispatchedRetention}});
        return;
      }
    const auto &retained = retainedBy(function);
    const auto report = [&](MirBlockId block, MirInstructionId instruction) {
      result.errors.push_back(
          {.bodyKind = context.body.kind,
           .owner = function.id,
           .block = block,
           .instruction = instruction,
           .message = "override keeps text its virtual callers passed",
           .borrow = {.kind = MirBorrowRejectionKind::DispatchedRetention}});
    };
    std::set<MirCarrierRoot> destinations;
    for (const auto &effect : retained.effects) {
      std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
          visited;
      if (effect.source != effect.destination &&
          !dispatchDeclares(function, effect) &&
          ((holdsText(function, effect.source) &&
            keepsText(function, effect, visited)) ||
           (holdsReference(function, effect.source) &&
            holdsReference(function, effect.destination))))
        destinations.insert(effect.destination);
    }
    const auto outer =
        destinations.empty()
            ? MirOuterStores{}
            : carrierAnalysis.outerStores(
                  function.body, function.parameterTypes,
                  function.parameterBindings,
                  function.staticMember ? std::nullopt : function.owner);
    std::set<MirInstructionId> reported;
    for (const auto &store : outer.stores)
      if (destinations.contains(store.target) &&
          reported.insert(store.instruction).second)
        report(store.block, store.instruction);
    if (!destinations.empty() && reported.empty())
      report(function.body.entry, 0);
    if (retained.complete || !hasMutableRetainingDestination(program, function))
      return;
    // Text whose own owner is not resolved may still be the caller's, and a
    // call whose stores are not resolved may keep the text it is passed.
    // Another virtual call cannot: this check holds for what it reaches.
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *target =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.dispatch == CallDispatch::Static &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target || reported.contains(instruction.id) ||
            !hasMutableRetainingDestination(program, *target))
          continue;
        const auto &effects = retainedBy(*target);
        const auto &flow = carriers(function.body);
        const auto stored = flow.storeTargets.find(instruction.id);
        // A resolved store into this body's own locals keeps nothing.
        if (effects.complete && stored != flow.storeTargets.end() &&
            std::none_of(stored->second.begin(), stored->second.end(),
                         [&](const MirCarrierRoot &root) {
                           return mirCallerStorage(function.body, root) ||
                                  mirMovedFormal(function.body, root);
                         }))
          continue;
        for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                    index < instruction.operands.size();
             ++index) {
          if (!textType(target->parameterTypes[index]) ||
              (effects.complete &&
               std::none_of(effects.effects.begin(), effects.effects.end(),
                            [&](const auto &effect) {
                              return mirRetainingParameterIndex(
                                         target->body, target->parameterTypes,
                                         target->parameterBindings,
                                         effect.source) == index;
                            })))
            continue;
          const auto origin = sources(context, instruction.operands[index]);
          if ((origin.known && origin.parameters.empty() &&
               origin.fields.empty()) ||
              (!effects.complete && !mayKeep(*target, index)))
            continue;
          report(block.id, instruction.id);
          break;
        }
      }
  }

  // Whether a value may borrow anything: false only for one made entirely from
  // constants, globals and other such temporaries.
  bool mayBorrow(const MirBody &body, const MirOperand &operand) {
    std::set<MirValueId> values;
    std::set<MirTemporaryId> temporaries;
    const auto visit = [&](const auto &self, const MirOperand &input) -> bool {
      const auto made = [&](const MirInstruction &instruction) {
        const bool function = instruction.kind == MirInstructionKind::Call &&
                              instruction.functionTarget &&
                              instruction.dispatch == CallDispatch::Static;
        const bool constructor =
            instruction.kind == MirInstructionKind::Construct &&
            instruction.constructorTarget;
        // Its result may hold only some of what it is passed.
        const auto holds = [&](std::size_t parameter) {
          const auto part =
              function ? follow({.function = *instruction.functionTarget,
                                 .parameter = parameter})
              : constructor
                  ? follow({.constructor = *instruction.constructorTarget,
                            .parameter = parameter})
                  : Followed{.result = true};
          return part.result || part.kept;
        };
        if (instruction.loan || (instruction.receiver &&
                                 self(self, *instruction.receiver) && holds(0)))
          return true;
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index)
          if (self(self, instruction.operands[index]) && holds(index + 1))
            return true;
        return false;
      };
      if (input.kind == MirOperandKind::Constant)
        return false;
      if (input.loan)
        return true;
      if (input.place) {
        const auto *place = body.findPlace(input.place);
        if (!place || place->capture)
          return true;
        if (place->root == MirPlaceRootKind::Symbol)
          return false;
        if (place->root != MirPlaceRootKind::Temporary)
          return place->root != MirPlaceRootKind::Value ||
                 self(self,
                      {.kind = MirOperandKind::Value, .value = place->value});
        if (!temporaries.insert(place->temporary).second)
          return false;
        bool found = false;
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions) {
            const auto *destination =
                !instruction.tombstone && instruction.destination
                    ? body.findPlace(*instruction.destination)
                    : nullptr;
            if (!destination ||
                destination->root != MirPlaceRootKind::Temporary ||
                destination->temporary != place->temporary)
              continue;
            found = found || instruction.kind == MirInstructionKind::Initialize;
            if (made(instruction))
              return true;
          }
        return !found;
      }
      if (input.kind != MirOperandKind::Value)
        return true;
      if (!values.insert(input.value).second)
        return false;
      const auto *producer = definition(body, input.value);
      return !producer || made(*producer);
    };
    return visit(visit, operand);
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

  // The type of a formal or the receiver.
  const SemanticType *inputType(const MirFunctionInstance &function,
                                const MirCarrierRoot &root) const {
    if (root.kind == MirPlaceRootKind::This) {
      const auto *record =
          function.owner ? program.findClassInstance(*function.owner) : nullptr;
      return record ? &record->type : nullptr;
    }
    const auto index =
        mirRetainingParameterIndex(function.body, function.parameterTypes,
                                   function.parameterBindings, root);
    return index ? &function.parameterTypes[*index] : nullptr;
  }

  // Whether a formal or the receiver is, refers to or contains text.
  bool holdsText(const MirFunctionInstance &function,
                 const MirCarrierRoot &root) const {
    const auto *type = inputType(function, root);
    return type && storesText(*type);
  }

  // Whether an object there has reference fields, or contains one that does.
  bool holdsReference(const MirFunctionInstance &function,
                      const MirCarrierRoot &root) const {
    const auto *type = inputType(function, root);
    return type && !storesText(*type) && storesText(*type, true);
  }

  // The text formals that a constructor's body passes to a call that stores
  // them outside the body's own locals.
  const std::set<std::size_t> &
  constructorBodyStores(HirConstructorInstanceId id) {
    auto [cached, fresh] = bodyStores.try_emplace(id);
    const auto *constructor =
        fresh ? program.findConstructorInstance(id) : nullptr;
    const auto view = [&](const SemanticType &type) {
      return type.kind == SemanticType::Class && storesText(type);
    };
    if (!constructor || std::none_of(constructor->parameterTypes.begin(),
                                     constructor->parameterTypes.end(),
                                     [&](const SemanticType &type) {
                                       return textType(type) || view(type);
                                     }))
      return cached->second;
    const TextBody context{.body = constructor->body,
                           .types = constructor->parameterTypes,
                           .bindings = constructor->parameterBindings,
                           .constructor = constructor};
    std::set<std::size_t> stored;
    std::set<MirInstructionId> calls;
    for (const auto &block : constructor->body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::Call)
          calls.insert(instruction.id);
    if (std::any_of(constructor->parameterTypes.begin(),
                    constructor->parameterTypes.end(), view))
      for (const auto &store :
           carrierAnalysis
               .outerStores(constructor->body, constructor->parameterTypes,
                            constructor->parameterBindings, constructor->owner)
               .stores)
        if (store.formal && calls.contains(store.instruction) &&
            view(constructor->parameterTypes[*store.formal])) {
          std::set<std::pair<HirFunctionInstanceId, MirRetainingStoreEffect>>
              visited;
          if (keepsText(constructor->body, store, visited))
            stored.insert(*store.formal);
        }
    for (const auto &block : constructor->body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *target =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.dispatch == CallDispatch::Static &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target)
          continue;
        for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                    index < instruction.operands.size();
             ++index) {
          if (!textType(target->parameterTypes[index]))
            continue;
          const auto origin = sources(context, instruction.operands[index]);
          if (origin.parameters.empty())
            continue;
          const auto &effect = retainedBy(*target);
          const bool retains =
              effect.complete
                  ? std::any_of(effect.effects.begin(), effect.effects.end(),
                                [&](const auto &retained) {
                                  return retained.source.kind ==
                                             MirPlaceRootKind::Binding &&
                                         mirRetainingParameterIndex(
                                             target->body,
                                             target->parameterTypes,
                                             target->parameterBindings,
                                             retained.source) == index;
                                })
                  : hasMutableRetainingDestination(program, *target);
          if (!retains)
            continue;
          const auto &flow = carriers(constructor->body);
          const auto roots = flow.storeTargets.find(instruction.id);
          if (effect.complete && roots != flow.storeTargets.end() &&
              !roots->second.empty() &&
              std::all_of(roots->second.begin(), roots->second.end(),
                          [&](const MirCarrierRoot &root) {
                            return root.kind == MirPlaceRootKind::Binding &&
                                   std::find(context.bindings.begin(),
                                             context.bindings.end(),
                                             root.identity) ==
                                       context.bindings.end();
                          }))
            continue;
          stored.insert(origin.parameters.begin(), origin.parameters.end());
        }
      }
    return bodyStores[id] = std::move(stored);
  }

  std::set<std::size_t> scan(const TextBody &context, std::size_t owner,
                             bool diagnose,
                             std::set<OwnerlessTextField> *fieldNeeds = nullptr,
                             std::set<PublishedTextField> *relayed = nullptr) {
    std::set<std::size_t> needed;
    std::set<OwnerlessTextField> ignoredFields;
    std::set<PublishedTextField> ignoredRelays;
    auto &neededFields = fieldNeeds ? *fieldNeeds : ignoredFields;
    auto &relayedFormals = relayed ? *relayed : ignoredRelays;
    const auto require = [&](const MirInstruction &instruction,
                             const MirOperand &operand) {
      const auto source = sources(context, operand);
      if (!source.known && diagnose) {
        // Distinguish a represented external dependency from a broken or
        // missing producer proof. The former is an invalid source escape;
        // the latter remains an internal verification failure. Read the
        // operand's own producer, never all the other arguments of this call.
        MirLoanId dependent = 0;
        const auto *producer = operand.kind == MirOperandKind::Value
                                   ? definition(context.body, operand.value)
                                   : nullptr;
        const auto retained = operand.kind == MirOperandKind::Loan
                                  ? operand.loan
                              : producer && producer->loan ? *producer->loan
                                                           : 0;
        const auto external = [&](MirLoanId id) {
          const auto *loan = context.body.findLoan(id);
          return loan && loan->kind == MirLoanKind::Stored && loan->source != 0;
        };
        if (external(retained))
          dependent = retained;
        if (!dependent && producer) {
          auto [cached, fresh] = retainingInputFlows.try_emplace(&context.body);
          if (fresh)
            cached->second = carrierAnalysis.flow(context.body);
          const auto &flow = cached->second;
          const auto read = flow.reads.find(producer->id);
          // A known retained input is enough to explain rejection. This does
          // not use an incomplete effect summary to grant any permission or
          // shorten a dependency; unknown input provenance still fails closed.
          if (read != flow.reads.end() && read->second &&
              !read->second->empty() &&
              std::all_of(read->second->begin(), read->second->end(), external))
            dependent = *read->second->begin();
        }
        if (dependent) {
          MirBlockId site = 0;
          for (const auto &block : context.body.blocks)
            if (std::any_of(block.instructions.begin(),
                            block.instructions.end(), [&](const auto &entry) {
                              return entry.id == instruction.id;
                            })) {
              site = block.id;
              break;
            }
          result.errors.push_back(
              {.bodyKind = context.body.kind,
               .owner = owner,
               .block = site,
               .instruction = instruction.id,
               .message = "borrowed text cannot satisfy an ownerless storage "
                          "or call requirement",
               .borrow = {.kind = MirBorrowRejectionKind::OwnerlessRequirement,
                          .loan = dependent,
                          .instruction = instruction.kind}});
        } else
          fail(context, owner, &instruction,
               "ownerless text storage or call lacks exact producer evidence");
      }
      needed.insert(source.parameters.begin(), source.parameters.end());
      neededFields.insert(source.fields.begin(), source.fields.end());
    };
    // A whole formal or receiver value: every text field may outlive the call.
    // A reference to text that a call returned is not one: its readers
    // resolve the text it designates through the callee's returns.
    // The formal or receiver, and the fields of it, that `operand`
    // designates when it is the reference a formal's accessor returned, or a
    // place rooted at that reference: the fields the accessor's returns name
    // (`accessorResultFields`), as in semantics' `contractEnumFields`.
    const auto accessorOperandFields = [&](const MirOperand &operand)
        -> std::optional<std::pair<OwnerlessTextField, std::vector<SymbolId>>> {
      if (operand.kind == MirOperandKind::Value ||
          operand.kind == MirOperandKind::Constant)
        return std::nullopt;
      MirPlace result;
      result.root = MirPlaceRootKind::Loan;
      result.loan = operand.loan;
      const auto *loan = operand.kind == MirOperandKind::Loan
                             ? context.body.findLoan(operand.loan)
                             : nullptr;
      for (const MirPlace *place : std::array<const MirPlace *, 2>{
               operand.kind == MirOperandKind::Loan ? &result : nullptr,
               context.body.findPlace(loan ? loan->source : operand.place)}) {
        std::vector<const MirFunctionInstance *> visiting;
        const MirPlace *receiver = nullptr;
        auto fields = place ? accessorResultFields(context.body, *place,
                                                   visiting, &receiver)
                            : std::nullopt;
        const auto formal = fields && receiver
                                ? contractPlace(context, *receiver)
                                : std::nullopt;
        if (formal && formal->field == 0)
          return std::pair{*formal, std::move(*fields)};
      }
      return std::nullopt;
    };
    const auto wholeUse =
        [&](const MirOperand &operand) -> std::optional<OwnerlessTextField> {
      if (operand.kind == MirOperandKind::Loan &&
          textReferenceCall(context.body, operand.loan))
        return std::nullopt;
      // Uses of an accessor's reference resolve the fields it designates.
      if (accessorOperandFields(operand))
        return std::nullopt;
      const auto *loan = operand.kind == MirOperandKind::Loan
                             ? context.body.findLoan(operand.loan)
                             : nullptr;
      const auto *place =
          context.body.findPlace(loan ? loan->source : operand.place);
      const auto formal = place ? contractPlace(context, *place) : std::nullopt;
      return formal && formal->field == 0 ? formal : std::nullopt;
    };
    const auto requireAllFields = [&](const OwnerlessTextField &formal) {
      for (const auto &field : formalTextFields(context, formal))
        neededFields.insert(field);
    };
    // The call that consumes a CallInput's result, and the callee formal or
    // receiver it binds. A later checked argument places the call in another
    // block than the input.
    std::function<std::pair<const MirInstruction *, OwnerlessTextField>(
        const MirInstruction &)>
        consumer;
    consumer = [&](const MirInstruction &input)
        -> std::pair<const MirInstruction *, OwnerlessTextField> {
      // A move staged into a call input forwards to that input's call.
      if (input.kind == MirInstructionKind::Move && input.result)
        for (const auto &block : context.body.blocks)
          for (const auto &candidate : block.instructions)
            if (candidate.kind == MirInstructionKind::CallInput &&
                candidate.operands.size() == 1 &&
                candidate.operands.front().kind == MirOperandKind::Value &&
                candidate.operands.front().value == *input.result)
              return consumer(candidate);
      // A borrow that a call returning a reference to text takes as its
      // receiver forwards like an input: readers resolve the returned text
      // through the callee's returns.
      if (input.kind == MirInstructionKind::Borrow && input.loan)
        for (const auto &block : context.body.blocks)
          for (const auto &candidate : block.instructions)
            if (candidate.kind == MirInstructionKind::Call &&
                candidate.receiver &&
                candidate.receiver->kind == MirOperandKind::Loan &&
                candidate.receiver->loan == *input.loan && candidate.loan &&
                textReferenceCall(context.body, *candidate.loan) == &candidate)
              return {&candidate, {.receiver = true}};
      if (input.kind != MirInstructionKind::CallInput || !input.result)
        return {nullptr, {}};
      for (const auto &block : context.body.blocks)
        for (const auto &candidate : block.instructions) {
          if (candidate.kind != MirInstructionKind::Call &&
              candidate.kind != MirInstructionKind::Construct)
            continue;
          if (candidate.receiver &&
              candidate.receiver->kind == MirOperandKind::Value &&
              candidate.receiver->value == *input.result)
            return {&candidate, {.receiver = true}};
          for (std::size_t index = 0; index < candidate.operands.size();
               ++index)
            if (candidate.operands[index].kind == MirOperandKind::Value &&
                candidate.operands[index].value == *input.result)
              return {&candidate, {.parameter = index}};
        }
      return {nullptr, {}};
    };
    // The callee a formal is forwarded into, when it carries field contracts
    // and takes the same class there.
    const auto forwardTarget =
        [&](const MirInstruction *call, const OwnerlessTextField &calleeFormal,
            const SemanticType &type) -> const MirFunctionInstance * {
      const auto *target =
          call && call->kind == MirInstructionKind::Call && call->functionTarget
              ? program.findFunctionInstance(*call->functionTarget)
              : nullptr;
      if (!target || !fieldContractFunction(program, *target) ||
          !readOnlyContractFormal(*target, calleeFormal))
        return nullptr;
      SemanticType formal = SemanticType::Unknown;
      if (calleeFormal.receiver) {
        const auto *instance =
            target->owner ? program.findClassInstance(*target->owner) : nullptr;
        if (instance && !target->staticMember)
          formal = instance->type;
      } else if (calleeFormal.parameter < target->parameterTypes.size()) {
        formal = target->parameterTypes[calleeFormal.parameter];
        if (formal.kind == SemanticType::Reference &&
            formal.arguments.size() == 1)
          formal = SemanticType(formal.arguments.front());
      }
      return formal == type ? target : nullptr;
    };
    const auto formalType = [&](const OwnerlessTextField &formal) {
      return fieldOwnerType(context, formal);
    };
    for (const auto &block : context.body.blocks) {
      for (const auto &instruction : block.instructions) {
        // Whole-value uses of a formal or the receiver, and forwarding. A
        // constructor's whole class formal counts too: a field it re-roots
        // must reach nothing else.
        if (context.fieldContracts || context.constructor) {
          const auto visit = [&](const MirOperand &operand, bool receiver) {
            const auto formal = wholeUse(operand);
            if (!formal)
              return;
            // Passing a formal stored whole to its initializer is the relay.
            if (context.constructor != nullptr &&
                context.constructor->id <= constructorRelayProducers.size() &&
                constructorRelayProducers[context.constructor->id - 1].contains(
                    instruction.id))
              return;
            // A call returning a reference to text takes its receiver as an
            // input does: readers resolve the returned text.
            auto [call, calleeFormal] = consumer(instruction);
            if (receiver && instruction.kind == MirInstructionKind::Call &&
                instruction.loan &&
                textReferenceCall(context.body, *instruction.loan) ==
                    &instruction) {
              call = &instruction;
              calleeFormal = {.receiver = true};
            }
            // A receiver the call takes directly, as an operator call on
            // `this` does (`this[i]`), is forwarded to that call's receiver
            // exactly like a staged receiver input (issue #393).
            if (receiver && call == nullptr &&
                instruction.kind == MirInstructionKind::Call) {
              call = &instruction;
              calleeFormal = {.receiver = true};
            }
            const auto *target =
                forwardTarget(call, calleeFormal, formalType(*formal));
            if (!target) {
              requireAllFields(*formal);
              return;
            }
            for (const auto &field : fieldRequirements[target->id - 1])
              if (field.receiver == calleeFormal.receiver &&
                  (field.receiver || field.parameter == calleeFormal.parameter))
                neededFields.insert({.receiver = formal->receiver,
                                     .parameter = formal->parameter,
                                     .field = field.field,
                                     .payload = field.payload});
          };
          for (const auto &operand : instruction.operands)
            visit(operand, false);
          if (instruction.receiver)
            visit(*instruction.receiver, true);
        }
        // A payload-enum field of a formal or the receiver that anything but
        // a payload extraction uses, a copy, move or borrow of it, may let
        // any of its text payloads outlive the call (L-OWN-02). A switch
        // observes its subject in place, in its terminator.
        // An accessor's returned borrow of its field is its designation:
        // callers resolve it as the field (`accessorResultField`).
        // A switch on an accessor designating several fields reads them all,
        // as in semantics' `notePayloadFieldRead`: a payload binding cannot
        // name the field.
        const bool extract =
            instruction.kind == MirInstructionKind::Compute &&
            instruction.operation == MirOperation::PayloadExtract;
        if (context.fieldContracts &&
            !(instruction.kind == MirInstructionKind::Borrow &&
              instruction.loan &&
              accessorReturnLoans(context).contains(*instruction.loan))) {
          const auto visitField = [&](const MirOperand &operand) {
            if (operand.kind == MirOperandKind::Value ||
                operand.kind == MirOperandKind::Constant)
              return;
            std::optional<OwnerlessTextField> formal;
            std::vector<SymbolId> designated;
            // The reference an accessor of a formal or the receiver returns
            // holds what that formal's fields hold.
            if (auto accessed = accessorOperandFields(operand)) {
              if (extract && accessed->second.size() < 2)
                return;
              formal = accessed->first;
              for (const SymbolId field : accessed->second)
                if (payloadEnumField(fieldOwnerType(context, *formal), field))
                  designated.push_back(field);
            } else if (!extract) {
              const auto *loan = operand.kind == MirOperandKind::Loan
                                     ? context.body.findLoan(operand.loan)
                                     : nullptr;
              const auto *place =
                  context.body.findPlace(loan ? loan->source : operand.place);
              formal =
                  place ? contractPlace(context, *place, true) : std::nullopt;
              if (formal)
                designated.push_back(formal->field);
            }
            if (!formal)
              return;
            for (const auto &field :
                 formalTextFields(context, {.receiver = formal->receiver,
                                            .parameter = formal->parameter}))
              if (field.payload != 0 &&
                  std::find(designated.begin(), designated.end(),
                            field.field) != designated.end())
                neededFields.insert(field);
          };
          for (const auto &operand : instruction.operands)
            visitField(operand);
          if (instruction.receiver)
            visitField(*instruction.receiver);
        }
        // A whole use of a nested text class that a call returned by
        // reference, a copy of it or a call on it, may let any text under the
        // relayed payload escape; a field read through it is resolved where
        // its text is stored (L-OWN-02 phase 3).
        {
          const auto visitRelay = [&](const MirOperand &operand) {
            if (operand.kind == MirOperandKind::Value ||
                operand.kind == MirOperandKind::Constant)
              return;
            const auto *loan = operand.kind == MirOperandKind::Loan
                                   ? context.body.findLoan(operand.loan)
                                   : nullptr;
            const auto *place =
                context.body.findPlace(loan ? loan->source : operand.place);
            if (place == nullptr || place->root != MirPlaceRootKind::Loan ||
                !place->projections.empty() ||
                !nestedTextClass(program, place->type))
              return;
            if (const auto relayed = classReferenceSources(context, *place)) {
              if (!relayed->known && diagnose)
                fail(context, owner, &instruction,
                     "nested text value relayed by reference may escape");
              neededFields.insert(relayed->fields.begin(),
                                  relayed->fields.end());
            }
          };
          for (const auto &operand : instruction.operands)
            visitRelay(operand);
          if (instruction.receiver)
            visitRelay(*instruction.receiver);
        }
        // A dependent value relayed as a formal or receiver: its callee
        // must carry a contract that lets none of its fields outlive the
        // call.
        if (diagnose && instruction.kind == MirInstructionKind::CallInput &&
            instruction.operands.size() == 1)
          if (const auto designated = dependentDesignationPath(
                  context.body, instruction.operands.front())) {
            const auto [call, calleeFormal] = consumer(instruction);
            const auto *target =
                call && call->kind == MirInstructionKind::Call &&
                        call->functionTarget
                    ? program.findFunctionInstance(*call->functionTarget)
                    : nullptr;
            const OwnerlessTextField field{
                .receiver = calleeFormal.receiver,
                .parameter = calleeFormal.parameter,
                .field = designated->front(),
                .payload = designated->size() >= 2 ? (*designated)[1] : 0};
            // A construction re-roots the value's dependency at the path its
            // constructor stores that field, or the whole value, in, under its
            // own loan.
            const bool reRooted =
                call && !calleeFormal.receiver &&
                ((call->kind == MirInstructionKind::Construct &&
                  publishesFieldRelay(context, *call, calleeFormal.parameter,
                                      *designated)) ||
                 publishesWholeCallText(context, *call, calleeFormal.parameter,
                                        *designated));
            // A contract names a text field or a payload-enum field's text
            // payload; a path through a nested class field has no contract.
            SemanticType argument = instruction.info.type;
            if (argument.kind == SemanticType::Reference &&
                argument.arguments.size() == 1)
              argument = SemanticType(argument.arguments.front());
            const bool contracted =
                designated->size() == 1 ||
                (designated->size() >= 2 &&
                 payloadEnumField(argument, designated->front()));
            if (reRooted) {
            } else if (!contracted || !target ||
                       !fieldContractFunction(program, *target) ||
                       !readOnlyContractFormal(*target, calleeFormal) ||
                       std::binary_search(target->ownerlessTextFields.begin(),
                                          target->ownerlessTextFields.end(),
                                          field))
              fail(context, owner, &instruction,
                   "dependent text value is relayed where its text field may "
                   "outlive the call");
          }
        // A retained text input needs either an independently reconstructed
        // text origin or represented caller loans. An empty flow fact alone
        // is not proof of ownerlessness: an unrepresented captured result can
        // also lack a group. Check each formal separately, before unioning
        // several retained inputs into the receiver.
        if (diagnose && instruction.kind == MirInstructionKind::Call &&
            instruction.dispatch == CallDispatch::Static &&
            instruction.functionTarget) {
          const auto *target =
              program.findFunctionInstance(*instruction.functionTarget);
          bool unknownTextInput = false;
          std::set<std::size_t> unknownText;
          if (target)
            for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                        index < instruction.operands.size();
                 ++index)
              if (textType(target->parameterTypes[index])) {
                const auto input =
                    sources(context, instruction.operands[index]);
                if (!input.known || (context.body.kind == MirBodyKind::Lambda &&
                                     !input.parameters.empty())) {
                  unknownTextInput = true;
                  unknownText.insert(index);
                }
              }
          if (target && unknownTextInput) {
            auto [effect, fresh] = retainingWrites.try_emplace(target->id);
            if (fresh)
              effect->second = carrierAnalysis.retainingStores(target->id);
            // An unresolved helper cannot erase a potentially retained input,
            // whether it is called directly or from a lambda. The structural
            // destination check distinguishes borrowed text storage from owned
            // byte storage; literal inputs already have an ownerless proof.
            if (!effect->second.complete &&
                hasMutableRetainingDestination(program, *target) &&
                std::any_of(
                    unknownText.begin(), unknownText.end(),
                    [&](std::size_t index) { return mayKeep(*target, index); }))
              result.errors.push_back(
                  {.bodyKind = context.body.kind,
                   .owner = owner,
                   .block = block.id,
                   .instruction = instruction.id,
                   .message = "text input crosses unresolved retaining effects",
                   .borrow = {
                       .kind =
                           MirBorrowRejectionKind::UnrepresentedRetention}});
            if (effect->second.complete)
              for (const auto &retained : effect->second.effects) {
                if (retained.source.kind != MirPlaceRootKind::Binding)
                  continue;
                const auto index = mirRetainingParameterIndex(
                    target->body, target->parameterTypes,
                    target->parameterBindings, retained.source);
                if (!index || *index >= instruction.operands.size() ||
                    !textType(target->parameterTypes[*index]))
                  continue;
                const auto origin =
                    sources(context, instruction.operands[*index]);
                const bool lambdaFormal =
                    context.body.kind == MirBodyKind::Lambda &&
                    !origin.parameters.empty();
                if (origin.known && !lambdaFormal)
                  continue;
                auto [flow, newFlow] =
                    retainingInputFlows.try_emplace(&context.body);
                if (newFlow)
                  flow->second = carrierAnalysis.flow(context.body);
                const auto call =
                    flow->second.retainingInputs.find(instruction.id);
                bool represented = false;
                if (call != flow->second.retainingInputs.end()) {
                  const auto input = call->second.find(retained.source);
                  represented = input != call->second.end() && input->second &&
                                !input->second->empty();
                }
                // Storage this body cannot name keeps nothing borrowed.
                const auto destinations =
                    flow->second.storeTargets.find(instruction.id);
                represented = represented &&
                              destinations != flow->second.storeTargets.end() &&
                              !destinations->second.empty();
                // Lambda signatures do not publish retaining-input relations.
                // A formal may feed local storage, whose lifetime ends with
                // this invocation, but cannot silently escape through another
                // reference formal or the captured environment.
                if (lambdaFormal) {
                  represented =
                      destinations != flow->second.storeTargets.end() &&
                      !destinations->second.empty() &&
                      std::all_of(destinations->second.begin(),
                                  destinations->second.end(),
                                  [&](const MirCarrierRoot &root) {
                                    return root.kind ==
                                               MirPlaceRootKind::Binding &&
                                           std::find(context.bindings.begin(),
                                                     context.bindings.end(),
                                                     root.identity) ==
                                               context.bindings.end();
                                  });
                }
                if (!represented)
                  result.errors.push_back(
                      {.bodyKind = context.body.kind,
                       .owner = owner,
                       .block = block.id,
                       .instruction = instruction.id,
                       .message = "retaining text call lacks an exact owner or "
                                  "ownerless producer proof",
                       .borrow = {.kind = MirBorrowRejectionKind::
                                      UnrepresentedRetention}});
              }
          }
        }
        if (diagnose) {
          verifyMovedText(context, owner, block.id, instruction);
          verifyContractRecords(context, owner, block.id, instruction);
        }
        if (diagnose && instruction.constructorTarget &&
            (instruction.kind == MirInstructionKind::Construct ||
             instruction.kind == MirInstructionKind::InitializeBase ||
             instruction.intrinsic == IntrinsicKind::ObjectConstructOwned)) {
          // Construction publishes no retaining-input relation for what a
          // constructor's body stores.
          const std::size_t first =
              instruction.intrinsic == IntrinsicKind::ObjectConstructOwned ? 2
                                                                           : 0;
          for (const auto index :
               constructorBodyStores(*instruction.constructorTarget)) {
            if (index + first >= instruction.operands.size())
              continue;
            const auto &input = instruction.operands[index + first];
            const auto *constructed =
                program.findConstructorInstance(*instruction.constructorTarget);
            bool ownerless = false;
            if (textType(constructed->parameterTypes[index])) {
              const auto origin = sources(context, input);
              ownerless = origin.known && origin.parameters.empty();
            } else if (const auto *producer =
                           input.kind == MirOperandKind::Value
                               ? definition(context.body, input.value)
                               : nullptr) {
              const auto &reads = carriers(context.body).reads;
              const auto read = reads.find(producer->id);
              ownerless =
                  read != reads.end() && read->second && read->second->empty();
            }
            if (!ownerless)
              unrepresentedRetention(
                  context, owner, block.id, instruction,
                  "constructor retains text without an owner or ownerless "
                  "producer proof");
          }
        }
        const std::set<std::size_t> *required = nullptr;
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.functionTarget && *instruction.functionTarget != 0 &&
            *instruction.functionTarget <= requirements.size())
          required = &requirements[*instruction.functionTarget - 1];
        // A base initialization passes its operands to the base constructor
        // as a construction does.
        if ((instruction.kind == MirInstructionKind::Construct ||
             instruction.kind == MirInstructionKind::InitializeBase) &&
            instruction.constructorTarget &&
            *instruction.constructorTarget != 0 &&
            *instruction.constructorTarget <= constructorRequirements.size())
          required =
              &constructorRequirements[*instruction.constructorTarget - 1];
        const bool ownedConstruction =
            instruction.intrinsic == IntrinsicKind::ObjectConstructOwned &&
            objectConstruct(program, instruction);
        if (ownedConstruction && instruction.constructorTarget &&
            *instruction.constructorTarget != 0 &&
            *instruction.constructorTarget <= constructorRequirements.size())
          required =
              &constructorRequirements[*instruction.constructorTarget - 1];
        if (required)
          for (const auto index : *required) {
            if (ownedConstruction) {
              // Constructor initializer provenance identifies the retained
              // formal; independent flow must also model its transfer into
              // the actual destination owner. Other constructor obligations
              // still propagate as ownerless requirements.
              auto [cached, fresh] =
                  retainingInputFlows.try_emplace(&context.body);
              if (fresh)
                cached->second = carrierAnalysis.flow(context.body);
              const auto &flow = cached->second;
              const auto inputs = flow.storeInputs.find(instruction.id);
              const auto targets = flow.storeTargets.find(instruction.id);
              const auto &fields =
                  constructorTextFields[*instruction.constructorTarget - 1];
              if (fields.contains(index) && flow.effectsComplete &&
                  inputs != flow.storeInputs.end() && inputs->second &&
                  targets != flow.storeTargets.end() &&
                  !targets->second.empty()) {
                publishedFormals.emplace(*instruction.constructorTarget, index);
                continue;
              }
              if (index + 2 < instruction.operands.size())
                require(instruction, instruction.operands[index + 2]);
              else if (diagnose)
                fail(context, owner, &instruction,
                     "owner-tracked constructor text argument is missing");
              continue;
            }
            if (instruction.kind == MirInstructionKind::Construct &&
                publishesText(context, instruction, index))
              continue;
            // This function's returned fresh value relays the formal its
            // published text field stores (L-OWN-02): the caller's argument
            // is published there at each call instead.
            if (instruction.kind == MirInstructionKind::Construct &&
                index < instruction.operands.size() &&
                returnedFreshValue(context, instruction)) {
              const auto &fields =
                  constructorTextFields[*instruction.constructorTarget - 1];
              const auto field = fields.find(index);
              const auto formal =
                  exactTextFormal(context, instruction.operands[index]);
              if (field != fields.end() && field->second.size() == 1 &&
                  formal &&
                  directTextField(program, instruction.info.type,
                                  field->second.front())) {
                relayedFormals.insert(
                    {.parameter = *formal, .field = field->second.front()});
                continue;
              }
            }
            if (index < instruction.operands.size())
              require(instruction, instruction.operands[index]);
            else if (diagnose)
              fail(context, owner, &instruction,
                   "ownerless text argument is missing");
          }
        // A returned fresh value relays a class formal that its constructor
        // stores whole in one field (L-OWN-02 phase 3).
        if (instruction.kind == MirInstructionKind::Construct &&
            instruction.constructorTarget &&
            *instruction.constructorTarget != 0 &&
            *instruction.constructorTarget <= constructorFieldRelays.size() &&
            returnedFreshValue(context, instruction))
          for (const auto &[key, path] :
               constructorFieldRelays[*instruction.constructorTarget - 1])
            if (key.second == 0 && path.size() == 1 &&
                key.first < instruction.operands.size())
              if (const auto formal = exactClassFormal(
                      context, instruction.operands[key.first])) {
                relayedFormals.insert(
                    {.parameter = *formal, .field = path.front()});
              }
        // A callee that returns an argument in a text field of its fresh
        // result (L-OWN-02): a dynamic argument is published under the call's
        // own loan, a returned call relays this function's formal, and any
        // other formal or unknown text there must be ownerless.
        // Semantics saw this callee's relays before they were final
        // (recursion): every text argument must be ownerless instead.
        if (instruction.kind == MirInstructionKind::Call &&
            instruction.provisionalTextRelays) {
          for (std::size_t index = 0; index < instruction.operands.size() &&
                                      index < instruction.parameterTypes.size();
               ++index)
            if (textType(instruction.parameterTypes[index]))
              require(instruction, instruction.operands[index]);
        } else if (instruction.kind == MirInstructionKind::Call &&
                   instruction.functionTarget &&
                   *instruction.functionTarget != 0 &&
                   *instruction.functionTarget <= relays.size())
          for (const auto &entry : relays[*instruction.functionTarget - 1]) {
            if (entry.parameter >= instruction.operands.size() ||
                !directTextField(program, instruction.info.type, entry.field) ||
                publishesCallText(context, instruction, entry))
              continue;
            const auto &operand = instruction.operands[entry.parameter];
            if (returnedFreshValue(context, instruction))
              if (const auto formal = exactTextFormal(context, operand)) {
                relayedFormals.insert(
                    {.parameter = *formal, .field = entry.field});
                continue;
              }
            require(instruction, operand);
          }
        if (instruction.kind == MirInstructionKind::Compute &&
            instruction.operation == MirOperation::PayloadConstruct &&
            instruction.enumVariant) {
          const auto *enumeration =
              program.findPayloadEnum(instruction.info.type);
          if (enumeration &&
              *instruction.enumVariant < enumeration->variants.size()) {
            const auto &variant =
                enumeration->variants[*instruction.enumVariant];
            const auto &fields = variant.payloadTypes;
            // A payload this construction publishes under its own read-only
            // Stored loan holds that dependent text (L-OWN-02); the loan,
            // not an ownerless proof, keeps it valid.
            const auto *loan =
                instruction.dependentTextPublication && instruction.loan
                    ? context.body.findLoan(*instruction.loan)
                    : nullptr;
            const auto published = [&](std::size_t index) {
              return loan != nullptr && loan->kind == MirLoanKind::Stored &&
                     loan->access == AccessMode::ReadOnly &&
                     loan->producedBy == instruction.hirValue &&
                     index < variant.payloadSymbols.size() &&
                     loan->designatedFields ==
                         std::vector<SymbolId>{variant.payloadSymbols[index]};
            };
            // A constructor's field initializer accounts for the text it
            // stores in its payload (`initializerTextInputs`).
            if (!fieldInitializerValue(context, instruction))
              for (std::size_t index = 0;
                   index < fields.size() && index < instruction.operands.size();
                   ++index)
                if (textType(fields[index]) && !published(index))
                  require(instruction, instruction.operands[index]);
          }
        }
        // Tracked array values retain the complete set of element owners.
        // Unrepresented inputs still require an ownerless producer proof.
        if (instruction.kind == MirInstructionKind::Compute &&
            instruction.operation == MirOperation::Aggregate &&
            !retainedInlineTextAggregate(context, instruction))
          for (const auto &element : instruction.operands)
            if (textType(element.type))
              require(instruction, element);
        const auto *destination =
            instruction.destination
                ? context.body.findPlace(*instruction.destination)
                : nullptr;
        const bool uncheckedWrite =
            destination &&
            (destination->foreignStorage ||
             std::any_of(
                 destination->projections.begin(),
                 destination->projections.end(), [](const auto &projection) {
                   return projection.kind == MirProjectionKind::RawIndex ||
                          projection.kind == MirProjectionKind::RawDereference;
                 }));
        // A text field's or array element's invariant must survive every
        // safe writer, including assignments rooted in accessor loans rather
        // than a Field or Index projection. Raw writes keep their explicit
        // unsafe validity obligations. A local text binding is not text
        // storage: it may hold dynamic text, and its readers trace its one
        // initializer instead.
        const bool localTextStorage =
            destination && destination->root == MirPlaceRootKind::Binding &&
            destination->projections.empty();
        const bool checkedTextAssignment =
            destination && textType(destination->type) && !uncheckedWrite &&
            !localTextStorage && instruction.kind == MirInstructionKind::Assign;
        if (destination && (ownerlessProjection(context, *destination) ||
                            checkedTextAssignment)) {
          if (instruction.operands.size() == 1) {
            if (!retainedTextWrite(context, instruction))
              require(instruction, instruction.operands.front());
          } else if (diagnose)
            fail(context, owner, &instruction,
                 "text storage write lacks one exact source operand");
        }
        // An invocation pointer's current signature carries no input-store
        // relation. A proven retaining target must not lose that obligation
        // when converted, even if this particular invocation uses literals.
        if (diagnose &&
            instruction.intrinsic == IntrinsicKind::FunctionPointerFromItem &&
            instruction.functionPointerFunctionTarget) {
          const auto *target = program.findFunctionInstance(
              *instruction.functionPointerFunctionTarget);
          if (target) {
            auto [effect, fresh] = retainingWrites.try_emplace(target->id);
            if (fresh)
              effect->second = carrierAnalysis.retainingStores(target->id);
            const bool textInput =
                std::any_of(target->parameterTypes.begin(),
                            target->parameterTypes.end(), textType);
            const bool mutableCarrier =
                hasMutableRetainingDestination(program, *target);
            // Unknown effects are not evidence of non-retention. For a
            // signature that can move text into mutable caller storage, the
            // target needs a complete no-retention proof before erasure.
            if (!effect->second.effects.empty() ||
                (!effect->second.complete && textInput && mutableCarrier))
              result.errors.push_back(
                  {.bodyKind = context.body.kind,
                   .owner = owner,
                   .block = block.id,
                   .instruction = instruction.id,
                   .message =
                       "callable conversion erases a retaining-input contract",
                   .borrow = {.kind =
                                  MirBorrowRejectionKind::ErasedRetention}});
          }
        }
        if (diagnose && instruction.operation == MirOperation::FunctionItem &&
            instruction.functionTarget && *instruction.functionTarget != 0 &&
            *instruction.functionTarget <= requirements.size() &&
            !requirements[*instruction.functionTarget - 1].empty())
          fail(context, owner, &instruction,
               "function item erases an ownerless text input contract");
      }
      if (!context.fieldContracts)
        continue;
      // A text return without a borrow summary is ownerless storage for the
      // caller; any other whole formal on an edge escapes the call too.
      const auto &terminator = block.terminator;
      const bool ownerlessReturn =
          terminator.kind == MirTerminatorKind::Return && terminator.value &&
          textType(context.fieldContracts->returnType) &&
          context.fieldContracts->returnBorrowOrigin == BorrowOriginKind::None;
      if (ownerlessReturn) {
        const auto source = sources(context, *terminator.value);
        neededFields.insert(source.fields.begin(), source.fields.end());
      }
      const auto edge = [&](const MirOperand &operand) {
        if (const auto formal = wholeUse(operand))
          requireAllFields(*formal);
      };
      // A returned reference to text that a call returned designates what
      // the callee's returns do; callers resolve it through returnSources.
      const bool returnedTextReference =
          terminator.kind == MirTerminatorKind::Return && terminator.value &&
          terminator.value->kind == MirOperandKind::Loan &&
          (textReferenceCall(context.body, terminator.value->loan) || [&] {
            const auto *forwarded =
                forwardedLoan(context.body, terminator.value->loan);
            return forwarded && textReferenceCall(context.body, *forwarded);
          }());
      if (terminator.value && !returnedTextReference)
        edge(*terminator.value);
      for (const auto &operand : terminator.targetArguments)
        edge(operand);
      for (const auto &operand : terminator.elseArguments)
        edge(operand);
      for (const auto &target : terminator.switchTargets)
        for (const auto &operand : target.arguments)
          edge(operand);
    }
    return needed;
  }
};

auto TextContracts::initializerTextInputs(
    const MirConstructorInstance &constructor, bool diagnose,
    const std::map<TextFieldPath, std::size_t> *published)
    -> InitializerTextInputs {
  const TextBody context{.body = constructor.body,
                         .types = constructor.parameterTypes,
                         .bindings = constructor.parameterBindings,
                         .publishedFields = published,
                         .constructor = &constructor};
  InitializerTextInputs inputs;
  std::map<std::size_t, std::size_t> uses;
  FieldUses fieldUses;
  for (const auto &initializer : constructor.initializers) {
    if (initializer.kind == ConstructorInitializerTargetKind::Field &&
        initializer.targetType.kind == SemanticType::Enum &&
        initializer.arguments.size() == 1) {
      payloadInitializerTextInputs(context, initializer, diagnose, inputs, uses,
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
    // A base initializer passes its arguments to the base constructor, which
    // requires ownerless text where it stores a formal, so this constructor
    // requires it of each formal it passes there (L-OWN-02).
    if (initializer.kind == ConstructorInitializerTargetKind::Base &&
        initializer.constructorTarget && *initializer.constructorTarget != 0 &&
        *initializer.constructorTarget <= constructorRequirements.size()) {
      for (const auto index :
           constructorRequirements[*initializer.constructorTarget - 1]) {
        if (index >= initializer.arguments.size())
          continue;
        const auto found = std::find_if(
            constructor.body.values.begin(), constructor.body.values.end(),
            [&](const auto &value) {
              return value.sourceValue == initializer.arguments[index] &&
                     textType(value.info.type);
            });
        if (found == constructor.body.values.end())
          continue;
        const auto source = sources(context, {.kind = MirOperandKind::Value,
                                              .value = found->id,
                                              .type = found->info.type});
        inputs.requirements.insert(source.parameters.begin(),
                                   source.parameters.end());
      }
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
    if (!source.known && diagnose)
      fail(context, constructor.id, nullptr,
           "text field initializer has no independent ownerless input proof");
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

std::optional<std::string>
TextContracts::packageTextReturn(const MirFunctionInstance &function) {
  const auto returned = returnSources(function);
  // A text field of a formal or of the receiver is recorded by its position
  // in that class; a payload's keeps the body.
  if (!returned.known)
    return returned.fields.empty() ? std::optional<std::string>("t:?")
                                   : std::nullopt;
  std::string record = "t:";
  const auto add = [&](const std::string &entry) {
    if (record.size() > 2)
      record += ',';
    record += entry;
  };
  for (const auto parameter : returned.parameters)
    add(std::to_string(parameter));
  for (const auto &field : returned.fields) {
    const auto position = formalFieldPosition(function, field);
    if (field.payload || !position)
      return std::nullopt;
    add((field.receiver ? std::string("r") : std::to_string(field.parameter)) +
        "." + std::to_string(*position));
  }
  return record;
}

std::optional<std::string>
TextContracts::packageReceiverField(const MirFunctionInstance &function) const {
  return receiverFieldRecord(function);
}

bool TextContracts::storesText(const SemanticType &type,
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

std::optional<std::string>
TextContracts::followRecord(const MirFunctionInstance &function) {
  if (function.definitionKind != MirDefinitionKind::Source ||
      function.linkage != LanguageLinkage::Gti ||
      function.parameterBindings.size() != function.parameterTypes.size())
    return std::nullopt;
  const bool receiver = function.owner && !function.staticMember;
  bool text = false;
  if (receiver)
    if (const auto *owner = program.findClassInstance(*function.owner))
      text = mayCarryText(owner->type);
  for (const auto &type : function.parameterTypes)
    text = text || mayCarryText(type);
  if (!text)
    return std::nullopt;
  std::string kept = "k:", held = "h:";
  for (std::size_t input = receiver ? 0 : 1;
       input <= function.parameterTypes.size(); ++input) {
    const auto followed =
        follow(KeptInput{.function = function.id, .parameter = input});
    if (followed.kept)
      kept += (kept.size() > 2 ? "," : "") + std::to_string(input);
    if (followed.result)
      held += (held.size() > 2 ? "," : "") + std::to_string(input);
  }
  return kept + " " + held;
}

std::vector<bool> TextContracts::textFreeConstructors() const {
  std::vector<bool> result(constructorRequirements.size());
  for (std::size_t index = 0; index < result.size(); ++index)
    result[index] = constructorRequirements[index].empty() &&
                    constructorTextFields[index].empty() &&
                    constructorPublishedFields[index].empty() &&
                    constructorFieldRelays[index].empty() &&
                    constructorBodyFieldNeeds[index].empty();
  return result;
}

MirVerificationResult TextContracts::verify() {
  requirements.resize(program.functionInstances().size());
  fieldRequirements.resize(program.functionInstances().size());
  constructorRequirements.resize(program.constructorInstances().size());
  constructorTextFields.resize(program.constructorInstances().size());
  constructorFieldRelays.resize(program.constructorInstances().size());
  constructorRelayProducers.resize(program.constructorInstances().size());
  constructorPublishedFields.resize(program.constructorInstances().size());
  // A base initializer's requirements follow its base constructor's, so a
  // base constructor's inputs are derived before any constructor over it.
  std::vector<bool> derived(program.constructorInstances().size());
  const auto derive = [&](const auto &self,
                          const MirConstructorInstance &constructor) -> void {
    if (constructor.id == 0 || constructor.id > derived.size() ||
        derived[constructor.id - 1])
      return;
    derived[constructor.id - 1] = true;
    for (const auto &initializer : constructor.initializers)
      if (initializer.kind == ConstructorInitializerTargetKind::Base &&
          initializer.constructorTarget)
        if (const auto *base =
                program.findConstructorInstance(*initializer.constructorTarget))
          self(self, *base);
    auto inputs = initializerTextInputs(constructor, true);
    auto &published = constructorPublishedFields[constructor.id - 1];
    for (const auto &[formal, path] : inputs.fields)
      published.emplace(path, formal);
    // Another initializer reading a published field through `this` stores
    // that formal's text too, so the field is no longer exclusive.
    if (!published.empty())
      inputs = initializerTextInputs(constructor, false, &published);
    constructorRequirements[constructor.id - 1] =
        std::move(inputs.requirements);
    constructorTextFields[constructor.id - 1] = std::move(inputs.fields);
    constructorFieldRelays[constructor.id - 1] = std::move(inputs.fieldRelays);
    constructorRelayProducers[constructor.id - 1] =
        std::move(inputs.wholeRelayProducers);
  };
  for (const auto &constructor : program.constructorInstances())
    derive(derive, constructor);
  relays.resize(program.functionInstances().size());
  const auto functionContext = [&](const MirFunctionInstance &function) {
    return TextBody{
        .body = function.body,
        .types = function.parameterTypes,
        .bindings = function.parameterBindings,
        .fieldContracts =
            fieldContractFunction(program, function) ? &function : nullptr,
        .function = function.definitionKind == MirDefinitionKind::Source &&
                            function.linkage == LanguageLinkage::Gti
                        ? &function
                        : nullptr};
  };
  // A package's own compilation derived what its functions require, which is
  // part of what their symbols name.
  for (const auto &function : program.functionInstances())
    if (program.checkedPackageDefinition(function.id)) {
      for (const auto index : function.ownerlessTextParameters)
        if (index < function.parameterTypes.size() &&
            inlineTextType(function.parameterTypes[index]))
          requirements[function.id - 1].insert(index);
      fieldRequirements[function.id - 1].insert(
          function.ownerlessTextFields.begin(),
          function.ownerlessTextFields.end());
    }
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &function : program.functionInstances()) {
      std::set<OwnerlessTextField> fields;
      std::set<PublishedTextField> relayed;
      const auto required = scan(functionContext(function), function.id, false,
                                 &fields, &relayed);
      auto &known = requirements[function.id - 1];
      auto &knownFields = fieldRequirements[function.id - 1];
      auto &knownRelays = relays[function.id - 1];
      const auto before = known.size();
      const auto beforeFields = knownFields.size();
      const auto beforeRelays = knownRelays.size();
      known.insert(required.begin(), required.end());
      knownFields.insert(fields.begin(), fields.end());
      knownRelays.insert(relayed.begin(), relayed.end());
      changed = changed || before != known.size() ||
                beforeFields != knownFields.size() ||
                beforeRelays != knownRelays.size();
    }
  }
  for (const auto &function : program.functionInstances()) {
    const TextBody context = functionContext(function);
    (void)scan(context, function.id, true);
    verifyDeclaredStores(function);
    verifyViewedText(context, function.id,
                     function.staticMember ? std::nullopt : function.owner);
    verifyDispatchedText(context, function);
    verifyDependentTextCarriers(context, function.id);
    verifyTextCallBorrowedState(context, function.id);
    verifyHeldBorrows(context, function.id);
    verifyGuardedStores(context, function.id);
    // A function's relays are what its returns derive (L-OWN-02); a caller
    // publishes nothing a callee does not derive, and a derived relay must be
    // declared or the caller would treat that text as ownerless.
    if (!std::equal(relays[function.id - 1].begin(),
                    relays[function.id - 1].end(),
                    function.publishedTextFields.begin(),
                    function.publishedTextFields.end()))
      fail(context, function.id, nullptr,
           "published text result contract differs from independently "
           "derived relays");
    // Every independently derived field requirement must be declared; a
    // declared one MIR does not derive only rejects more relays.
    const auto &declaredFields = function.ownerlessTextFields;
    if (!context.fieldContracts && !declaredFields.empty())
      fail(context, function.id, nullptr,
           "a field-level ownerless text contract is declared on a function "
           "that cannot carry one");
    for (const auto &field : fieldRequirements[function.id - 1])
      if (!std::binary_search(declaredFields.begin(), declaredFields.end(),
                              field)) {
        fail(context, function.id, nullptr,
             "ownerless text field contract omits an independently derived "
             "requirement");
        break;
      }
    std::set<std::size_t> declared;
    for (const auto index : function.ownerlessTextParameters) {
      if (index >= function.parameterTypes.size()) {
        fail(context, function.id, nullptr,
             "ownerless text contract has an invalid formal index");
        continue;
      }
      if (inlineTextType(function.parameterTypes[index]))
        declared.insert(index);
    }
    if (declared != requirements[function.id - 1])
      fail(context, function.id, nullptr,
           "ownerless text input contract differs from independently derived "
           "storage and forwarding");
    if (!declared.empty() &&
        (function.virtualMethod || function.overrideMethod ||
         function.linkage != LanguageLinkage::Gti))
      fail(context, function.id, nullptr,
           "unsupported dispatch erases an ownerless text contract");
    if (function.definitionKind == MirDefinitionKind::Source &&
        textType(function.returnType) &&
        function.returnBorrowOrigin == BorrowOriginKind::None)
      for (const auto &block : function.body.blocks)
        if (block.terminator.kind == MirTerminatorKind::Return &&
            block.terminator.value) {
          const auto returned = sources(context, *block.terminator.value);
          if (!returned.known ||
              !std::all_of(
                  returned.parameters.begin(), returned.parameters.end(),
                  [&](std::size_t index) { return declared.contains(index); }))
            fail(context, function.id, nullptr,
                 "ownerless text return has no independent result proof");
        }
    // A text field result (L-OWN-02) relays one formal's or the receiver's
    // field: each return reads exactly that field, or ownerless text.
    if (function.definitionKind == MirDefinitionKind::Source &&
        textFieldResult(function.returnType, function.returnBorrowOrigin,
                        function.returnBorrowParameter,
                        function.returnBorrowFields)) {
      const bool receiver =
          function.returnBorrowOrigin == BorrowOriginKind::Receiver;
      const OwnerlessTextField declared{
          .receiver = receiver,
          .parameter = receiver ? 0 : function.returnBorrowParameter,
          .field = function.returnBorrowFields.front().sourceFields.front()};
      if (!context.fieldContracts)
        fail(context, function.id, nullptr,
             "a text field result is declared on a function that cannot "
             "carry field contracts");
      else
        for (const auto &block : function.body.blocks)
          if (block.terminator.kind == MirTerminatorKind::Return &&
              block.terminator.value) {
            const auto returned = sources(context, *block.terminator.value);
            if (!returned.known || !returned.parameters.empty() ||
                std::any_of(
                    returned.fields.begin(), returned.fields.end(),
                    [&](const auto &field) { return field != declared; }))
              fail(context, function.id, nullptr,
                   "text field result returns other text than its declared "
                   "field");
          }
    }
  }
  (void)scan({program.module(), {}, {}}, 0, true);
  verifyDependentTextCarriers({program.module(), {}, {}}, 0);
  verifyTextCallBorrowedState({program.module(), {}, {}}, 0);
  verifyHeldBorrows({program.module(), {}, {}}, 0);
  verifyGuardedStores({program.module(), {}, {}}, 0);
  for (const auto &instance : program.classInstances()) {
    (void)scan({instance.fieldInitializers, {}, {}}, instance.id, true);
    (void)scan({instance.staticFieldInitializers, {}, {}}, instance.id, true);
    verifyDependentTextCarriers({instance.fieldInitializers, {}, {}},
                                instance.id);
    verifyDependentTextCarriers({instance.staticFieldInitializers, {}, {}},
                                instance.id);
    verifyTextCallBorrowedState({instance.fieldInitializers, {}, {}},
                                instance.id);
    verifyHeldBorrows({instance.fieldInitializers, {}, {}}, instance.id);
    verifyGuardedStores({instance.fieldInitializers, {}, {}}, instance.id);
    verifyTextCallBorrowedState({instance.staticFieldInitializers, {}, {}},
                                instance.id);
    verifyHeldBorrows({instance.staticFieldInitializers, {}, {}}, instance.id);
    verifyGuardedStores({instance.staticFieldInitializers, {}, {}},
                        instance.id);
  }
  std::vector<std::set<std::size_t>> constructorBodyNeeds;
  for (const auto &constructor : program.constructorInstances()) {
    const TextBody context{.body = constructor.body,
                           .types = constructor.parameterTypes,
                           .bindings = constructor.parameterBindings,
                           .publishedFields =
                               &constructorPublishedFields[constructor.id - 1],
                           .constructor = &constructor};
    std::set<OwnerlessTextField> fieldNeeds;
    const auto needed = scan(context, constructor.id, true, &fieldNeeds);
    verifyViewedText(context, constructor.id, constructor.owner);
    constructorBodyFieldNeeds.push_back(std::move(fieldNeeds));
    verifyDependentTextCarriers(context, constructor.id);
    verifyTextCallBorrowedState(context, constructor.id);
    verifyHeldBorrows(context, constructor.id);
    verifyGuardedStores(context, constructor.id);
    if (!std::includes(constructorRequirements[constructor.id - 1].begin(),
                       constructorRequirements[constructor.id - 1].end(),
                       needed.begin(), needed.end()))
      fail(context, constructor.id, nullptr,
           "constructor call requires an unrepresented ownerless text input "
           "contract");
    constructorBodyNeeds.push_back(needed);
  }
  for (const auto &destructor : program.destructorInstances()) {
    (void)scan({destructor.body, {}, {}}, destructor.owner, true);
    verifyDependentTextCarriers({destructor.body, {}, {}}, destructor.owner);
    verifyTextCallBorrowedState({destructor.body, {}, {}}, destructor.owner);
    verifyHeldBorrows({destructor.body, {}, {}}, destructor.owner);
    verifyGuardedStores({destructor.body, {}, {}}, destructor.owner);
  }
  for (const auto &lambda : program.lambdaInstances()) {
    const TextBody context{.body = lambda.body,
                           .types = lambda.parameterTypes,
                           .bindings = lambda.parameterBindings,
                           .lambda = &lambda};
    verifyDependentTextCarriers(context, lambda.id);
    verifyViewedText(context, lambda.id, std::nullopt);
    verifyTextCallBorrowedState(context, lambda.id);
    verifyHeldBorrows(context, lambda.id);
    verifyGuardedStores(context, lambda.id);
    if (!scan(context, lambda.id, true).empty())
      fail(context, lambda.id, nullptr,
           "lambda requires an unrepresented ownerless text input contract");
  }
  for (const auto &function : program.functionInstances())
    verifyReferentStores(functionContext(function), function.id);
  for (const auto &constructor : program.constructorInstances())
    verifyReferentStores({.body = constructor.body,
                          .types = constructor.parameterTypes,
                          .bindings = constructor.parameterBindings,
                          .constructor = &constructor},
                         constructor.id);
  for (const auto &destructor : program.destructorInstances())
    verifyReferentStores({destructor.body, {}, {}}, destructor.id);
  for (const auto &lambda : program.lambdaInstances())
    verifyReferentStores({.body = lambda.body,
                          .types = lambda.parameterTypes,
                          .bindings = lambda.parameterBindings,
                          .lambda = &lambda},
                         lambda.id);
  for (const auto &instance : program.classInstances()) {
    verifyReferentStores({instance.fieldInitializers, {}, {}}, instance.id);
    verifyReferentStores({instance.staticFieldInitializers, {}, {}},
                         instance.id);
  }
  verifyReferentStores({program.module(), {}, {}}, 0);
  for (const auto &storage : program.threadLocalStorage())
    verifyReferentStores({storage.initializer, {}, {}}, storage.symbol);
  for (const auto &[constructor, index, field] : publishedFieldRelays)
    if (field == 0
            ? std::any_of(constructorBodyFieldNeeds[constructor - 1].begin(),
                          constructorBodyFieldNeeds[constructor - 1].end(),
                          [&](const OwnerlessTextField &need) {
                            return !need.receiver && need.parameter == index;
                          })
            : constructorBodyFieldNeeds[constructor - 1].contains(
                  {.parameter = index, .field = field})) {
      const auto &instance = program.constructorInstances()[constructor - 1];
      fail({instance.body, instance.parameterTypes, instance.parameterBindings},
           constructor, nullptr,
           "re-rooted text field also reaches ownerless text storage");
    }
  for (const auto &[constructor, index] : publishedFormals) {
    if (constructorBodyNeeds[constructor - 1].contains(index)) {
      const auto &instance = program.constructorInstances()[constructor - 1];
      fail({instance.body, instance.parameterTypes, instance.parameterBindings},
           constructor, nullptr,
           "dependent text argument also reaches ownerless text storage");
    }
  }
  if (program.embeddingPlan())
    for (const auto &entry : program.embeddingPlan()->exports)
      if (entry.function && entry.function <= requirements.size() &&
          !requirements[entry.function - 1].empty())
        result.errors.push_back(
            {.bodyKind = MirBodyKind::Module,
             .message =
                 "native export erases an ownerless text input contract"});
  verifyPointerTargets();
  return std::move(result);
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
            if (textType(function.parameterTypes[parameter]) &&
                std::find(function.ownerlessTextParameters.begin(),
                          function.ownerlessTextParameters.end(),
                          parameter) == function.ownerlessTextParameters.end())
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
            const auto binding = std::find(function.parameterBindings.begin(),
                                           function.parameterBindings.end(),
                                           effect.source.identity);
            if (binding == function.parameterBindings.end())
              return false;
            const auto parameter = static_cast<std::size_t>(
                binding - function.parameterBindings.begin());
            if (std::find(function.ownerlessTextParameters.begin(),
                          function.ownerlessTextParameters.end(),
                          parameter) == function.ownerlessTextParameters.end())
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
  TextContracts contracts(program);
  const auto relays =
      contracts.initializerTextInputs(constructor, false).fieldRelays;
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

std::optional<std::size_t>
dependentTextFieldFormal(const MirProgram &program,
                         const MirConstructorInstance &constructor,
                         std::span<const SymbolId> path) {
  TextContracts contracts(program);
  for (const auto &[formal, target] :
       contracts.initializerTextInputs(constructor, false).fields)
    if (std::equal(target.begin(), target.end(), path.begin(), path.end()))
      return formal;
  return std::nullopt;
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

MirVerificationResult verifyOwnerlessTextContracts(const MirProgram &program) {
  return TextContracts(program).verify();
}

std::vector<bool> textFreeConstructors(const MirProgram &program) {
  TextContracts contracts(program);
  if (!contracts.verify().valid())
    return {};
  return contracts.textFreeConstructors();
}

PackageTextFacts packageTextFacts(const MirProgram &program) {
  TextContracts contracts(program);
  PackageTextFacts result;
  if (!contracts.verify().valid())
    return result;
  result.textFreeConstructors = contracts.textFreeConstructors();
  for (const auto &function : program.functionInstances()) {
    if (function.definitionKind != MirDefinitionKind::Source)
      continue;
    const auto &type = function.returnType;
    const bool reference = type.kind == SemanticType::Reference &&
                           type.arguments.size() == 1 &&
                           textType(type.arguments.front());
    std::optional<std::string> record;
    if (textType(type) || reference) {
      record = contracts.packageTextReturn(function);
      if (!record) {
        result.returns.emplace(function.id, std::nullopt);
        continue;
      }
    }
    if (const auto field = contracts.packageReceiverField(function))
      record = record ? *record + " " + *field : *field;
    if (const auto followed = contracts.followRecord(function))
      record = record ? *record + " " + *followed : *followed;
    if (record)
      result.returns.emplace(function.id, std::move(record));
  }
  return result;
}
} // namespace lang::mir_detail
