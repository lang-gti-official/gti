#include "mir_kept_inputs.h"

#include "mir_body_answers.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <ranges>
#include <string_view>

namespace lang::mir_detail {
namespace {

bool textType(const SemanticType &type) {
  return type.kind == SemanticType::StringView ||
         type.kind == SemanticType::CString;
}

const SemanticType &referent(const SemanticType &type) {
  return type.kind == SemanticType::Reference && type.arguments.size() == 1
             ? type.arguments.front()
             : type;
}

using PlaceTest = std::function<bool(const MirPlace &)>;

// Whether a place is, or is reached through borrows of, one that `input`
// accepts. An unresolved place may be.
bool reaches(const MirBody &body, MirPlaceId id, const PlaceTest &input) {
  for (std::size_t depth = 0; id && depth <= body.loans.size(); ++depth) {
    const auto *place = body.findPlace(id);
    if (!place)
      return true;
    if (place->root != MirPlaceRootKind::Loan)
      return input(*place);
    const auto *loan = body.findLoan(place->loan);
    if (!loan)
      return true;
    id = loan->source;
  }
  return id != 0;
}

// An unknown read can include an input only once that input has been used.
// Seed from direct mentions, then propagate through every successor
// (including failure and back edges). After the first mention keep the
// conservative carrier check.
std::set<MirInstructionId> possiblyExposed(const MirBody &body,
                                           const PlaceTest &input) {
  const auto borrows = [&](MirLoanId id) {
    const auto *loan = body.findLoan(id);
    return loan && reaches(body, loan->source, input);
  };
  const auto uses = [&](const MirOperand &operand) {
    return reaches(body, operand.place, input) || borrows(operand.loan);
  };
  const auto any = [&](const auto &operands) {
    return std::any_of(operands.begin(), operands.end(), uses);
  };
  std::set<MirInstructionId> exposed;
  std::set<MirBlockId> seen;
  std::vector<MirBlockId> pending;
  const auto propagate = [&](const MirTerminator &end) {
    for (auto target : terminatorSuccessors(end))
      if (seen.insert(target).second)
        pending.push_back(target);
  };
  for (const auto &block : body.blocks) {
    bool used = false;
    for (const auto &ins : block.instructions) {
      used |= (ins.destination && reaches(body, *ins.destination, input)) ||
              (ins.loan && borrows(*ins.loan)) ||
              (ins.receiver && uses(*ins.receiver)) || any(ins.operands);
      if (used)
        exposed.insert(ins.id);
    }
    const auto &end = block.terminator;
    if (used || (end.value && uses(*end.value)) || any(end.targetArguments) ||
        any(end.elseArguments) ||
        std::any_of(end.switchTargets.begin(), end.switchTargets.end(),
                    [&](const auto &arm) { return any(arm.arguments); }))
      propagate(end);
  }
  while (!pending.empty()) {
    const auto *block = body.findBlock(pending.back());
    pending.pop_back();
    if (!block)
      continue;
    for (const auto &ins : block->instructions)
      exposed.insert(ins.id);
    propagate(block->terminator);
  }
  return exposed;
}

// A staged argument captured before the first use of the input cannot contain
// it. A reference can observe later writes, so require the remaining
// preparation to consist solely of loads and input staging.
std::set<MirValueId>
preparedBeforeUse(const MirBlock &block, const MirInstruction &call,
                  const std::set<MirInstructionId> &exposed) {
  std::set<MirValueId> prepared;
  for (const auto &ins : block.instructions) {
    if (ins.id == call.id)
      break;
    if (!exposed.contains(ins.id)) {
      if (ins.kind == MirInstructionKind::CallInput && ins.result)
        prepared.insert(*ins.result);
    } else if (ins.kind != MirInstructionKind::Load &&
               ins.kind != MirInstructionKind::CallInput) {
      prepared.clear();
    }
  }
  return prepared;
}

} // namespace

const MirInstruction *mirProducer(const MirBody &body, MirValueId id) {
  const auto *value = body.findValue(id);
  const auto *block = value ? body.findBlock(value->definitionBlock) : nullptr;
  if (!block)
    return nullptr;
  const auto found =
      std::find_if(block->instructions.begin(), block->instructions.end(),
                   [&](const auto &i) { return i.id == value->definition; });
  return found == block->instructions.end() ? nullptr : &*found;
}

std::optional<MirCarrierRoot> mirOperandRoot(const MirBody &body,
                                             const MirOperand &operand) {
  const auto visit = [&](const auto &self, const MirOperand &input,
                         std::size_t depth) -> std::optional<MirCarrierRoot> {
    auto id = input.place;
    if (depth == 0)
      return std::nullopt;
    if (input.kind == MirOperandKind::Loan) {
      const auto *loan = body.findLoan(input.loan);
      if (!loan)
        return std::nullopt;
      id = loan->source;
    } else if (input.kind == MirOperandKind::Value) {
      const auto *producer = mirProducer(body, input.value);
      if (!producer)
        return std::nullopt;
      if (!producer->operands.empty())
        return self(self, producer->operands.front(), depth - 1);
      return producer->receiver ? self(self, *producer->receiver, depth - 1)
                                : std::nullopt;
    }
    const auto *place = body.findPlace(id);
    if (!place)
      return std::nullopt;
    switch (place->root) {
    case MirPlaceRootKind::Binding:
      return MirCarrierRoot{place->root, place->binding};
    case MirPlaceRootKind::This:
      return MirCarrierRoot{place->root, 0};
    case MirPlaceRootKind::Symbol:
      return MirCarrierRoot{place->root, place->symbol};
    case MirPlaceRootKind::Loan:
      return self(self, {.kind = MirOperandKind::Loan, .loan = place->loan},
                  depth - 1);
    case MirPlaceRootKind::Value:
      return self(self, {.kind = MirOperandKind::Value, .value = place->value},
                  depth - 1);
    case MirPlaceRootKind::Temporary:
      return MirCarrierRoot{place->root, place->temporary};
    default:
      return std::nullopt;
    }
  };
  return visit(visit, operand, 16);
}

bool mirStoredInto(const MirCarrierFlow &flow, const MirCarrierRoot &root,
                   const std::function<bool(MirLoanId)> &holds) {
  for (const auto *stores : {&flow.storeInputsByTarget, &flow.hiddenStores})
    for (const auto &[instruction, targets] : *stores)
      if (const auto found = targets.find(root); found != targets.end())
        if (!found->second ||
            std::any_of(found->second->begin(), found->second->end(), holds))
          return true;
  return false;
}

bool KeptInputs::lendsText(const SemanticType &root) {
  std::vector<const SemanticType *> seen;
  std::vector<std::pair<const SemanticType *, bool>> pending{
      {&referent(root), false}};
  while (!pending.empty()) {
    const auto [type, stored] = pending.back();
    pending.pop_back();
    if (stored &&
        (type->kind == SemanticType::Char || type->kind == SemanticType::Int8 ||
         type->kind == SemanticType::UInt8))
      return true;
    if (type->kind == SemanticType::Unknown ||
        type->kind == SemanticType::TypeParameter ||
        type->kind == SemanticType::Lambda)
      return true;
    if (std::any_of(seen.begin(), seen.end(),
                    [&](const auto *other) { return *other == *type; }))
      continue;
    seen.push_back(type);
    for (const auto &argument : type->arguments)
      pending.emplace_back(&argument, true);
    if (type->kind == SemanticType::Class) {
      const auto *record =
          findMirClassByType(program, *type, MirClassTypeMatch::First);
      if (!record || record->polymorphic || record->abstract)
        return true;
      for (const auto &field : record->declaredFields)
        pending.emplace_back(&field.type, false);
      for (const auto &base : record->bases)
        if (const auto *parent = program.findClassInstance(base.instance))
          pending.emplace_back(&parent->type, false);
        else
          return true;
    } else if (type->kind == SemanticType::Enum) {
      if (const auto *record = program.findPayloadEnum(*type))
        for (const auto &variant : record->variants)
          for (const auto &payload : variant.payloadTypes)
            pending.emplace_back(&payload, false);
    }
  }
  return false;
}

const std::vector<const MirFunctionInstance *> &
KeptInputs::overrides(const MirFunctionInstance &method) {
  auto [found, fresh] = dispatched.try_emplace(method.id);
  if (!fresh)
    return found->second;
  std::set<FunctionId> roots(method.virtualRoots.begin(),
                             method.virtualRoots.end());
  roots.insert(method.declaration);
  // One declaration serves every instance of a generic interface, but an
  // object is called only through the instances it derives from.
  const auto derives = [&](HirClassInstanceId owner) {
    std::set<HirClassInstanceId> seen{owner};
    std::vector<HirClassInstanceId> pending{owner};
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      const auto *record = program.findClassInstance(id);
      if (!record || id == method.owner)
        return true;
      for (const auto *bases : {&record->bases, &record->structuralBases})
        for (const auto &base : *bases)
          if (seen.insert(base.instance).second)
            pending.push_back(base.instance);
    }
    return false;
  };
  for (const auto &candidate : program.functionInstances())
    if (candidate.owner &&
        (roots.contains(candidate.declaration) ||
         std::any_of(candidate.virtualRoots.begin(),
                     candidate.virtualRoots.end(),
                     [&](FunctionId root) { return roots.contains(root); })))
      if (derives(*candidate.owner))
        found->second.push_back(&candidate);
  return found->second;
}

