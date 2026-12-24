#include "mir_kept_inputs.h"

#include "mir_text_contracts.h"
#include "mir_verification_queries.h"
#include "mir_verification_support.h"

#include <algorithm>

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
              return type.kind == SemanticType::Reference &&
                     type.referenceAccess == AccessMode::Mutable &&
                     mirTypeMayCarryTextOrReference(program, type);
            });
      const auto retained = analysis.retainingStores(query.callee);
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
    if (program.packageConstructor(query.callee))
      return false;
    const auto *constructor = program.findConstructorInstance(query.callee);
    if (!constructor ||
        constructor->definitionKind != MirDefinitionKind::Source)
      return true;
    callee = {&constructor->body, &constructor->parameterTypes,
              &constructor->parameterBindings};
  } else if (query.kind == MirBodyKind::Destructor) {
    // A package supplies only destructors that write nothing but the object.
    if (program.packageDestructor(query.callee))
      return false;
    const auto *destructor = program.findDestructorInstance(query.callee);
    if (!destructor || destructor->definitionKind != MirDefinitionKind::Source)
      return true;
    static const std::vector<SemanticType> noTypes;
    static const std::vector<HirBindingId> noBindings;
    callee = {&destructor->body, &noTypes, &noBindings};
  } else {
    const auto *lambda = program.findLambda(query.callee);
    if (!lambda)
      return true;
    callee = {&lambda->body, &lambda->parameterTypes,
              &lambda->parameterBindings};
  }
  if (query.input != receiver && query.input != closure &&
      query.input >= callee.types->size())
    return true;
  return std::nullopt;
}

bool KeptInputs::callKeeps(const MirInstruction &call, std::size_t input,
                           How how, std::set<Query> &visited) {
  if (call.kind == MirInstructionKind::Construct)
    return !call.constructorTarget ||
           keeps(
               {MirBodyKind::Constructor, *call.constructorTarget, input, how},
               visited);
  if (call.lambdaTarget)
    return keeps({MirBodyKind::Lambda, *call.lambdaTarget,
                  input == receiver ? closure : input, how},
                 visited);
  const auto *target = call.functionTarget
                           ? program.findFunctionInstance(*call.functionTarget)
                           : nullptr;
  if (!target)
    return true;
  if (call.dispatch != CallDispatch::Virtual)
    return keeps({MirBodyKind::Function, target->id, input, how}, visited);
  // Any override may run. One may keep what the named method declares.
  const std::size_t source = input == receiver ? 0 : input + 1;
  if (std::any_of(target->declaredStores.begin(), target->declaredStores.end(),
                  [&](const DeclaredStore &store) {
                    return store.permitted && store.source == source;
                  }))
    return true;
  const auto &methods = overrides(*target);
  return std::any_of(methods.begin(), methods.end(), [&](const auto *method) {
    return (method->definitionKind == MirDefinitionKind::Source ||
            program.checkedPackageDefinition(method->id)) &&
           keeps({MirBodyKind::Function, method->id, input, how}, visited);
  });
}

// Cleanup hands an object to its destructors only. Anything else with no
// known operand may keep what it reads.
bool KeptInputs::cleanupKeeps(const MirBody &body,
                              const MirInstruction &instruction, How how,
                              std::set<Query> &visited) {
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
  return std::any_of(recipes.begin(), recipes.end(), [&](const auto *recipe) {
    const auto destructors = analysis.cleanupDestructors(*recipe);
    return !destructors ||
           std::any_of(destructors->begin(), destructors->end(), [&](auto id) {
             return keeps({MirBodyKind::Destructor, id, receiver, how},
                          visited);
           });
  });
}

bool KeptInputs::ask(const Query &query) {
  if (const auto found = answers.find(query); found != answers.end())
    return found->second;
  std::set<Query> visited;
  const bool kept = keeps(query, visited);
  answers.emplace(query, kept);
  // If none is kept here, none of the inputs asked about on the way is.
  if (!kept)
    for (const auto &other : visited)
      answers.emplace(other, false);
  return kept;
}

bool KeptInputs::functionKeeps(HirFunctionInstanceId function,
                               std::size_t input, bool direct) {
  const auto *target = program.findFunctionInstance(function);
  const bool lent =
      target && (input == receiver || (input < target->parameterTypes.size() &&
                                       target->parameterTypes[input].kind ==
                                           SemanticType::Reference));
  return ask({MirBodyKind::Function, function, input, {lent, direct}});
}

bool KeptInputs::calleeKeeps(const MirInstruction &call, std::size_t input) {
  const How how{.lent =
                    input == receiver || input == closure ||
                    (input < call.operands.size() &&
                     call.operands[input].type.kind == SemanticType::Reference),
                .direct = input == receiver};
  if (call.kind == MirInstructionKind::Call && !call.lambdaTarget &&
      call.functionTarget && call.dispatch == CallDispatch::Static)
    return ask({MirBodyKind::Function, *call.functionTarget, input, how});
  std::set<Query> visited;
  return callKeeps(call, input, how, visited);
}

// Whether a body may keep an input somewhere its caller cannot see: only where
// one of its own unknown-effect instructions reads what that input brought in
// (or unknown contents). A callee is followed; an opaque call that never sees
// the input keeps none.
bool KeptInputs::keeps(const Query &query, std::set<Query> &visited) {
  if (const auto found = answers.find(query); found != answers.end())
    return found->second;
  if (!visited.insert(query).second)
    return false; // A recursive path adds no store of its own.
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
      return root.kind == MirPlaceRootKind::This;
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
  // A lambda has no store summary, so a store it is known to make counts too.
  // Its captures are one input here, but each is storage of its own.
  if (query.kind == MirBodyKind::Lambda && !flow.effectsComplete)
    for (const auto &[site, writes] : flow.storeInputsByTarget)
      for (const auto &[root, held] : writes)
        if (held && (query.input == closure || !isInput(root)) &&
            (root == mirCallerReach || mirCallerStorage(body, root)) &&
            std::any_of(held->begin(), held->end(), isEntry))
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
        if ((supplied ? *supplied : holds(read->second, instruction.id)) &&
            cleanupKeeps(body, instruction, query.how, visited))
          return true;
        continue;
      }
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
          if (held)
            return true;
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
        if ((held || passes) &&
            callKeeps(instruction, isReceiver ? receiver : index,
                      {query.how.lent || facts.reference, query.how.direct},
                      visited))
          return true;
      }
    }
  return false;
}

} // namespace lang::mir_detail