namespace {
// In a package's record: every store of the function is one the record names.
constexpr std::string_view everyStoreNamed = "n";

bool namesEveryStore(std::string_view record) {
  return std::ranges::any_of(
      record | std::views::split(' '), [](const auto &entry) {
        return std::ranges::equal(entry, everyStoreNamed);
      });
}
} // namespace

std::optional<std::string>
KeptInputs::packageRecord(const MirFunctionInstance &function,
                          const MirRetainingStoreEffects &effects) {
  auto record = packageRetention(program, function, effects);
  if (!record)
    return record;
  if (writesOwnedText(function.id))
    markOwnedText(*record);
  if (!effects.complete)
    return record;
  // As for an input that is lent. `lent` only adds views of the input's own
  // storage to what counts, and `direct` only leaves out calls that are given
  // nothing but this body's locals. So a no here is a no for a direct call too.
  const auto kept = [&](std::size_t input, const SemanticType &type) {
    return (mirTypeMayCarryTextOrReference(program, type) || lendsText(type)) &&
           ask({MirBodyKind::Function,
                function.id,
                input,
                {.lent = true, .direct = false, .routes = everywhere}});
  };
  const auto *owner = function.owner && !function.staticMember
                          ? program.findClassInstance(*function.owner)
                          : nullptr;
  if (owner && kept(receiver, owner->type))
    return std::nullopt;
  for (std::size_t index = 0; index < function.parameterTypes.size(); ++index)
    if (kept(index, function.parameterTypes[index]))
      return std::nullopt;
  if (!effects.effects.empty())
    record->append(" ").append(everyStoreNamed);
  return record;
}

bool KeptInputs::writesOwnedText(HirFunctionInstanceId function) {
  if (!ownedText)
    ownedText = ownedTextWriters(program);
  return ownedText->contains(function);
}

std::optional<bool> KeptInputs::recorded(const Query &query,
                                         const std::string &record) {
  const auto [found, fresh] =
      answered.try_emplace(std::pair{query.kind, query.callee});
  if (fresh)
    if (auto answers = BodyAnswers::read(record))
      found->second = std::make_shared<const BodyAnswers>(*std::move(answers));
  if (!found->second)
    return std::nullopt;
  return query.input == closure ||
         found->second->keeps(query.input == receiver ? 0 : query.input + 1,
                              query.how.lent, query.how.direct,
                              query.how.routes);
}

bool KeptInputs::recordedLambda(const Query &query, const std::string &record) {
  auto asked = query;
  // The record counts its captures as the first input.
  if (query.input == closure)
    asked.input = receiver;
  return recorded(asked, record).value_or(true);
}

std::optional<bool> KeptInputs::resolve(const Query &query, Callee &callee) {
  if (query.kind == MirBodyKind::Function) {
    const auto *function = program.findFunctionInstance(query.callee);
    if (!function)
      return true;
    // A package-defined function whose body is not here, only a placeholder,
    // keeps what its recorded retention says another input holds afterwards.
    if (function->definitionKind != MirDefinitionKind::Source) {
      // A native function can only put text where a reference it is passed
      // leads. What it keeps behind a raw pointer is the unsafe caller's
      // obligation, as at any call whose only destination is one.
      if (!program.checkedPackageDefinition(query.callee))
        return std::any_of(
            function->parameterTypes.begin(), function->parameterTypes.end(),
            [&](const SemanticType &type) {
              const std::size_t index = &type - function->parameterTypes.data();
              return type.kind == SemanticType::Reference &&
                     type.referenceAccess == AccessMode::Mutable &&
                     (query.how.routes & route(index)) != 0 &&
                     mirTypeMayCarryTextOrReference(program, type);
            });
      if (const auto known =
              recorded(query, program.checkedPackageRetention(query.callee)))
        return known;
      const auto retained = analysis.retainingStores(query.callee);
      // The producer asked the body. What the named stores keep is known at
      // the call.
      if (retained.complete &&
          namesEveryStore(program.checkedPackageRetention(query.callee)))
        return false;
      // A producer supplies the body of a function whose stores it does not
      // know unless no input could name a place for text (packageRetention).
      const auto *owner = function->owner && !function->staticMember
                              ? program.findClassInstance(*function->owner)
                              : nullptr;
      if (!retained.complete &&
          (std::any_of(function->parameterTypes.begin(),
                       function->parameterTypes.end(),
                       [&](const SemanticType &type) {
                         return mirTypeMayCarryTextOrReference(program, type);
                       }) ||
           (owner && mirTypeMayCarryTextOrReference(program, owner->type))))
        return true;
      return std::any_of(
          retained.effects.begin(), retained.effects.end(),
          [&](const MirRetainingStoreEffect &effect) {
            if (query.input == receiver)
              return effect.source.kind == MirPlaceRootKind::This &&
                     effect.source != effect.destination;
            return mirRetainingParameterIndex(function->body,
                                              function->parameterTypes,
                                              function->parameterBindings,
                                              effect.source) == query.input;
          });
    }
    callee = {&function->body, &function->parameterTypes,
              &function->parameterBindings};
  } else if (query.kind == MirBodyKind::Constructor) {
    // A package supplies only constructors that write nothing but the object.
    if (const auto *record = program.packageConstructor(query.callee))
      return recorded(query, *record).value_or(false);
    const auto *constructor = program.findConstructorInstance(query.callee);
    if (!constructor ||
        constructor->definitionKind != MirDefinitionKind::Source)
      return true;
    callee = {&constructor->body, &constructor->parameterTypes,
              &constructor->parameterBindings};
  } else if (query.kind == MirBodyKind::Destructor) {
    // A package supplies only destructors that write nothing but the object.
    if (const auto *record = program.packageDestructor(query.callee))
      return recorded(query, *record).value_or(false);
    const auto *destructor = program.findDestructorInstance(query.callee);
    if (!destructor || destructor->definitionKind != MirDefinitionKind::Source)
      return true;
    static const std::vector<SemanticType> noTypes;
    static const std::vector<HirBindingId> noBindings;
    callee = {&destructor->body, &noTypes, &noBindings};
  } else {
    if (const auto *record = program.packageLambda(query.callee))
      return recordedLambda(query, *record);
    const auto *lambda = program.findLambda(query.callee);
    if (!lambda || lambda->definitionKind != MirDefinitionKind::Source)
      return true;
    callee = {&lambda->body, &lambda->parameterTypes,
              &lambda->parameterBindings};
  }
  if (query.input != receiver && query.input != closure &&
      query.input >= callee.types->size())
    return true;
  return std::nullopt;
}

KeptInputs::Routes KeptInputs::route(std::size_t input) {
  if (input == receiver)
    return Routes{1} << 63;
  if (input == closure)
    return Routes{1} << 62;
  return Routes{1} << std::min<std::size_t>(input, 61);
}

bool KeptInputs::leads(const SemanticType &root) {
  const auto &type = referent(root);
  if (type.kind == SemanticType::RawPointer && type.arguments.size() == 1 &&
      type.arguments.front().kind == SemanticType::Void)
    return true;
  if (textType(type) || isPassiveScalarValueType(type))
    return false;
  const auto [found, fresh] = leading.try_emplace(type);
  if (fresh)
    found->second = mirTypeMayCarryTextOrReference(program, type);
  return found->second;
}

std::size_t KeptInputs::TypeHash::operator()(const SemanticType &type) const {
  std::size_t hash = static_cast<std::size_t>(type.kind);
  const auto mix = [&](std::size_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  };
  mix(type.classId);
  mix(type.enumId);
  mix(type.lambdaId);
  for (const auto &argument : type.arguments)
    mix((*this)(argument));
  return hash;
}

KeptInputs::Links::Node KeptInputs::Links::find(Node node) {
  auto found = parents.find(node);
  while (found != parents.end() && found->second != node) {
    node = found->second;
    found = parents.find(node);
  }
  return node;
}

namespace {
// The storage or value that an operand or place names.
std::optional<std::pair<MirPlaceRootKind, std::size_t>>
namedNode(const MirBody &body, const MirOperand &operand) {
  auto place = operand.place;
  if (operand.kind == MirOperandKind::Value)
    return std::pair{MirPlaceRootKind::Value, std::size_t(operand.value)};
  if (operand.kind == MirOperandKind::Loan) {
    const auto *loan = body.findLoan(operand.loan);
    place = loan ? loan->source : 0;
  }
  for (std::size_t depth = 0; depth <= body.loans.size(); ++depth) {
    const auto *found = body.findPlace(place);
    if (!found)
      return std::nullopt;
    switch (found->root) {
    case MirPlaceRootKind::Binding:
      return std::pair{found->root, std::size_t(found->binding)};
    case MirPlaceRootKind::Symbol:
      return std::pair{found->root, std::size_t(found->symbol)};
    case MirPlaceRootKind::Temporary:
      return std::pair{found->root, std::size_t(found->temporary)};
    case MirPlaceRootKind::Value:
      return std::pair{found->root, std::size_t(found->value)};
    case MirPlaceRootKind::This:
      return std::pair{found->root, std::size_t{0}};
    case MirPlaceRootKind::Loan: {
      const auto *loan = body.findLoan(found->loan);
      if (!loan)
        return std::nullopt;
      place = loan->source;
      break;
    }
    default:
      return std::nullopt;
    }
  }
  return std::nullopt;
}

// Whether a callee is only lent an operand to read.
bool readOnly(const MirBody &body, const MirOperand &operand) {
  if (operand.type.kind == SemanticType::Reference)
    return operand.type.referenceAccess == AccessMode::ReadOnly;
  if (operand.kind == MirOperandKind::BorrowRead)
    return true;
  const auto *stage = operand.kind == MirOperandKind::Value
                          ? mirProducer(body, operand.value)
                          : nullptr;
  return stage && stage->kind == MirInstructionKind::CallInput &&
         (stage->callInputKind == HirCallInputKind::ReadBorrow ||
          stage->callInputKind == HirCallInputKind::ReadTemporaryBorrow);
}
} // namespace

// A pointer passes from an operand to a result or destination, and in a call
// between any arguments the callee may write. Safe code records a reference
// that a read-only argument keeps, so those do not join the others.
KeptInputs::Links &KeptInputs::links(const MirBody &body) {
  const auto [found, fresh] = connected.try_emplace(&body);
  auto &links = found->second;
  if (!fresh)
    return links;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone ||
          instruction.kind == MirInstructionKind::Drop ||
          instruction.kind == MirInstructionKind::EndBorrow ||
          instruction.kind == MirInstructionKind::Lifecycle)
        continue;
      const bool call = instruction.kind == MirInstructionKind::Call ||
                        instruction.kind == MirInstructionKind::Construct;
      std::vector<Links::Node> targets;
      if (instruction.result && leads(instruction.info.type))
        targets.emplace_back(MirPlaceRootKind::Value, *instruction.result);
      if (instruction.destination)
        if (const auto *place = body.findPlace(*instruction.destination);
            place && leads(place->type))
          if (const auto node = namedNode(
                  body, {.kind = MirOperandKind::Copy, .place = place->id}))
            targets.push_back(*node);
      std::optional<Links::Node> written;
      const auto visit = [&](const MirOperand &operand) {
        const auto node = namedNode(body, operand);
        if (!node || !leads(operand.type))
          return;
        for (const auto &target : targets)
          links.join(*node, target);
        if (call && !readOnly(body, operand)) {
          if (written)
            links.join(*node, *written);
          written = node;
        }
      };
      for (const auto &operand : instruction.operands)
        visit(operand);
      if (instruction.receiver)
        visit(*instruction.receiver);
    }
  return links;
}

KeptInputs::Routes
KeptInputs::routesTo(const MirBody &body, const MirInstruction &call,
                     const std::vector<MirCarrierRoot> &storage) {
  auto &joined = links(body);
  std::set<Links::Node> targets;
  for (const auto &root : storage)
    targets.insert(joined.find({root.kind, root.identity}));
  Routes routes = 0;
  const auto visit = [&](const MirOperand &operand, std::size_t input) {
    if (!leads(operand.type))
      return;
    const auto node = namedNode(body, operand);
    if (!node || targets.contains(joined.find(*node)))
      routes |= route(input);
  };
  for (std::size_t index = 0; index < call.operands.size(); ++index)
    visit(call.operands[index], index);
  if (call.receiver)
    visit(*call.receiver, call.lambdaTarget ? closure : receiver);
  return routes;
}

std::vector<MirCarrierRoot> KeptInputs::connectedTo(const MirBody &body,
                                                    const MirOperand &operand) {
  const auto node = namedNode(body, operand);
  if (!node || !leads(operand.type))
    return {};
  auto &joined = links(body);
  // A staged operand is a value; its storage is what it was staged from.
  const auto own = mirOperandRoot(body, operand);
  const auto group = joined.find(*node);
  std::set<MirCarrierRoot> roots;
  for (const auto &place : body.places)
    if (place.projections.empty() &&
        (place.root == MirPlaceRootKind::Binding ||
         place.root == MirPlaceRootKind::This) &&
        joined.find({place.root, place.binding}) == group &&
        mirTypeMayCarryTextOrReference(program, place.type))
      roots.insert({place.root, place.binding});
  if (own)
    roots.erase(*own);
  return {roots.begin(), roots.end()};
}

bool KeptInputs::callKeeps(const MirInstruction &call, std::size_t input,
                           How how) {
  if (call.kind == MirInstructionKind::Construct)
    return !call.constructorTarget ||
           keeps(
               {MirBodyKind::Constructor, *call.constructorTarget, input, how});
  if (call.lambdaTarget)
    return keeps({MirBodyKind::Lambda, *call.lambdaTarget,
                  input == receiver ? closure : input, how});
  const auto *target = call.functionTarget
                           ? program.findFunctionInstance(*call.functionTarget)
                           : nullptr;
  return !target || keeps({MirBodyKind::Function, target->id, input, how,
                           call.dispatch == CallDispatch::Virtual});
}

// Cleanup hands an object to its destructors only. Anything else with no
// known operand may keep what it reads.
bool KeptInputs::cleanupKeeps(const MirBody &body,
                              const MirInstruction &instruction, How how) {
  std::vector<const MirDropType *> recipes;
  if (instruction.kind == MirInstructionKind::Drop) {
    for (const auto &event : instruction.lifecycle) {
      const auto *obligation = body.findDropObligation(event.source);
      if (event.kind != MirLifecycleEventKind::Drop || !obligation ||
          instruction.destination != obligation->place)
        return true;
      recipes.push_back(&obligation->dropType);
    }
  } else if (instruction.kind == MirInstructionKind::CleanupBeforeAssign &&
             instruction.replacementCleanup) {
    recipes.push_back(&*instruction.replacementCleanup);
  }
  if (recipes.empty())
    return true;
  how.routes = route(receiver);
  return std::any_of(recipes.begin(), recipes.end(), [&](const auto *recipe) {
    return cleanupKeeps(analysis.cleanupRuns(*recipe), how);
  });
}

bool KeptInputs::cleanupKeeps(const std::optional<MirCleanup> &cleanup,
                              How how) {
  return !cleanup ||
         std::ranges::any_of(cleanup->omitted,
                             [&](const auto record) {
                               const auto answers = BodyAnswers::read(record);
                               return answers &&
                                      answers->keeps(0, how.lent, how.direct,
                                                     how.routes);
                             }) ||
         std::ranges::any_of(cleanup->destructors, [&](const auto id) {
           return keeps({MirBodyKind::Destructor, id, receiver, how});
         });
}

std::string KeptInputs::cleanupRecord(HirClassInstanceId view) {
  const auto cleanup = analysis.cleanupRuns(view);
  if (!cleanup)
    return "?";
  BodyAnswers result{.outside = true};
  std::set<std::size_t> targets;
  bool known = true;
  const auto add = [&](const BodyAnswers &answers) {
    if (!answers.outside)
      return;
    known &= answers.targets.has_value();
    if (answers.targets)
      targets.insert(answers.targets->begin(), answers.targets->end());
  };
  for (const auto record : cleanup->omitted)
    if (const auto answers = BodyAnswers::read(record))
      add(*answers);
  for (const auto id : cleanup->destructors) {
    if (const auto *record = program.packageDestructor(id)) {
      if (const auto answers = BodyAnswers::read(*record))
        add(*answers);
      continue;
    }
    if (analysis.packageDestructor(id))
      continue;
    const auto roots = analysis.destructorTargets(id);
    known &= roots.has_value();
    if (roots)
      for (const auto root : *roots)
        targets.insert(root == mirCallerReach ? BodyAnswers::reach : 0);
  }
  if (known)
    result.targets.emplace(targets.begin(), targets.end());
  for (const bool lent : {false, true})
    for (const bool direct : {false, true}) {
      const auto kept = [&](const std::optional<HirDestructorInstanceId> id,
                            std::string_view record) {
        if (id)
          return keepsInput(MirBodyKind::Destructor, *id, receiver, lent,
                            direct, route(receiver));
        const auto answers = BodyAnswers::read(record);
        return answers && answers->keeps(0, lent, direct, route(receiver));
      };
      if (std::ranges::any_of(
              cleanup->omitted,
              [&](const auto record) { return kept({}, record); }) ||
          std::ranges::any_of(cleanup->destructors,
                              [&](const auto id) { return kept(id, {}); }))
        result.kept.push_back({0, lent, direct, route(receiver)});
    }
  return result.text();
}

bool KeptInputs::keeps(const Query &query) {
  const auto [found, fresh] = answers.try_emplace(query);
  if (fresh) {
    pending.push_back(query);
    solving.push_back(query);
  }
  auto &answer = found->second;
  if (!answer.kept && !answer.settled && current)
    answer.users.insert(*current);
  return answer.kept;
}

bool KeptInputs::ask(const Query &query) {
  (void)keeps(query);
  while (!pending.empty()) {
    const auto next = pending.back();
    pending.pop_back();
    if (answers.at(next).kept)
      continue;
    current = &next;
    const bool kept = evaluate(next);
    current = nullptr;
    if (!kept)
      continue;
    auto &answer = answers.at(next);
    answer.kept = true;
    pending.insert(pending.end(), answer.users.begin(), answer.users.end());
  }
  for (const auto &solved : solving) {
    auto &answer = answers.at(solved);
    answer.settled = true;
    answer.users.clear();
  }
  solving.clear();
  return answers.at(query).kept;
}

bool KeptInputs::keepsInput(MirBodyKind kind, std::size_t callee,
                            std::size_t input, bool lent, bool direct,
                            Routes routes) {
  return ask({kind, callee, input, {lent, direct, routes}});
}

bool KeptInputs::functionKeeps(HirFunctionInstanceId function,
                               std::size_t input, Routes routes, bool direct) {
  const auto *target = program.findFunctionInstance(function);
  const bool lent =
      target && (input == receiver || (input < target->parameterTypes.size() &&
                                       target->parameterTypes[input].kind ==
                                           SemanticType::Reference));
  return ask({MirBodyKind::Function, function, input, {lent, direct, routes}});
}

bool KeptInputs::calleeKeeps(const MirInstruction &call, std::size_t input,
                             Routes routes) {
  const How how{.lent =
                    input == receiver || input == closure ||
                    (input < call.operands.size() &&
                     call.operands[input].type.kind == SemanticType::Reference),
                .direct = input == receiver && !call.lambdaTarget,
                .routes = routes};
  if (callKeeps(call, input, how))
    return true;
  // Solve what that asked for the first time.
  if (pending.empty())
    return false;
  const Query first = pending.back();
  (void)ask(first);
  return callKeeps(call, input, how);
}

// Whether a body may keep an input somewhere its caller cannot see: only where
// one of its own unknown-effect instructions reads what that input brought in
// (or unknown contents). A callee is followed; an opaque call that never sees
// the input keeps none.
bool KeptInputs::evaluate(const Query &query) {
  if (query.dispatched) {
    // Any override may run. One may keep what the named method declares.
    const auto &method = *program.findFunctionInstance(query.callee);
    const std::size_t source = query.input == receiver ? 0 : query.input + 1;
    if (std::any_of(method.declaredStores.begin(), method.declaredStores.end(),
                    [&](const DeclaredStore &store) {
                      return store.permitted && store.source == source;
                    }))
      return true;
    const auto &methods = overrides(method);
    return std::any_of(methods.begin(), methods.end(), [&](const auto *target) {
      return (target->definitionKind == MirDefinitionKind::Source ||
              program.checkedPackageDefinition(target->id)) &&
             keeps({MirBodyKind::Function, target->id, query.input, query.how});
    });
  }
  Callee callee;
  if (const auto known = resolve(query, callee))
    return *known;
  const auto &body = *callee.body;
  const bool argument = query.input != receiver && query.input != closure;
  // The elements of a parameter pack share a binding.
  HirBindingId binding = 0;
  std::optional<std::size_t> element;
  if (argument) {
    for (const auto candidate : *callee.bindings)
      for (std::size_t index = 0; !binding && index <= callee.types->size();
           ++index) {
        const auto part = index ? std::optional{index - 1} : std::nullopt;
        if (mirRetainingParameterIndex(
                body, *callee.types, *callee.bindings,
                {MirPlaceRootKind::Binding, candidate, part}) == query.input) {
          binding = candidate;
          element = part;
        }
      }
    if (!binding)
      return true;
  }
  const auto *type = argument ? &(*callee.types)[query.input] : nullptr;
  // Views of the input's own storage count where that storage is lent.
  const bool lent =
      query.how.lent && (!type || lendsText(*type)) &&
      (query.input != receiver || [&] {
        for (const auto &place : body.places)
          if (place.root == MirPlaceRootKind::This && place.projections.empty())
            return lendsText(place.type);
        return true;
      }());
  const PlaceTest input = [&](const MirPlace &place) {
    if (query.input == closure)
      return place.capture != 0;
    if (query.input == receiver)
      return place.root == MirPlaceRootKind::This;
    if (place.root != MirPlaceRootKind::Binding || place.binding != binding)
      return false;
    const auto *part = element && !place.projections.empty()
                           ? &place.projections.front()
                           : nullptr;
    return !part || part->kind != MirProjectionKind::PackElement ||
           !part->constantIndex || *part->constantIndex == *element;
  };
  // What the input brought in: its entry loans, and text or a reference that
  // this body copied out of an object.
  std::set<MirLoanId> entries;
  std::set<MirLoanId> borrows;
  for (const auto &loan : body.loans) {
    const auto *source = body.findPlace(loan.source);
    if (!source)
      continue;
    if (reaches(body, loan.source, input))
      borrows.insert(loan.id);
    if (input(*source)
            ? loan.entry || lent ||
                  (loan.kind == MirLoanKind::Stored &&
                   (!source->projections.empty() || query.input == closure) &&
                   (textType(source->type) ||
                    source->type.kind == SemanticType::Reference))
            : lent && borrows.contains(loan.id))
      entries.insert(loan.id);
  }
  const auto isEntry = [&](MirLoanId id) { return entries.contains(id); };
  const auto &flow = flows(body);
  const auto isInput = [&](const MirCarrierRoot &root) {
    if (query.input == receiver)
      return root.kind == MirPlaceRootKind::This && root != mirCallerReach;
    if (argument)
      return root.kind == MirPlaceRootKind::Binding &&
             root.identity == binding &&
             (!element || !root.packElement || root.packElement == element);
    return root.kind == MirPlaceRootKind::Symbol &&
           std::any_of(
               body.places.begin(), body.places.end(), [&](const auto &place) {
                 return place.capture != 0 && place.symbol == root.identity;
               });
  };
  // Which input supplied a root, if one did.
  const auto suppliedBy =
      [&](const MirCarrierRoot &root) -> std::optional<std::size_t> {
    if (root == mirCallerReach)
      return std::nullopt;
    if (root.kind == MirPlaceRootKind::This)
      return receiver;
    if (root.kind == MirPlaceRootKind::Symbol)
      return std::any_of(body.places.begin(), body.places.end(),
                         [&](const auto &place) {
                           return place.capture != 0 &&
                                  place.symbol == root.identity;
                         })
                 ? std::optional{closure}
                 : std::nullopt;
    if (root.kind != MirPlaceRootKind::Binding ||
        std::find(callee.bindings->begin(), callee.bindings->end(),
                  root.identity) == callee.bindings->end())
      return std::nullopt;
    return mirRetainingParameterIndex(body, *callee.types, *callee.bindings,
                                      root);
  };
  // Storage of this body, or that it reaches in another way, may lead there.
  // Another input does only where the caller or this body made it.
  std::set<std::size_t> redirected;
  const auto rootLeads = [&](const MirCarrierRoot &root) {
    const auto source = suppliedBy(root);
    // A new object may hold references to the constructor's other inputs.
    return !source || (query.how.routes & route(*source)) != 0 ||
           (query.kind == MirBodyKind::Constructor && *source == receiver) ||
           redirected.contains(*source);
  };
  const auto operandLeads = [&](const MirOperand &operand,
                                const MirCarrierFlow::UnresolvedInput *facts) {
    if (!leads(operand.type))
      return false;
    if (facts && facts->storage && !facts->storage->empty())
      return std::any_of(facts->storage->begin(), facts->storage->end(),
                         rootLeads);
    auto node = namedNode(body, operand);
    for (std::size_t depth = 0;
         node && node->first == MirPlaceRootKind::Value && depth < 16;
         ++depth) {
      const auto *producer = mirProducer(body, node->second);
      if (!producer || producer->operands.size() != 1 ||
          (producer->kind != MirInstructionKind::CallInput &&
           producer->kind != MirInstructionKind::Load &&
           producer->kind != MirInstructionKind::Move &&
           producer->kind != MirInstructionKind::Borrow))
        return true;
      node = namedNode(body, producer->operands.front());
    }
    return !node || node->first == MirPlaceRootKind::Value ||
           rootLeads({node->first, node->second});
  };
  // Whether writing a place, or cleaning up what it holds, may reach there.
  const auto placeLeads = [&](MirPlaceId id) {
    const auto node =
        namedNode(body, {.kind = MirOperandKind::Copy, .place = id});
    if (!node || node->first != MirPlaceRootKind::Value)
      return !node || rootLeads({node->first, node->second});
    const auto *pointer = body.findValue(node->second);
    return !pointer || operandLeads({.kind = MirOperandKind::Value,
                                     .value = node->second,
                                     .type = pointer->info.type},
                                    nullptr);
  };
  if (query.how.routes != everywhere)
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &block : body.blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone ||
              instruction.kind == MirInstructionKind::Drop ||
              instruction.kind == MirInstructionKind::EndBorrow)
            continue;
          const auto redirect = [&](const MirOperand &target) {
            const auto node = namedNode(body, target);
            if (!node || !leads(target.type))
              return;
            const auto source = suppliedBy({node->first, node->second});
            if (source && !rootLeads({node->first, node->second}) &&
                redirected.insert(*source).second)
              changed = true;
          };
          const bool pointer = std::any_of(
              instruction.operands.begin(), instruction.operands.end(),
              [&](const auto &operand) {
                return operand.type.kind != SemanticType::Reference &&
                       operandLeads(operand, nullptr);
              });
          if (!pointer)
            continue;
          if (instruction.destination)
            if (const auto *place = body.findPlace(*instruction.destination))
              redirect({.kind = MirOperandKind::Copy,
                        .place = place->id,
                        .type = place->type});
          if (instruction.kind != MirInstructionKind::Call &&
              instruction.kind != MirInstructionKind::Construct)
            continue;
          for (const auto &operand : instruction.operands)
            if (operand.type.kind == SemanticType::Reference)
              redirect(operand);
          if (instruction.receiver)
            redirect(*instruction.receiver);
        }
    }
  // No summary states a store that a lambda is known to make, nor one behind
  // a reference that an input holds. A closure's captures are one input here,
  // but each is storage of its own.
  for (const auto &[site, writes] : flow.storeInputsByTarget)
    for (const auto &[root, held] : writes)
      if (held && (query.input == closure || !isInput(root)) &&
          (root == mirCallerReach || (query.kind == MirBodyKind::Lambda &&
                                      mirCallerStorage(body, root))) &&
          rootLeads(root) && std::any_of(held->begin(), held->end(), isEntry))
        return true;
  // Whether unknown contents of storage that another input supplied may
  // include this input's: only if this body put them there. Nullopt if the
  // storage is this body's own.
  const auto suppliedHolds =
      [&](const std::vector<MirCarrierRoot> &roots) -> std::optional<bool> {
    bool held = false;
    for (const auto &root : roots) {
      if (isInput(root))
        return true;
      if (root != mirCallerReach && !mirCallerStorage(body, root) &&
          (root.kind != MirPlaceRootKind::Binding ||
           std::find(callee.bindings->begin(), callee.bindings->end(),
                     root.identity) == callee.bindings->end()))
        return std::nullopt;
      held = held || mirStoredInto(flow, root, isEntry);
    }
    return roots.empty() ? std::nullopt : std::optional{held};
  };
  std::optional<std::set<MirInstructionId>> exposed;
  const auto usedBefore = [&](MirInstructionId id) {
    if (!exposed)
      exposed = possiblyExposed(body, input);
    return exposed->contains(id);
  };
  const auto holds = [&](const MirCarriedLoans &fact, MirInstructionId id) {
    return fact ? std::any_of(fact->begin(), fact->end(), isEntry)
                : usedBefore(id);
  };
  std::set<MirInstructionId> stashes;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone ||
          std::find(flow.incompleteEffectInstructions.begin(),
                    flow.incompleteEffectInstructions.end(),
                    instruction.id) == flow.incompleteEffectInstructions.end())
        continue;
      const auto read = flow.reads.find(instruction.id);
      const auto inputs = flow.unresolvedInputs.find(instruction.id);
      const std::size_t count =
          instruction.operands.size() + (instruction.receiver ? 1 : 0);
      const bool known = inputs != flow.unresolvedInputs.end() &&
                         inputs->second.size() == count;
      const bool followed =
          instruction.kind == MirInstructionKind::Construct
              ? instruction.constructorTarget.has_value()
              : instruction.kind == MirInstructionKind::Call &&
                    (instruction.functionTarget || instruction.lambdaTarget);
      if (!known || count == 0) {
        if (read == flow.reads.end())
          continue;
        std::optional<bool> supplied;
        if (!read->second &&
            (instruction.kind == MirInstructionKind::Drop ||
             instruction.kind == MirInstructionKind::CleanupBeforeAssign) &&
            instruction.destination)
          if (const auto root =
                  mirOperandRoot(body, {.kind = MirOperandKind::Copy,
                                        .place = *instruction.destination}))
            supplied = suppliedHolds({*root});
        if ((!instruction.destination ||
             placeLeads(*instruction.destination)) &&
            (supplied ? *supplied : holds(read->second, instruction.id)) &&
            cleanupKeeps(body, instruction, query.how))
          return true;
        continue;
      }
      // The callee's inputs that may lead where the caller asked about, and
      // those that lead only to what another input supplied.
      Routes onward = 0;
      Routes aside = 0;
      for (std::size_t index = 0; index < count; ++index) {
        const bool isReceiver = index == instruction.operands.size();
        const auto &operand =
            isReceiver ? *instruction.receiver : instruction.operands[index];
        if (!leads(operand.type))
          continue;
        const auto bit = route(!isReceiver                ? index
                               : instruction.lambdaTarget ? closure
                                                          : receiver);
        (operandLeads(operand, &inputs->second[index]) ? onward : aside) |= bit;
      }
      if (!followed && instruction.destination &&
          placeLeads(*instruction.destination))
        onward |= route(receiver);
      // Whether the callee is given no place for the input but this body's own
      // locals.
      bool onlyLocalPlaces = followed && !instruction.lambdaTarget;
      for (std::size_t index = 0; index < count && query.how.direct; ++index) {
        const auto &operand = index == instruction.operands.size()
                                  ? *instruction.receiver
                                  : instruction.operands[index];
        const auto &facts = inputs->second[index];
        const auto &type = referent(operand.type);
        const bool pointer = type.kind == SemanticType::RawPointer;
        if ((!pointer && !facts.reference) ||
            !mirTypeMayCarryTextOrReference(program, type) ||
            (operand.type.kind == SemanticType::Reference &&
             operand.type.referenceAccess == AccessMode::ReadOnly))
          continue;
        onlyLocalPlaces =
            onlyLocalPlaces && !pointer && facts.storage &&
            std::none_of(facts.storage->begin(), facts.storage->end(),
                         [&](const auto &root) {
                           return root == mirCallerReach ||
                                  mirCallerStorage(body, root);
                         });
      }
      std::optional<std::set<MirValueId>> prepared;
      for (std::size_t index = 0; index < count; ++index) {
        const bool isReceiver = index == instruction.operands.size();
        const auto &operand =
            isReceiver ? *instruction.receiver : instruction.operands[index];
        const auto &facts = inputs->second[index];
        std::vector<MirCarrierRoot> roots;
        if (facts.reference) {
          if (facts.storage)
            roots = *facts.storage;
          else if (const auto root = mirOperandRoot(body, operand))
            roots.push_back(*root);
        }
        bool held = false;
        if (facts.held) {
          held = holds(facts.held, instruction.id);
        } else if (const auto supplied = suppliedHolds(roots)) {
          held = *supplied;
        } else {
          held = usedBefore(instruction.id);
          if (held && operand.kind == MirOperandKind::Value) {
            if (!prepared)
              prepared = preparedBeforeUse(block, instruction, *exposed);
            held = !prepared->contains(operand.value);
          }
        }
        if (!followed) {
          if (held && onward)
            return true;
          if (held && aside)
            stashes.insert(instruction.id);
          continue;
        }
        if (query.how.direct && onlyLocalPlaces)
          continue;
        // A callee lent the input reads what it holds.
        const bool passes =
            std::any_of(roots.begin(), roots.end(), isInput) ||
            (facts.access &&
             std::any_of(facts.access->begin(), facts.access->end(),
                         [&](MirLoanId id) { return borrows.contains(id); })) ||
            (operand.place && reaches(body, operand.place, input));
        if (!held && !passes)
          continue;
        How how{query.how.lent || facts.reference, query.how.direct, onward};
        const auto source = isReceiver ? receiver : index;
        if (onward && callKeeps(instruction, source, how))
          return true;
        how.routes = aside & ~route(source);
        if (how.routes && callKeeps(instruction, source, how))
          stashes.insert(instruction.id);
      }
    }
  // What another input was given to hold can still be passed on from there.
  if (!stashes.empty())
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || stashes.contains(instruction.id) ||
            (instruction.kind != MirInstructionKind::Load &&
             instruction.kind != MirInstructionKind::Call &&
             instruction.kind != MirInstructionKind::Construct))
          continue;
        const auto reads = [&](const MirOperand &operand) {
          const auto root = mirOperandRoot(body, operand);
          return root && !isInput(*root) && !rootLeads(*root) &&
                 (textType(operand.type) || leads(operand.type));
        };
        if (std::any_of(instruction.operands.begin(),
                        instruction.operands.end(), reads) ||
            (instruction.receiver && reads(*instruction.receiver)))
          return true;
      }
  return false;
}

} // namespace lang::mir_detail
