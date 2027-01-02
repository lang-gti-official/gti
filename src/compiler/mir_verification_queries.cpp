#include "mir_verification_queries.h"
#include "gti/mir_dominance.h"
#include "gti/mir_effects.h"
#include "mir_body_answers.h"
#include "mir_carrier_flow.h"
#include "mir_verification_support.h"
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <climits>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace lang::mir_detail {

std::optional<std::size_t>
copiedReferenceParameter(const MirFunctionInstance &function) {
  if (function.definitionKind != MirDefinitionKind::Source ||
      function.returnType.kind == SemanticType::Reference ||
      function.parameterBindings.size() != function.parameterTypes.size())
    return std::nullopt;
  const auto &body = function.body;
  std::optional<std::size_t> parameter;
  for (const auto &block : body.blocks) {
    if (!block.reachable || block.terminator.kind != MirTerminatorKind::Return)
      continue;
    const auto &returned = block.terminator.value;
    if (!returned || returned->kind != MirOperandKind::Value ||
        returned->type != function.returnType)
      return std::nullopt;
    const auto *load = definitionFor(body, returned->value);
    if (!load || load->kind != MirInstructionKind::Load ||
        !load->info.traits.copyable || load->info.type != function.returnType ||
        load->operands.size() != 1 ||
        load->operands.front().kind != MirOperandKind::Copy)
      return std::nullopt;
    const auto *source = body.findPlace(load->operands.front().place);
    if (!source || source->root != MirPlaceRootKind::Binding ||
        source->type != function.returnType ||
        source->projections.size() != 1 ||
        source->projections.front().kind != MirProjectionKind::Dereference)
      return std::nullopt;
    const auto formal =
        std::find(function.parameterBindings.begin(),
                  function.parameterBindings.end(), source->binding);
    if (formal == function.parameterBindings.end())
      return std::nullopt;
    const auto index =
        static_cast<std::size_t>(formal - function.parameterBindings.begin());
    const auto &type = function.parameterTypes[index];
    if (type.kind != SemanticType::Reference ||
        type.referenceAccess != AccessMode::ReadOnly ||
        type.arguments.size() != 1 ||
        type.arguments.front() != function.returnType ||
        (parameter && *parameter != index))
      return std::nullopt;
    parameter = index;
  }
  if (!parameter)
    return std::nullopt;
  // Most source functions are not copy helpers. Reject their return shapes
  // before paying for a dataflow analysis at each candidate call site.
  const auto flow = deriveMirCarrierFlow(body);
  for (const auto &block : body.blocks) {
    if (!block.reachable || block.terminator.kind != MirTerminatorKind::Return)
      continue;
    // Do not infer forwarding from matching types alone. Actual returned
    // dependencies must be the formal's abstract contents, never its physical
    // Parameter loan or dependencies acquired by a write inside this body.
    const auto facts = flow.returned.find(block.id);
    if (facts == flow.returned.end() || !facts->second ||
        facts->second->empty())
      return std::nullopt;
    for (const auto id : *facts->second) {
      const auto *loan = body.findLoan(id);
      const auto *origin = loan ? body.findPlace(loan->source) : nullptr;
      if (!loan || loan->kind != MirLoanKind::Stored || !loan->entry ||
          loan->access != AccessMode::ReadOnly || loan->parent ||
          loan->storedDependency || loan->lifecycleBound || loan->escapes ||
          loan->twoPhase || !loan->additionalDependencies.empty() || !origin ||
          origin->root != MirPlaceRootKind::Binding ||
          origin->binding != function.parameterBindings[*parameter] ||
          !origin->projections.empty() ||
          origin->type != function.parameterTypes[*parameter])
        return std::nullopt;
    }
  }
  return parameter;
}

bool callerOwnedTextContents(const MirBody &body, const MirLoan &loan) {
  if (loan.kind != MirLoanKind::Stored || loan.access != AccessMode::ReadOnly ||
      loan.entry || loan.escapes || loan.parent || loan.storedDependency ||
      loan.lifecycleBound || loan.twoPhase || loan.storedField ||
      !loan.conditions.empty() || !loan.additionalDependencies.empty())
    return false;
  const auto *source = body.findPlace(loan.source);
  if (!source || source->root != MirPlaceRootKind::Binding ||
      !source->initiallyAvailable || !source->projections.empty() ||
      (source->type.kind != SemanticType::StringView &&
       source->type.kind != SemanticType::CString))
    return false;
  return std::any_of(
      body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
        return entry.kind == MirLoanKind::Stored && entry.entry &&
               entry.source == source->id &&
               entry.access == AccessMode::ReadOnly && !entry.parent &&
               !entry.storedDependency && !entry.escapes &&
               !entry.lifecycleBound && !entry.twoPhase &&
               entry.conditions.empty() &&
               entry.additionalDependencies.empty() &&
               std::find(entry.carriers.begin(), entry.carriers.end(),
                         source->binding) != entry.carriers.end();
      });
}

bool entryDesignatedReferent(const MirBody &body, MirPlaceId id) {
  const auto *source = body.findPlace(id);
  if (!source || source->root != MirPlaceRootKind::Binding || source->capture ||
      source->projections.size() < 2 ||
      source->projections.back().kind != MirProjectionKind::Dereference)
    return false;
  // One lane of a by-value pack formal is a formal of its own.
  const std::size_t lane =
      source->projections.front().kind == MirProjectionKind::PackElement ? 1
                                                                         : 0;
  std::vector<SymbolId> path;
  for (std::size_t index = lane; index + 1 < source->projections.size();
       ++index) {
    if (source->projections[index].kind != MirProjectionKind::Field)
      return false;
    path.push_back(source->projections[index].field);
  }
  if (path.empty())
    return false;
  // The formal itself: initially available, by value, and never assigned,
  // so the path names the same reference for the whole body.
  const auto formal = [&](MirPlaceId candidate) {
    const auto *place = body.findPlace(candidate);
    return place && place->root == MirPlaceRootKind::Binding &&
           place->binding == source->binding && !place->capture &&
           place->projections.size() == lane &&
           (lane == 0 || (place->projections.front().kind ==
                              MirProjectionKind::PackElement &&
                          place->projections.front().constantIndex ==
                              source->projections.front().constantIndex)) &&
           place->type.kind != SemanticType::Reference &&
           std::any_of(body.places.begin(), body.places.end(),
                       [&](const MirPlace &whole) {
                         return whole.root == MirPlaceRootKind::Binding &&
                                whole.binding == source->binding &&
                                !whole.capture && whole.projections.empty() &&
                                whole.initiallyAvailable &&
                                whole.access == AccessMode::ReadOnly &&
                                whole.type.kind != SemanticType::Reference;
                       });
  };
  return std::any_of(
      body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
        if (entry.kind != MirLoanKind::Stored || !entry.entry || entry.parent ||
            entry.storedDependency || entry.escapes ||
            !entry.conditions.empty() || !formal(entry.source) ||
            std::find(entry.carriers.begin(), entry.carriers.end(),
                      source->binding) == entry.carriers.end())
          return false;
        return entry.designatedFields == path ||
               std::any_of(entry.additionalDependencies.begin(),
                           entry.additionalDependencies.end(),
                           [&](const MirLoanDependency &part) {
                             return part.source == entry.source &&
                                    !part.parent && part.conditions.empty() &&
                                    part.designatedFields == path;
                           });
      });
}

bool callerOwnedSharedContents(const MirBody &body, const MirLoan &loan) {
  if (loan.kind != MirLoanKind::Stored || loan.access != AccessMode::ReadOnly ||
      loan.entry || loan.escapes || loan.parent || loan.storedDependency ||
      loan.lifecycleBound || loan.twoPhase || loan.storedField ||
      !loan.conditions.empty() || !loan.additionalDependencies.empty())
    return false;
  const auto *source = body.findPlace(loan.source);
  if (!source || source->root != MirPlaceRootKind::Binding ||
      !source->initiallyAvailable || !source->projections.empty() ||
      source->type.kind != SemanticType::Reference ||
      source->type.referenceAccess != AccessMode::ReadOnly ||
      source->type.arguments.size() != 1)
    return false;
  return std::any_of(
      body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
        return entry.kind == MirLoanKind::Parameter && entry.entry &&
               entry.source == source->id &&
               entry.access == AccessMode::ReadOnly && !entry.parent &&
               !entry.storedDependency && !entry.escapes &&
               std::find(entry.carriers.begin(), entry.carriers.end(),
                         source->binding) != entry.carriers.end();
      });
}

std::vector<MirLoanId> temporaryHeldGroups(const MirBody &body,
                                           const MirPlace &place) {
  if ((place.root != MirPlaceRootKind::Value &&
       place.root != MirPlaceRootKind::Temporary) ||
      place.traits.containsBorrowedState)
    return {};
  const MirDropObligation *drop = nullptr;
  for (const auto &candidate : body.dropObligations) {
    if (candidate.place != place.id ||
        (candidate.kind != MirDropObligationKind::Value &&
         candidate.kind != MirDropObligationKind::PreparedParameter))
      continue;
    if (drop != nullptr)
      return {};
    drop = &candidate;
  }
  if (drop == nullptr)
    return {};
  // A conditional initializes its temporary once in each completing arm.
  const auto stores = [&](const MirPlace &temporary) {
    std::vector<const MirInstruction *> result;
    if (temporary.root == MirPlaceRootKind::Temporary &&
        temporary.projections.empty())
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions)
          if (instruction.kind == MirInstructionKind::Initialize &&
              instruction.destination == temporary.id)
            result.push_back(&instruction);
    return result;
  };
  std::vector<const MirInstruction *> pending = stores(place);
  if (drop->kind == MirDropObligationKind::PreparedParameter) {
    // An argument evaluated before a later one that can fail.
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions)
        if (instruction.kind == MirInstructionKind::CallInput &&
            instruction.preparedParameterDrop == drop->id)
          pending.push_back(&instruction);
  } else if (const auto materialization = findMirTemporaryMaterialization(
                 body, place, place.sourceValue);
             materialization && drop->value == place.sourceValue &&
             materialization.producer->info.type == place.type) {
    pending.push_back(materialization.producer);
  }
  std::vector<MirLoanId> held;
  std::unordered_set<const MirInstruction *> seen;
  while (!pending.empty()) {
    const MirInstruction *producer = pending.back();
    pending.pop_back();
    if (producer == nullptr || !seen.insert(producer).second)
      continue;
    if (producer->kind == MirInstructionKind::CallInput) {
      if (producer->callInputKind == HirCallInputKind::MoveValue &&
          producer->operands.size() == 1 &&
          producer->operands.front().value != 0)
        pending.push_back(
            definitionFor(body, producer->operands.front().value));
      continue;
    }
    if (producer->kind == MirInstructionKind::Initialize ||
        producer->kind == MirInstructionKind::Move) {
      for (const MirOperand &operand : producer->operands) {
        if (operand.value != 0)
          pending.push_back(definitionFor(body, operand.value));
        else if (const MirPlace *source = body.findPlace(operand.place))
          for (const MirInstruction *store : stores(*source))
            pending.push_back(store);
      }
      continue;
    }
    if (producer->kind != MirInstructionKind::Call &&
        producer->kind != MirInstructionKind::Construct)
      continue;
    if (producer->loan) {
      const MirLoan *loan = body.findLoan(*producer->loan);
      if (loan != nullptr && loan->kind == MirLoanKind::Stored &&
          !loan->entry && !loan->escapes && loan->carriers.empty() &&
          loan->producedBy == producer->hirValue &&
          std::find(held.begin(), held.end(), loan->id) == held.end())
        held.push_back(loan->id);
      continue;
    }
    if (producer->kind == MirInstructionKind::Construct)
      for (const MirOperand &operand : producer->operands)
        if (operand.value != 0)
          pending.push_back(definitionFor(body, operand.value));
  }
  return held;
}

static bool throughRawPointer(const MirPlace &place) {
  return std::any_of(place.projections.begin(), place.projections.end(),
                     [](const MirPlaceProjection &projection) {
                       return projection.kind ==
                              MirProjectionKind::RawDereference;
                     });
}

// Whether `place` is, or lies in, storage the caller owns: the receiver, the
// referent of a reference formal that grants `access`, or what an immutable
// by-value carrier formal's entry group designates. Raw pointers prove no
// owner. A consuming receiver ends with the call, which the opaque-return
// proof checks.
static bool callerOwnedReferent(const MirBody &body, MirPlaceId id,
                                AccessMode access) {
  if (access == AccessMode::ReadOnly && entryDesignatedReferent(body, id))
    return true;
  const auto *source = body.findPlace(id);
  if (!source || source->capture || throughRawPointer(*source))
    return false;
  if (source->root == MirPlaceRootKind::This)
    return true;
  if (source->root != MirPlaceRootKind::Binding)
    return false;
  return std::any_of(
      body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
        const auto *formal = body.findPlace(entry.source);
        return entry.kind == MirLoanKind::Parameter && entry.entry && formal &&
               formal->root == MirPlaceRootKind::Binding && !formal->capture &&
               formal->binding == source->binding &&
               formal->initiallyAvailable &&
               formal->type.kind == SemanticType::Reference &&
               formal->type.arguments.size() == 1 &&
               formal->type.referenceAccess == entry.access &&
               formal->projections.size() <= source->projections.size() &&
               std::equal(formal->projections.begin(),
                          formal->projections.end(),
                          source->projections.begin()) &&
               (entry.access == AccessMode::Mutable ||
                access == AccessMode::ReadOnly) &&
               !entry.parent && !entry.storedDependency && !entry.escapes &&
               std::find(entry.carriers.begin(), entry.carriers.end(),
                         source->binding) != entry.carriers.end();
      });
}

// RFC 0003 M6: a retired local Stored capability whose every path, primary
// and additional, names caller-owned storage at that path's own access, or
// was reborrowed from a capability of which the same holds. Only a function
// states and proves such a result's suppliers; a lambda's callers would not
// know them.
bool callerOwnedOpaqueContents(const MirBody &body, const MirLoan &loan) {
  if (body.kind != MirBodyKind::Function || loan.kind != MirLoanKind::Stored ||
      loan.entry || loan.escapes || loan.storedDependency ||
      loan.lifecycleBound || loan.twoPhase || loan.storedField ||
      !loan.conditions.empty())
    return false;
  std::unordered_map<MirLoanId, bool> lenders;
  std::function<bool(const MirLoan &)> owned;
  // What a body-local borrow lent, at an access that borrow grants.
  const auto lentBy = [&](MirLoanId id, AccessMode access) {
    const MirLoan *lender = id != 0 ? body.findLoan(id) : nullptr;
    if (lender == nullptr || (lender->access != AccessMode::Mutable &&
                              access != AccessMode::ReadOnly))
      return false;
    if (const auto [known, fresh] = lenders.emplace(id, false); !fresh)
      return known->second;
    const bool lends = !lender->entry && !lender->escapes &&
                       !lender->storedDependency &&
                       lender->conditions.empty() &&
                       (lender->kind == MirLoanKind::Local ||
                        lender->kind == MirLoanKind::CallResult) &&
                       owned(*lender);
    lenders[id] = lends;
    return lends;
  };
  const auto path = [&](MirPlaceId id, AccessMode access, MirLoanId parent) {
    if (callerOwnedReferent(body, id, access) || lentBy(parent, access))
      return true;
    // A place in what an accessor returned, as `owner.box->field`.
    const MirPlace *source = body.findPlace(id);
    return source != nullptr && source->root == MirPlaceRootKind::Loan &&
           !source->capture && !throughRawPointer(*source) &&
           lentBy(source->loan, access);
  };
  owned = [&](const MirLoan &borrowed) {
    return path(borrowed.source, borrowed.access, borrowed.parent) &&
           std::all_of(borrowed.additionalDependencies.begin(),
                       borrowed.additionalDependencies.end(),
                       [&](const auto &part) {
                         return part.conditions.empty() &&
                                path(part.source, part.access, part.parent);
                       });
  };
  return owned(loan);
}

std::optional<std::vector<MirCarrierRoot>>
callerOwnedSharedSuppliers(const MirBody &body, const MirLoan &loan) {
  if (loan.kind != MirLoanKind::Stored || loan.access != AccessMode::ReadOnly ||
      loan.escapes || loan.parent || loan.storedDependency ||
      loan.lifecycleBound || loan.twoPhase || loan.storedField ||
      !loan.conditions.empty())
    return std::nullopt;
  std::vector<MirCarrierRoot> suppliers;
  const auto supplied = [&](MirPlaceId id) {
    const auto *source = body.findPlace(id);
    if (!source || source->capture || source->foreignStorage)
      return false;
    // The caller owns what a by-value formal's references reach. The formal's
    // own storage belongs to this body. A later group may name the entry
    // contents only if nothing can have replaced them.
    const auto carriedByValue = [&] {
      const auto &path = source->projections;
      if (source->root != MirPlaceRootKind::Binding ||
          !source->initiallyAvailable || (path.empty() && !loan.entry) ||
          (!path.empty() &&
           (path.size() < 2 ||
            path.back().kind != MirProjectionKind::Dereference ||
            !std::all_of(path.begin(), path.end() - 1,
                         [](const auto &projection) {
                           return projection.kind == MirProjectionKind::Field;
                         }))))
        return false;
      return std::any_of(
          body.places.begin(), body.places.end(), [&](const MirPlace &whole) {
            return whole.root == MirPlaceRootKind::Binding &&
                   whole.binding == source->binding && !whole.capture &&
                   whole.projections.empty() && whole.initiallyAvailable &&
                   whole.type.kind == SemanticType::Class &&
                   (loan.entry || whole.access == AccessMode::ReadOnly);
          });
    };
    if (carriedByValue()) {
      suppliers.push_back({MirPlaceRootKind::Binding, source->binding});
      return true;
    }
    if (loan.entry)
      return false;
    if (source->root == MirPlaceRootKind::This) {
      // Storage the receiver owns inline, never what its references reach.
      if (body.kind != MirBodyKind::Function ||
          !std::all_of(source->projections.begin(), source->projections.end(),
                       [](const auto &projection) {
                         return projection.kind == MirProjectionKind::Field;
                       }))
        return false;
      suppliers.push_back({MirPlaceRootKind::This, 0});
      return true;
    }
    const auto formal = mirReferentFormalPlace(body, id);
    if (!formal ||
        std::none_of(
            body.loans.begin(), body.loans.end(), [&](const MirLoan &entry) {
              const auto *whole = body.findPlace(entry.source);
              return entry.kind == MirLoanKind::Parameter && entry.entry &&
                     whole && whole->root == MirPlaceRootKind::Binding &&
                     whole->binding == *formal && whole->projections.empty() &&
                     entry.access == AccessMode::ReadOnly && !entry.parent &&
                     !entry.storedDependency && !entry.escapes &&
                     std::find(entry.carriers.begin(), entry.carriers.end(),
                               *formal) != entry.carriers.end();
            }))
      return false;
    suppliers.push_back({MirPlaceRootKind::Binding, *formal});
    return true;
  };
  if (!supplied(loan.source))
    return std::nullopt;
  for (const auto &dependency : loan.additionalDependencies)
    if (dependency.parent || dependency.access != AccessMode::ReadOnly ||
        !dependency.conditions.empty() ||
        // An entry group's further fields come from the same formal.
        (!(loan.entry && dependency.source == 0) &&
         !supplied(dependency.source)))
      return std::nullopt;
  return suppliers;
}

CallWrittenContents callWrittenContents(const MirBody &body,
                                        const MirCarrierFlow &flow) {
  CallWrittenContents written;
  // Every local whose storage a place may name, through any reference.
  std::set<MirPlaceId> visited;
  const auto write = [&](const auto &self, MirPlaceId id) -> void {
    const auto *place = body.findPlace(id);
    if (!place || !visited.insert(id).second)
      return;
    const auto through = [&](const MirLoan &loan) {
      self(self, loan.source);
      for (const auto &dependency : loan.additionalDependencies)
        self(self, dependency.source);
    };
    if (place->root == MirPlaceRootKind::Loan) {
      if (const auto *loan = body.findLoan(place->loan))
        through(*loan);
    } else if (place->root == MirPlaceRootKind::Binding && !place->capture) {
      written.locals.insert(place->binding);
      for (const auto &loan : body.loans)
        if (std::find(loan.carriers.begin(), loan.carriers.end(),
                      place->binding) != loan.carriers.end())
          through(loan);
    }
  };
  bool constructorWrites = false;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone ||
          instruction.kind == MirInstructionKind::Initialize ||
          instruction.kind == MirInstructionKind::Assign)
        continue;
      if (const auto stores = flow.storeInputsByTarget.find(instruction.id);
          stores != flow.storeInputsByTarget.end())
        for (const auto &[root, held] : stores->second) {
          if (root.kind == MirPlaceRootKind::Binding)
            written.locals.insert(root.identity);
          if (held)
            written.groups.insert(held->begin(), held->end());
        }
      // A constructor also writes contents that hold no borrow. One can
      // write only through an exclusive reference: an argument's own, or
      // one that an object passed by value holds, which makes it move-only.
      if (instruction.kind != MirInstructionKind::Construct)
        continue;
      for (std::size_t index = 0; index < instruction.operands.size();
           ++index) {
        const auto &type = index < instruction.parameterTypes.size()
                               ? instruction.parameterTypes[index]
                               : instruction.operands[index].type;
        const auto *value =
            instruction.operands[index].kind == MirOperandKind::Value
                ? body.findValue(instruction.operands[index].value)
                : nullptr;
        if (type.kind == SemanticType::Reference
                ? type.referenceAccess != AccessMode::Mutable
                : !value || value->info.traits.copyable ||
                      !value->info.traits.containsBorrowedState)
          continue;
        constructorWrites = true;
        const auto *input =
            definitionFor(body, value ? value->id : MirValueId{0});
        if (input && input->kind == MirInstructionKind::CallInput)
          for (const auto &operand : input->operands)
            write(write, operand.place);
      }
    }
  if (constructorWrites)
    for (const auto &loan : body.loans)
      if (loan.access == AccessMode::Mutable) {
        write(write, loan.source);
        for (const auto &dependency : loan.additionalDependencies)
          write(write, dependency.source);
      }
  // A copy of such a local holds what the local does.
  for (bool changed = !written.locals.empty(); changed;) {
    changed = false;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || !instruction.destination ||
            (instruction.kind != MirInstructionKind::Initialize &&
             instruction.kind != MirInstructionKind::Assign) ||
            instruction.operands.size() != 1)
          continue;
        const auto &operand = instruction.operands.front();
        const auto *read = operand.kind == MirOperandKind::Value
                               ? definitionFor(body, operand.value)
                               : nullptr;
        const auto *from = body.findPlace(read && read->operands.size() == 1
                                              ? read->operands.front().place
                                              : operand.place);
        const auto *to = body.findPlace(*instruction.destination);
        if (from && to && from->root == MirPlaceRootKind::Binding &&
            to->root == MirPlaceRootKind::Binding &&
            written.locals.contains(from->binding))
          changed |= written.locals.insert(to->binding).second;
      }
  }
  for (const auto &loan : body.loans)
    if (std::any_of(loan.carriers.begin(), loan.carriers.end(),
                    [&](auto id) { return written.locals.contains(id); }))
      written.groups.insert(loan.id);
  return written;
}

bool publishesWholeGroup(const MirLoan &published, const MirLoan &group) {
  return published.kind == MirLoanKind::Return && published.escapes &&
         !published.entry && group.kind == MirLoanKind::Stored &&
         !group.escapes && published.source == group.source &&
         published.access == group.access &&
         published.storedDependency == group.storedDependency &&
         published.conditions == group.conditions &&
         published.additionalDependencies == group.additionalDependencies;
}

// Explicit failure intrinsics snapshot any message into the owned failure
// record. They can trap and invoke the runtime, but cannot publish a borrowed
// input into caller storage. Keep the exact failure-site contract
// authoritative.
bool explicitFailure(const MirProgram &program,
                     const MirInstruction &instruction) {
  const auto terminal = intrinsicTerminalFailureOutcome(instruction.intrinsic);
  const auto conditional =
      intrinsicBooleanFailureOutcome(instruction.intrinsic);
  if (!terminal && !conditional)
    return false;
  const std::vector<SemanticType> parameters =
      instruction.intrinsic == IntrinsicKind::Panic
          ? std::vector<SemanticType>{SemanticType::StringView}
      : terminal ? std::vector<SemanticType>{}
                 : std::vector<SemanticType>{SemanticType::Bool};
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.functionTarget || instruction.constructorTarget ||
      instruction.bodyTarget || instruction.lambdaTarget ||
      instruction.callableInvocation || instruction.result ||
      instruction.receiver || instruction.destination ||
      instruction.rawMemoryAccess ||
      instruction.info.type != SemanticType::Void ||
      instruction.operands.size() != parameters.size() ||
      (!parameters.empty() &&
       instruction.operands.front().type != parameters.front()) ||
      instruction.parameterTypes != parameters ||
      instruction.neverReturns != terminal.has_value() ||
      instruction.tracksCaller !=
          (instruction.intrinsicCallContract
               ? instruction.intrinsicCallContract->tracksCaller()
               : intrinsicTracksCaller(instruction.intrinsic)) ||
      instruction.definedFailure.propagation != FailurePropagationKind::None ||
      instruction.localFailureSites.size() != 1 ||
      instruction.definedFailure.localOrigins.size() != 1 ||
      !instruction.lifecycle.empty() || !instruction.safetyDischarges.empty())
    return false;
  const auto *site =
      program.failureMetadata().findSite(instruction.localFailureSites.front());
  const auto expected = terminal ? *terminal : *conditional;
  return site &&
         site->outcomes == std::vector<DefinedFailureOutcome>{expected} &&
         instruction.definedFailure.localOrigins.front().outcomes ==
             site->outcomes;
}

// Re-establishes the declared process-allocator runtime contract from the
// declaration itself, so a forged classification cannot lend its precise
// effect summary to an unrelated native declaration.
bool exactProcessMemoryRuntimeFunction(const MirProgram &program,
                                       const MirFunctionInstance &function) {
  const auto operation = function.processMemoryOperation;
  if (operation == ProcessMemoryRuntimeOperation::None) {
    return true;
  }
  return operation < ProcessMemoryRuntimeOperation::Count && !function.owner &&
         !function.staticMember &&
         function.cThreadOperation == CThreadRuntimeOperation::None &&
         function.linkage == LanguageLinkage::C &&
         function.definitionKind == MirDefinitionKind::Declaration &&
         function.typeArguments.empty() && function.valueArguments.empty() &&
         !function.cArrayCountParameter && !function.requiresUnsafe &&
         !function.neverReturns && !function.tracksCaller &&
         !function.virtualMethod && !function.pureVirtual &&
         exactProcessMemoryRuntimeOperation(
             function.externalSymbol, function.returnType,
             function.parameterTypes) == operation &&
         processMemoryRuntimeSelectedForTarget(operation, program.target().os);
}

struct MirBodyReadScope::Index {
  const MirBody *body;
  std::vector<const MirValue *> sources;
  std::vector<std::pair<const MirBlock *, const MirInstruction *>> instructions;
  bool uniqueInstructions = true;
  explicit Index(const MirBody &value) : body(&value) {
    sources.reserve(value.values.size());
    for (const auto &item : value.values)
      sources.push_back(&item);
    std::stable_sort(sources.begin(), sources.end(), [](auto left, auto right) {
      return left->sourceValue < right->sourceValue;
    });
    instructions.reserve(value.instructionCount());
    for (const auto &block : value.blocks)
      for (const auto &item : block.instructions)
        instructions.emplace_back(&block, &item);
    std::sort(instructions.begin(), instructions.end(),
              [](auto left, auto right) {
                return left.second->id < right.second->id;
              });
    uniqueInstructions =
        std::adjacent_find(instructions.begin(), instructions.end(),
                           [](auto left, auto right) {
                             return left.second->id == right.second->id;
                           }) == instructions.end();
  }
};
thread_local const MirBodyReadScope::Index *MirBodyReadScope::current = nullptr;
MirBodyReadScope::MirBodyReadScope(const MirBody &body) : previous(current) {
  if (!current || current->body != &body) {
    owned = std::make_unique<Index>(body);
    current = owned.get();
  }
}
MirBodyReadScope::~MirBodyReadScope() { current = previous; }
std::optional<std::span<const MirValue *const>>
indexedSourceValues(const MirBody &body, HirValueId source) {
  const auto *index = MirBodyReadScope::current;
  if (!index || index->body != &body)
    return std::nullopt;
  const auto first =
      std::lower_bound(index->sources.begin(), index->sources.end(), source,
                       [](const MirValue *value, HirValueId id) {
                         return value->sourceValue < id;
                       });
  const auto last = std::upper_bound(first, index->sources.end(), source,
                                     [](HirValueId id, const MirValue *value) {
                                       return id < value->sourceValue;
                                     });
  return std::span<const MirValue *const>(first, last);
}
std::optional<const MirInstruction *> indexedInstruction(const MirBody &body,
                                                         const MirBlock &block,
                                                         MirInstructionId id) {
  const auto *index = MirBodyReadScope::current;
  if (!index || index->body != &body || !index->uniqueInstructions)
    return std::nullopt;
  const auto found =
      std::lower_bound(index->instructions.begin(), index->instructions.end(),
                       id, [](const auto &entry, MirInstructionId value) {
                         return entry.second->id < value;
                       });
  return found == index->instructions.end() || found->second->id != id ||
                 found->first != &block
             ? nullptr
             : found->second;
}

bool nullGuardedDestructor(const MirProgram &program,
                           const MirClassInstance &owner) {
  if (!owner.inactiveDropPointerField || !owner.requiresActiveDropState ||
      !owner.destructor || owner.kind == ClassKind::Union ||
      owner.kind == ClassKind::Interface || owner.polymorphic ||
      !owner.bases.empty() || !owner.structuralBases.empty() ||
      owner.cAbiRecord || owner.cOpaqueHandle || owner.unionLayout ||
      owner.compilerCapability != CompilerCapabilityTypeKind::None ||
      owner.declaredFields.empty())
    return false;
  bool found = false;
  for (const auto &field : owner.declaredFields) {
    if (field.type.kind != SemanticType::RawPointer ||
        field.requiresActiveCleanup)
      return false;
    if (field.symbol == *owner.inactiveDropPointerField) {
      if (found)
        return false;
      found = true;
    }
  }
  const auto *destructor = program.findDestructorInstance(*owner.destructor);
  if (!found || !destructor || destructor->owner != owner.id)
    return false;
  // The build that compiled an omitted destructor proved its null path.
  if (program.packageDestructor(destructor->id))
    return true;
  const auto &body = destructor->body;
  enum class Fact { Unknown, Null, False, True };
  std::unordered_map<MirValueId, Fact> values;
  const auto literal = [](const Literal &value) {
    if (std::holds_alternative<std::nullptr_t>(value))
      return Fact::Null;
    if (const auto *boolean = std::get_if<bool>(&value))
      return *boolean ? Fact::True : Fact::False;
    return Fact::Unknown;
  };
  const auto operand = [&](const MirOperand &input) {
    if (input.literal)
      return literal(*input.literal);
    const auto it = values.find(input.value);
    return it == values.end() ? Fact::Unknown : it->second;
  };
  // The null path must terminate without touching any other storage, running
  // user code, changing ownership or raising failure. Cycles and unknown
  // control fail closed; this is a proof of a path, not a second interpreter.
  std::unordered_set<MirBlockId> visited;
  auto next = body.entry;
  while (visited.insert(next).second) {
    const auto *block = body.findBlock(next);
    if (!block || !block->parameters.empty())
      return false;
    for (const auto &row : block->instructions) {
      if (row.tombstone)
        continue;
      if (!row.lifecycle.empty())
        return false;
      Fact result = Fact::Unknown;
      if (row.kind == MirInstructionKind::Lifecycle && !row.result &&
          row.operands.empty())
        continue;
      if (row.kind == MirInstructionKind::Load && row.operands.size() == 1) {
        const auto &input = row.operands.front();
        const auto *place = body.findPlace(input.place);
        if (input.kind != MirOperandKind::Copy || !place ||
            place->root != MirPlaceRootKind::This ||
            place->projections.size() != 1 ||
            place->projections.front().kind != MirProjectionKind::Field ||
            place->projections.front().field !=
                *owner.inactiveDropPointerField ||
            place->type.kind != SemanticType::RawPointer)
          return false;
        result = Fact::Null;
      } else if (row.kind == MirInstructionKind::Compute &&
                 row.operation == MirOperation::Literal && row.literal &&
                 row.operands.empty()) {
        result = literal(*row.literal);
      } else if (row.kind == MirInstructionKind::Compute &&
                 (row.operation == MirOperation::Equal ||
                  row.operation == MirOperation::NotEqual) &&
                 row.operands.size() == 2 &&
                 operand(row.operands[0]) == Fact::Null &&
                 operand(row.operands[1]) == Fact::Null) {
        result =
            row.operation == MirOperation::Equal ? Fact::True : Fact::False;
      } else if (row.kind == MirInstructionKind::Compute &&
                 row.operation == MirOperation::Identity &&
                 row.operands.size() == 1) {
        result = operand(row.operands.front());
      } else {
        return false;
      }
      if (!row.result)
        return false;
      values[*row.result] = result;
    }
    const auto &term = block->terminator;
    if (!term.targetArguments.empty() || !term.elseArguments.empty() ||
        !term.successLifecycle.empty())
      return false;
    if (term.kind == MirTerminatorKind::Return)
      return !term.value && !term.returnLoan;
    if (term.kind == MirTerminatorKind::Goto) {
      next = term.target;
    } else if (term.kind == MirTerminatorKind::Branch && term.value) {
      const auto fact = operand(*term.value);
      if (fact != Fact::True && fact != Fact::False)
        return false;
      next = fact == Fact::True ? term.target : term.elseTarget;
    } else {
      return false;
    }
  }
  return false;
}

std::optional<MirSelectedReferenceHandoff>
selectedReferenceHandoff(const MirBody &body, const MirLoan &selected) {
  if (!selected.referenceSelection || selected.entry || selected.escapes ||
      selected.kind != MirLoanKind::Local)
    return std::nullopt;
  const auto &selection = *selected.referenceSelection;
  const auto *value = body.findValue(selection.value);
  const auto *block = value ? body.findBlock(value->definitionBlock) : nullptr;
  const auto *group = body.findLoan(selection.transferredFrom);
  const auto *carrier = body.findPlace(selection.carrier);
  if (!block || !group || group->kind != MirLoanKind::Stored ||
      group->escapes || !carrier ||
      carrier->root != MirPlaceRootKind::Binding ||
      !carrier->projections.empty() ||
      carrier->type.kind != SemanticType::Enum ||
      std::find(group->carriers.begin(), group->carriers.end(),
                carrier->binding) == group->carriers.end())
    return std::nullopt;
  MirSelectedReferenceHandoff result{
      .block = block->id, .carrier = carrier->id, .group = group->id};
  std::vector<const MirInstruction *> extracts;
  std::vector<const MirLoan *> successors;
  std::size_t position = 0;
  const auto next = [&]() -> const MirInstruction * {
    while (position < block->instructions.size() &&
           block->instructions[position].tombstone)
      ++position;
    return position == block->instructions.size()
               ? nullptr
               : &block->instructions[position];
  };
  while (const auto *instruction = next()) {
    if (instruction->kind != MirInstructionKind::Compute ||
        instruction->operation != MirOperation::PayloadExtract)
      break;
    if (!instruction->result || !instruction->enumOwner ||
        !instruction->enumVariant || !instruction->payloadIndex ||
        *instruction->payloadIndex != extracts.size() ||
        !instruction->payloadExtractionKind ||
        !isConsumingPayloadExtraction(*instruction->payloadExtractionKind) ||
        instruction->operands.size() != 1 ||
        instruction->operands.front().kind != MirOperandKind::Move ||
        instruction->operands.front().place != carrier->id ||
        instruction->operands.front().type != carrier->type ||
        (!extracts.empty() &&
         (instruction->enumOwner != extracts.front()->enumOwner ||
          instruction->enumVariant != extracts.front()->enumVariant)))
      return std::nullopt;
    const MirLoan *successor = nullptr;
    if (*instruction->payloadExtractionKind ==
        PayloadExtractionKind::TransferReference) {
      for (const auto &candidate : body.loans) {
        if (!candidate.referenceSelection ||
            candidate.referenceSelection->value != *instruction->result ||
            candidate.producedBy != instruction->hirValue)
          continue;
        if (successor || candidate.entry || candidate.escapes ||
            candidate.kind != MirLoanKind::Local ||
            candidate.referenceSelection->carrier != carrier->id ||
            candidate.referenceSelection->transferredFrom != group->id ||
            candidate.carriers.size() != 1)
          return std::nullopt;
        successor = &candidate;
      }
      if (!successor)
        return std::nullopt;
      result.successors.push_back(successor->id);
    }
    extracts.push_back(instruction);
    successors.push_back(successor);
    ++position;
  }
  if (extracts.empty() ||
      std::find(result.successors.begin(), result.successors.end(),
                selected.id) == result.successors.end())
    return std::nullopt;
  const auto *retire = next();
  if (!retire || retire->kind != MirInstructionKind::EndBorrow ||
      retire->loan != group->id)
    return std::nullopt;
  result.retirement = retire->id;
  ++position;
  for (std::size_t field = 0; field < extracts.size(); ++field) {
    const auto *successor = successors[field];
    const auto *publication = next();
    if (successor) {
      const auto *address = publication && publication->operands.size() == 1
                                ? body.findPlace(publication->operands[0].place)
                                : nullptr;
      if (!publication || publication->kind != MirInstructionKind::Borrow ||
          publication->loan != successor->id || !address ||
          address->root != MirPlaceRootKind::Value ||
          address->value != *extracts[field]->result ||
          !address->projections.empty())
        return std::nullopt;
      ++position;
      publication = next();
    }
    const auto *destination = publication && publication->destination
                                  ? body.findPlace(*publication->destination)
                                  : nullptr;
    if (!publication || publication->kind != MirInstructionKind::Initialize ||
        !destination || destination->root != MirPlaceRootKind::Binding ||
        !destination->projections.empty() || destination->id == carrier->id ||
        publication->operands.size() != 1)
      return std::nullopt;
    const auto &input = publication->operands.front();
    if (successor ? (input.kind != MirOperandKind::Loan ||
                     input.loan != successor->id ||
                     destination->binding != successor->carriers.front())
                  : (input.kind != MirOperandKind::Value ||
                     input.value != *extracts[field]->result))
      return std::nullopt;
    ++position;
  }
  result.endPosition = position;
  // An arm entry is not established by a tag assertion attached to an extract:
  // require its unique executable switch edge over this physical carrier.
  std::size_t incoming = 0;
  for (const auto &predecessor : body.blocks) {
    const auto targets = terminatorSuccessors(predecessor.terminator);
    if (std::find(targets.begin(), targets.end(), block->id) == targets.end())
      continue;
    const auto &terminator = predecessor.terminator;
    if (++incoming != 1 || terminator.kind != MirTerminatorKind::Switch ||
        !terminator.value ||
        terminator.value->kind != MirOperandKind::BorrowRead ||
        terminator.value->place != carrier->id ||
        terminator.target == block->id)
      return std::nullopt;
    std::size_t matching = 0;
    for (const auto &target : terminator.switchTargets)
      if (target.target == block->id) {
        if (++matching != 1 || !target.value ||
            target.value->enumOwner != extracts.front()->enumOwner ||
            target.value->value.negative ||
            target.value->value.magnitude != *extracts.front()->enumVariant)
          return std::nullopt;
      }
    if (matching != 1)
      return std::nullopt;
  }
  return incoming == 1 && block->id != body.entry
             ? std::optional{std::move(result)}
             : std::nullopt;
}

const MirInstruction *
referenceInitializerCall(const MirProgram &program,
                         const MirConstructorInstance &constructor,
                         const MirConstructorInitializer &initializer) {
  if (!initializer.storesReference || initializer.field == 0 ||
      initializer.arguments.size() != 1 ||
      initializer.targetType.kind != SemanticType::Reference ||
      initializer.targetType.arguments.size() != 1)
    return nullptr;
  const auto &body = constructor.body;
  const MirInstruction *call = nullptr;
  const MirInstruction *publication = nullptr;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.hirValue != initializer.arguments.front())
        continue;
      if (instruction.kind == MirInstructionKind::Call) {
        if (call)
          return nullptr;
        call = &instruction;
      }
      const auto *loan =
          instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
      if (instruction.kind == MirInstructionKind::Borrow && loan &&
          loan->kind == MirLoanKind::Stored &&
          loan->storedField == initializer.field) {
        if (publication)
          return nullptr;
        publication = &instruction;
      }
    }
  if (!call || !publication || !call->functionTarget || !call->result ||
      !call->loan || call->receiver || call->operands.size() != 1 ||
      call->parameterTypes.size() != 1 ||
      call->parameterTypes.front().kind != SemanticType::Reference ||
      call->borrowOrigin != BorrowOriginKind::Argument ||
      call->borrowArgument != 0 || !call->borrowArguments.empty() ||
      !call->borrowFields.empty() ||
      call->info.type != initializer.targetType.arguments.front() ||
      call->info.category != ValueCategory::Place ||
      call->borrowAccess != initializer.targetType.referenceAccess ||
      publication->operands.size() != 1 ||
      publication->operands.front().kind != MirOperandKind::Loan ||
      publication->operands.front().loan != *call->loan ||
      publication->operands.front().type != call->info.type ||
      publication->info.type != call->info.type)
    return nullptr;
  const auto *target = program.findFunctionInstance(*call->functionTarget);
  const auto *result = body.findLoan(*call->loan);
  const auto *stored = body.findLoan(*publication->loan);
  const auto origin = borrowSourceForOperand(body, call->operands.front());
  if (!target || target->returnType != initializer.targetType ||
      target->parameterTypes != call->parameterTypes || target->owner ||
      target->returnBorrowOrigin != BorrowOriginKind::Argument ||
      target->returnBorrowParameter != 0 ||
      target->returnBorrowAccess != call->borrowAccess ||
      !target->returnBorrowParameters.empty() ||
      !target->returnBorrowFields.empty() || !result || !stored || !origin ||
      result->kind != MirLoanKind::CallResult || result->entry ||
      result->escapes || result->producedBy != call->hirValue ||
      result->source != *origin || result->access != call->borrowAccess ||
      !stored->escapes || stored->entry || stored->parent != 0 ||
      stored->source != result->source || stored->access != result->access ||
      stored->storedDependency != result->storedDependency ||
      stored->producedBy != call->hirValue ||
      stored->additionalDependencies != result->additionalDependencies)
    return nullptr;
  return call;
}

std::optional<MirStoredFieldAlias>
byValueFormalStoredFieldAlias(const MirBody &body, const MirLoan &alias) {
  const MirLoan *local = &alias;
  const MirLoan *parent = nullptr;
  for (std::size_t remaining = body.loans.size(); remaining != 0; --remaining) {
    if (local->kind != MirLoanKind::Local || local->entry || local->escapes ||
        local->twoPhase || local->referenceSelection ||
        local->producedBy == 0 || !local->additionalDependencies.empty() ||
        !local->designatedFields.empty() || !local->conditions.empty())
      return std::nullopt;
    parent = body.findLoan(local->parent);
    if (parent == nullptr || parent->kind != MirLoanKind::Local)
      break;
    const MirPlace *child = body.findPlace(local->source);
    const MirPlace *source = body.findPlace(parent->source);
    if (child == nullptr || source == nullptr || child->type != source->type ||
        (child->id != source->id &&
         (child->root != MirPlaceRootKind::Loan || child->loan != parent->id ||
          !child->projections.empty())) ||
        local->storedDependency != parent->storedDependency)
      return std::nullopt;
    local = parent;
  }
  const MirLoan *entry =
      parent != nullptr ? parent : body.findLoan(local->storedDependency);
  const MirPlace *formal =
      entry == nullptr ? nullptr : body.findPlace(entry->source);
  const MirPlace *field = body.findPlace(local->source);
  if (entry == nullptr || entry->kind != MirLoanKind::Stored || !entry->entry ||
      entry->escapes || entry->parent != 0 || formal == nullptr ||
      field == nullptr || formal->root != MirPlaceRootKind::Binding ||
      !formal->initiallyAvailable || !formal->projections.empty() ||
      formal->type.kind != SemanticType::Class ||
      std::ranges::find(entry->carriers, formal->binding) ==
          entry->carriers.end() ||
      field->root != MirPlaceRootKind::Binding ||
      field->binding != formal->binding || field->symbol != formal->symbol ||
      field->projections.size() < 2 ||
      field->projections.back().kind != MirProjectionKind::Dereference ||
      (parent == nullptr && !field->traits.containsBorrowedState))
    return std::nullopt;

  const auto plain = [](const MirPlaceProjection &projection) {
    return projection.index == 0 && !projection.constantIndex &&
           projection.selection == 0;
  };
  const auto path =
      std::span(field->projections).first(field->projections.size() - 1);
  if (!plain(field->projections.back()) ||
      !std::ranges::all_of(path, [&](const auto &projection) {
        return plain(projection) &&
               projection.kind == MirProjectionKind::Field &&
               projection.field != 0;
      }))
    return std::nullopt;

  const auto matchesPath = [&](const std::vector<SymbolId> &fields) {
    return std::ranges::equal(path, fields,
                              [](const auto &part, SymbolId expected) {
                                return part.field == expected;
                              });
  };
  const bool designated =
      (entry->conditions.empty() && matchesPath(entry->designatedFields)) ||
      std::ranges::any_of(
          entry->additionalDependencies, [&](const auto &dependency) {
            return dependency.source == 0 && dependency.conditions.empty() &&
                   matchesPath(dependency.designatedFields);
          });
  if (!designated)
    return std::nullopt;
  return MirStoredFieldAlias{.entry = entry, .referent = field->id};
}

bool storedGroupReachesProjections(
    const MirLoan &group, const std::vector<MirPlaceProjection> &projections) {
  if (group.kind != MirLoanKind::Stored || !group.entry ||
      !group.conditions.empty() || group.designatedFields.empty() ||
      projections.size() < 3 ||
      projections.front().kind != MirProjectionKind::Dereference)
    return false;
  const auto plain = [](const MirPlaceProjection &projection) {
    return projection.index == 0 && !projection.constantIndex &&
           projection.selection == 0;
  };
  std::vector<SymbolId> path;
  std::size_t index = 1;
  for (; index < projections.size(); ++index) {
    const auto &projection = projections[index];
    if (!plain(projection))
      return false;
    if (projection.kind == MirProjectionKind::Dereference)
      break;
    if (projection.kind != MirProjectionKind::Field || projection.field == 0)
      return false;
    path.push_back(projection.field);
  }
  // The first indirection past the formal's referent must cross one of the
  // group's designated stored references.
  if (path.empty() || index == projections.size() ||
      (group.designatedFields != path &&
       std::none_of(group.additionalDependencies.begin(),
                    group.additionalDependencies.end(),
                    [&](const auto &dependency) {
                      return dependency.designatedFields == path &&
                             dependency.conditions.empty() &&
                             dependency.source == group.source;
                    })))
    return false;
  // Past it, the group owns the referent and what that referent stores.
  return std::all_of(
      std::next(projections.begin(), static_cast<std::ptrdiff_t>(index)),
      projections.end(), [&](const auto &projection) {
        return plain(projection) &&
               (projection.kind == MirProjectionKind::Dereference ||
                (projection.kind == MirProjectionKind::Field &&
                 projection.field != 0));
      });
}

// A projected reference read from an activated payload needs the exact
// address of the selected member. Its owner loan alone points at the class.
// The ordinary typed-place, variant and loan checks prove the rest of the path.
bool storedMemberReturnAddress(const MirBody &body, const MirBlock &block,
                               const MirInstruction &instruction,
                               const MirLoan &retained) {
  const auto &source = instruction.operands.front();
  const auto *runtime = body.findPlace(source.place);
  const auto *object = body.findPlace(retained.source);
  const auto *group = body.findLoan(retained.storedDependency);
  const auto *result = body.findLoan(*instruction.loan);
  if (!runtime || !object || !group || !result ||
      object->root != MirPlaceRootKind::Value || !object->projections.empty() ||
      !group->entry || group->kind != MirLoanKind::Stored ||
      runtime->root != MirPlaceRootKind::Binding ||
      runtime->type != source.type ||
      runtime->sourceValue != instruction.hirValue ||
      runtime->projections.size() < 3 ||
      runtime->projections.front().kind != MirProjectionKind::Dereference ||
      runtime->projections.back().kind != MirProjectionKind::Dereference ||
      (result->access == AccessMode::Mutable &&
       (runtime->access != AccessMode::Mutable ||
        group->access != AccessMode::Mutable)) ||
      std::ranges::find(retained.carriers, runtime->binding) ==
          retained.carriers.end())
    return false;
  for (const auto &step : std::span(runtime->projections)
                              .subspan(1, runtime->projections.size() - 2))
    if (step.kind != MirProjectionKind::Field || !step.field || step.index ||
        step.constantIndex || step.selection)
      return false;
  // No other initialization or write can supply the binding's address.
  const MirBlock *definingBlock = nullptr;
  const MirInstruction *definition = nullptr;
  for (const auto &candidateBlock : body.blocks)
    for (const auto &candidate : candidateBlock.instructions) {
      const auto *dest = candidate.destination
                             ? body.findPlace(*candidate.destination)
                             : nullptr;
      if (!dest || dest->root != MirPlaceRootKind::Binding ||
          dest->binding != runtime->binding || !dest->projections.empty())
        continue;
      if (definition || candidate.tombstone ||
          candidate.kind != MirInstructionKind::Initialize ||
          dest->symbol != runtime->symbol ||
          dest->type.kind != SemanticType::Reference ||
          dest->type.arguments.size() != 1 ||
          dest->type.arguments.front() != object->type ||
          (runtime->access == AccessMode::Mutable &&
           dest->type.referenceAccess != AccessMode::Mutable) ||
          candidate.operands.size() != 1)
        return false;
      const auto &input = candidate.operands.front();
      if (input.kind != MirOperandKind::Loan || input.loan != retained.id ||
          input.place != object->id || input.type != object->type ||
          input.value)
        return false;
      definingBlock = &candidateBlock;
      definition = &candidate;
    }
  if (!definition)
    return false;
  if (definingBlock == &block)
    return definition < &instruction;
  const auto dominance = computeMirDominance(body);
  return dominance && dominance->dominates(definingBlock->id, block.id);
}

bool referenceParameterReturnPublication(const MirBody &body,
                                         const MirBlock &block,
                                         const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Borrow || !instruction.loan ||
      instruction.operands.size() != 1)
    return false;
  const auto *published = body.findLoan(*instruction.loan);
  if (published == nullptr)
    return false;
  const auto &produced = *published;
  const auto &source = instruction.operands.front();
  if (produced.kind != MirLoanKind::Return || produced.entry ||
      !produced.escapes || produced.parent != 0 ||
      source.kind != MirOperandKind::Loan || source.value != 0 ||
      instruction.hirValue == 0 ||
      instruction.hirValue != produced.producedBy ||
      source.type != instruction.info.type) {
    return false;
  }
  const MirLoan *retained = body.findLoan(source.loan);
  if (retained == nullptr || retained->kind != MirLoanKind::Parameter ||
      !retained->entry || retained->escapes || retained->parent != 0 ||
      retained->producedBy != 0 || retained->carriers.empty() ||
      retained->source != produced.source ||
      (retained->access != produced.access &&
       retained->access != AccessMode::Mutable)) {
    return false;
  }
  const MirPlace *carrier = body.findPlace(retained->source);
  if (carrier == nullptr || carrier->root != MirPlaceRootKind::Binding ||
      !carrier->projections.empty() ||
      carrier->type.kind != SemanticType::Reference ||
      carrier->type.arguments.size() != 1 ||
      std::find(retained->carriers.begin(), retained->carriers.end(),
                carrier->binding) == retained->carriers.end()) {
    return false;
  }
  if (source.place == 0) {
    // With no explicit address, only the parameter pointer itself
    // can be published, with its exact referent type.
    const bool selectedAlias = std::any_of(
        body.places.begin(), body.places.end(), [&](const MirPlace &place) {
          return place.root == MirPlaceRootKind::Binding &&
                 place.binding != carrier->binding &&
                 place.sourceValue == instruction.hirValue &&
                 place.type == source.type &&
                 std::find(retained->carriers.begin(), retained->carriers.end(),
                           place.binding) != retained->carriers.end();
        });
    if (selectedAlias ||
        carrier->type.arguments.front() != instruction.info.type)
      return false;
  } else {
    // A referent reached through one of the formal's declared stored
    // references is not storage of the formal's referent, so the parameter
    // loan does not contain it. The formal's entry Stored group owns it: the
    // Return loan must name that group as its stored dependency, exactly as
    // the parameter loan does.
    const auto storedGroupReferent =
        [&](const MirPlace &address,
            const std::vector<MirPlaceProjection> &projections,
            AccessMode access) {
          const MirLoan *group = body.findLoan(retained->storedDependency);
          return group != nullptr && produced.storedDependency == group->id &&
                 group->kind == MirLoanKind::Stored && group->entry &&
                 !group->escapes && group->parent == 0 &&
                 group->source == retained->source &&
                 address.root == MirPlaceRootKind::Binding &&
                 address.binding == carrier->binding &&
                 address.symbol == carrier->symbol &&
                 (access != AccessMode::Mutable ||
                  (address.access == AccessMode::Mutable &&
                   group->access == AccessMode::Mutable)) &&
                 storedGroupReachesProjections(*group, projections);
        };
    // `suffix` holds the projections each enclosing alias applies past its
    // own referent; an indirection among them reaches past a stored
    // reference, which only the formal's entry group can cover.
    const auto exactRuntimeAlias =
        [&](const auto &self, const MirPlace *runtime,
            const MirBlock &consumerBlock, const MirInstruction &consumer,
            std::size_t depth,
            const std::vector<MirPlaceProjection> &suffix) -> bool {
      if (depth > body.places.size() || runtime == nullptr ||
          runtime->root != MirPlaceRootKind::Binding ||
          runtime->binding == carrier->binding ||
          (depth == 0 && (runtime->type != source.type ||
                          runtime->sourceValue != instruction.hirValue)) ||
          runtime->projections.empty() ||
          runtime->projections.front().kind != MirProjectionKind::Dereference ||
          !std::all_of(std::next(runtime->projections.begin()),
                       runtime->projections.end(),
                       [](const auto &projection) {
                         return (projection.kind == MirProjectionKind::Field ||
                                 projection.kind ==
                                     MirProjectionKind::Dereference) &&
                                (projection.kind != MirProjectionKind::Field ||
                                 projection.field != 0) &&
                                projection.index == 0 &&
                                !projection.constantIndex &&
                                projection.selection == 0;
                       }) ||
          (produced.access == AccessMode::Mutable &&
           runtime->access != AccessMode::Mutable) ||
          std::find(retained->carriers.begin(), retained->carriers.end(),
                    runtime->binding) == retained->carriers.end())
        return false;
      const MirInstruction *initialize = nullptr;
      const MirBlock *initializeBlock = nullptr;
      for (const auto &candidateBlock : body.blocks)
        for (const auto &candidate : candidateBlock.instructions) {
          const auto *destination = candidate.destination
                                        ? body.findPlace(*candidate.destination)
                                        : nullptr;
          if (destination == nullptr ||
              destination->root != MirPlaceRootKind::Binding ||
              destination->binding != runtime->binding ||
              !destination->projections.empty())
            continue;
          if (candidate.kind != MirInstructionKind::Initialize ||
              initialize != nullptr ||
              destination->type.kind != SemanticType::Reference ||
              destination->type.arguments.size() != 1 ||
              destination->symbol != runtime->symbol ||
              (runtime->projections.size() == 1 &&
               destination->type.arguments.front() != runtime->type) ||
              (runtime->access == AccessMode::Mutable &&
               destination->type.referenceAccess != AccessMode::Mutable) ||
              candidate.operands.size() != 1)
            return false;
          initialize = &candidate;
          initializeBlock = &candidateBlock;
        }
      if (initialize == nullptr)
        return false;
      const auto &input = initialize->operands.front();
      const auto *address = body.findPlace(input.place);
      if (input.kind != MirOperandKind::Loan || input.loan != retained->id ||
          input.type != body.findPlace(*initialize->destination)
                            ->type.arguments.front() ||
          input.value != 0 || address == nullptr || address->type != input.type)
        return false;
      // Ordinary verification proves the call result's producer and
      // Initialize address. Its sole publication must dominate this
      // return; carrier metadata or matching types alone grant nothing.
      if (initializeBlock == &consumerBlock) {
        const auto before = std::find_if(
            consumerBlock.instructions.begin(),
            consumerBlock.instructions.end(),
            [&](const auto &candidate) { return &candidate == initialize; });
        const auto after = std::find_if(
            consumerBlock.instructions.begin(),
            consumerBlock.instructions.end(),
            [&](const auto &candidate) { return &candidate == &consumer; });
        if (before >= after)
          return false;
      } else {
        const auto dominance = computeMirDominance(body);
        if (!dominance ||
            !dominance->dominates(initializeBlock->id, consumerBlock.id))
          return false;
      }
      std::vector<MirPlaceProjection> reached(
          std::next(runtime->projections.begin()), runtime->projections.end());
      reached.insert(reached.end(), suffix.begin(), suffix.end());
      const bool pastStoredReference =
          std::any_of(reached.begin(), reached.end(), [](const auto &step) {
            return step.kind == MirProjectionKind::Dereference;
          });
      if (address->root == MirPlaceRootKind::Binding) {
        if (address->binding == carrier->binding) {
          if (!pastStoredReference &&
              mir_detail::referenceParameterContainsPlace(body, *retained,
                                                          address->id) &&
              (runtime->access == AccessMode::ReadOnly ||
               address->access == AccessMode::Mutable))
            return true;
          std::vector<MirPlaceProjection> composite = address->projections;
          composite.insert(composite.end(), reached.begin(), reached.end());
          return storedGroupReferent(*address, composite, runtime->access);
        }
        return self(self, address, *initializeBlock, *initialize, depth + 1,
                    reached);
      }
      if (pastStoredReference || address->root != MirPlaceRootKind::Loan ||
          !address->projections.empty())
        return false;
      // A named result can be reached through several accessors before
      // initialization. The address is still the last result, but its
      // authority has to reach this exact formal through every call.
      const auto *resultLoan = body.findLoan(address->loan);
      const bool nested = resultLoan && resultLoan->parent != retained->id;
      while (resultLoan) {
        if (resultLoan->kind != MirLoanKind::CallResult ||
            resultLoan->producedBy == 0 ||
            resultLoan->storedDependency != retained->storedDependency ||
            (runtime->access == AccessMode::Mutable &&
             resultLoan->access != AccessMode::Mutable) ||
            (resultLoan->source != retained->source &&
             !mir_detail::referenceParameterContainsPlace(body, *retained,
                                                          resultLoan->source)))
          return false;
        // The direct proof above also supports selected results. Do not
        // discard extra owners or selection conditions on an indirect path.
        if (nested &&
            (resultLoan->entry || resultLoan->escapes || resultLoan->twoPhase ||
             resultLoan->lifecycleBound || resultLoan->referenceSelection ||
             !resultLoan->conditions.empty() ||
             !resultLoan->additionalDependencies.empty() ||
             !resultLoan->designatedFields.empty()))
          return false;
        if (resultLoan->parent == retained->id)
          return true;
        if (!resultLoan->parent || resultLoan->parent >= resultLoan->id)
          return false;
        resultLoan = body.findLoan(resultLoan->parent);
      }
      return false;
    };
    // A by-value local carrier whose only supplier is this parameter (its
    // single initialization stores a call result whose Stored loan is sourced
    // at the formal and carries no other dependency) holds references into
    // the parameter's referent. Its dereferenced reference field, and fields
    // below it, therefore designate storage the entry loan protects.
    const auto carrierFieldReferent = [&](const MirPlace *runtime) {
      if (runtime == nullptr || runtime->root != MirPlaceRootKind::Binding ||
          runtime->binding == carrier->binding ||
          runtime->type != source.type ||
          runtime->sourceValue != instruction.hirValue ||
          runtime->projections.size() < 2 ||
          runtime->projections.front().kind != MirProjectionKind::Field ||
          runtime->projections[1].kind != MirProjectionKind::Dereference ||
          !std::all_of(std::next(runtime->projections.begin(), 2),
                       runtime->projections.end(),
                       [](const auto &projection) {
                         return projection.kind == MirProjectionKind::Field &&
                                projection.field != 0 &&
                                projection.index == 0 &&
                                !projection.constantIndex &&
                                projection.selection == 0;
                       }) ||
          produced.access != AccessMode::ReadOnly ||
          std::find(retained->carriers.begin(), retained->carriers.end(),
                    runtime->binding) == retained->carriers.end())
        return false;
      const MirInstruction *initialize = nullptr;
      const MirBlock *initializeBlock = nullptr;
      for (const auto &candidateBlock : body.blocks)
        for (const auto &candidate : candidateBlock.instructions) {
          const auto *destination = candidate.destination
                                        ? body.findPlace(*candidate.destination)
                                        : nullptr;
          if (destination == nullptr ||
              destination->root != MirPlaceRootKind::Binding ||
              destination->binding != runtime->binding)
            continue;
          // Any write to the carrier or one of its fields other than its
          // single whole initialization could rebind what it designates; its
          // final drop only ends it.
          if (candidate.kind == MirInstructionKind::Drop &&
              destination->projections.empty())
            continue;
          if (candidate.kind != MirInstructionKind::Initialize ||
              initialize != nullptr || !destination->projections.empty() ||
              destination->type.kind != SemanticType::Class ||
              candidate.operands.size() != 1)
            return false;
          initialize = &candidate;
          initializeBlock = &candidateBlock;
        }
      if (initialize == nullptr ||
          initialize->operands.front().kind != MirOperandKind::Value)
        return false;
      const MirInstruction *producer = nullptr;
      for (const auto &candidateBlock : body.blocks)
        for (const auto &candidate : candidateBlock.instructions)
          if (candidate.result &&
              *candidate.result == initialize->operands.front().value)
            producer = &candidate;
      const MirLoan *stored = producer != nullptr && producer->loan
                                  ? body.findLoan(*producer->loan)
                                  : nullptr;
      if (producer == nullptr || producer->kind != MirInstructionKind::Call ||
          stored == nullptr || stored->kind != MirLoanKind::Stored ||
          stored->entry || stored->source != retained->source ||
          !stored->additionalDependencies.empty() ||
          !stored->conditions.empty() || stored->referenceSelection)
        return false;
      if (initializeBlock == &block) {
        const auto before = std::find_if(
            block.instructions.begin(), block.instructions.end(),
            [&](const auto &candidate) { return &candidate == initialize; });
        const auto after = std::find_if(
            block.instructions.begin(), block.instructions.end(),
            [&](const auto &candidate) { return &candidate == &instruction; });
        return before < after;
      }
      const auto dominance = computeMirDominance(body);
      return dominance && dominance->dominates(initializeBlock->id, block.id);
    };
    if (!carrierFieldReferent(body.findPlace(source.place)) &&
        !exactRuntimeAlias(exactRuntimeAlias, body.findPlace(source.place),
                           block, instruction, 0, {}))
      return false;
  }
  const auto current =
      std::find_if(block.instructions.begin(), block.instructions.end(),
                   [&](const MirInstruction &candidate) {
                     return candidate.id == instruction.id;
                   });
  if (current == block.instructions.end() ||
      std::next(current) == block.instructions.end()) {
    return false;
  }
  const MirInstruction &retire = *std::next(current);
  return retire.kind == MirInstructionKind::EndBorrow && retire.loan &&
         *retire.loan == source.loan && retire.hirValue == instruction.hirValue;
}

bool referenceParameterContainsPlace(const MirBody &body,
                                     const MirLoan &parameter,
                                     MirPlaceId place) {
  const MirPlace *formal = body.findPlace(parameter.source);
  if (parameter.kind != MirLoanKind::Parameter || !parameter.entry ||
      parameter.parent != 0 || parameter.escapes || parameter.producedBy != 0 ||
      formal == nullptr || formal->root != MirPlaceRootKind::Binding ||
      !formal->projections.empty() ||
      formal->type.kind != SemanticType::Reference ||
      formal->type.arguments.size() != 1 ||
      std::find(parameter.carriers.begin(), parameter.carriers.end(),
                formal->binding) == parameter.carriers.end())
    return false;
  const auto contains = [&](const auto &self, MirPlaceId id,
                            std::size_t depth) -> bool {
    const MirPlace *projected = body.findPlace(id);
    if (projected == nullptr || depth > body.places.size() + body.loans.size())
      return false;
    if (id == parameter.source)
      return true;
    if (projected->root != MirPlaceRootKind::Binding ||
        projected->projections.empty() ||
        projected->projections.front() !=
            MirPlaceProjection{.kind = MirProjectionKind::Dereference} ||
        !std::all_of(std::next(projected->projections.begin()),
                     projected->projections.end(), [](const auto &projection) {
                       return projection.kind == MirProjectionKind::Field &&
                              projection.field != 0 && projection.index == 0 &&
                              !projection.constantIndex &&
                              projection.selection == 0;
                     }))
      return false;
    if (projected->binding == formal->binding)
      return projected->symbol == formal->symbol &&
             (projected->projections.size() > 1 ||
              projected->type == formal->type.arguments.front());
    if (std::find(parameter.carriers.begin(), parameter.carriers.end(),
                  projected->binding) == parameter.carriers.end())
      return false;
    const MirInstruction *initialize = nullptr;
    const MirPlace *destination = nullptr;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *target = instruction.destination
                                 ? body.findPlace(*instruction.destination)
                                 : nullptr;
        if (target == nullptr || target->root != MirPlaceRootKind::Binding ||
            target->binding != projected->binding ||
            !target->projections.empty())
          continue;
        if (initialize != nullptr ||
            instruction.kind != MirInstructionKind::Initialize)
          return false;
        initialize = &instruction;
        destination = target;
      }
    if (initialize == nullptr ||
        destination->type.kind != SemanticType::Reference ||
        destination->type.arguments.size() != 1 ||
        initialize->operands.size() != 1)
      return false;
    const auto &input = initialize->operands.front();
    const auto *address = body.findPlace(input.place);
    if (input.kind != MirOperandKind::Loan || input.loan != parameter.id ||
        input.value != 0 || address == nullptr ||
        input.type != destination->type.arguments.front() ||
        address->type != input.type)
      return false;
    if (address->root == MirPlaceRootKind::Loan) {
      const auto *result = body.findLoan(address->loan);
      return result != nullptr && result->kind == MirLoanKind::CallResult &&
             referenceAddressRetainsLoan(body, *address, parameter) &&
             self(self, result->source, depth + 1);
    }
    return self(self, address->id, depth + 1);
  };
  return contains(contains, place, 0);
}

bool referenceAddressRetainsLoan(const MirBody &body, const MirPlace &address,
                                 const MirLoan &retained) {
  if (address.root != MirPlaceRootKind::Loan || address.loan == retained.id)
    return true;
  std::unordered_set<MirLoanId> visited;
  MirLoanId link = address.loan;
  while (link != retained.id) {
    const MirLoan *child = body.findLoan(link);
    if (child == nullptr || !visited.insert(link).second)
      return false;
    if (child->kind == MirLoanKind::CallResult) {
      const MirInstruction *producer = nullptr;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions)
          if (instruction.kind == MirInstructionKind::Call &&
              instruction.loan == child->id &&
              instruction.hirValue == child->producedBy) {
            if (producer != nullptr)
              return false;
            producer = &instruction;
          }
      if (producer == nullptr || child->producedBy == 0 ||
          producer->info.access != child->access)
        return false;
      const auto &result = producer->info.type;
      const SemanticType &referent =
          result.kind == SemanticType::Reference && result.arguments.size() == 1
              ? result.arguments.front()
              : result;
      if (link == address.loan && referent != address.type)
        return false;
      // The call that produced this address may also produce the binding's
      // durable loan as its sibling: both reborrow one parent with the same
      // access, as a structural range element does beside its dereference.
      if (link == address.loan && child->parent != 0 &&
          child->parent == retained.parent &&
          child->producedBy == retained.producedBy &&
          child->access == retained.access &&
          retained.kind != MirLoanKind::CallResult)
        return true;
      // A call on a checked field (or on a captured reference carrier) names
      // that precise receiver storage as its dependency. Do not let the loan
      // table replace it with a coarse formal or an unrelated same-typed place.
      if (retained.kind == MirLoanKind::Parameter &&
          child->parent == retained.id &&
          producer->borrowOrigin == BorrowOriginKind::Receiver &&
          producer->receiver) {
        const auto *formal = body.findPlace(retained.source);
        const auto *receiver = body.findPlace(producer->receiver->place);
        const auto *source = body.findPlace(child->source);
        if (formal != nullptr && receiver != nullptr &&
            receiver->root == MirPlaceRootKind::Binding &&
            ((receiver->binding == formal->binding &&
              receiver->projections.size() > 1) ||
             (receiver->binding != formal->binding &&
              child->source != retained.source)) &&
            (source == nullptr || source->root != receiver->root ||
             source->binding != receiver->binding ||
             source->symbol != receiver->symbol ||
             source->projections != receiver->projections ||
             source->type != receiver->type))
          return false;
      }
      // Shared carrier extraction can publish a fresh address loan with no
      // reborrow parent. Its exact external source and dependency identities
      // still agree with the retained read-only owner; a mutable parent cannot
      // use this parallel-loan family to hide a detached exclusive reborrow.
      if (child->parent == 0 && child->access == AccessMode::ReadOnly &&
          retained.access == AccessMode::ReadOnly &&
          child->source == retained.source &&
          child->storedDependency == retained.storedDependency &&
          child->additionalDependencies == retained.additionalDependencies)
        return true;
      // An accessor of a carrier borrows the carrier shell: the chain is
      // rooted there, retaining the carrier's shared owner group as its
      // stored dependency.
      if (child->parent == 0 && child->access == AccessMode::ReadOnly &&
          retained.access == AccessMode::ReadOnly &&
          retained.kind == MirLoanKind::Stored &&
          child->storedDependency == retained.id)
        return true;
    }
    link = child->parent;
  }
  return !visited.empty();
}

namespace {

bool neutralTargetlessConstruction(const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Construct &&
         instruction.info.type.kind == SemanticType::Class &&
         instruction.info.category == ValueCategory::Value &&
         instruction.result && !instruction.functionTarget &&
         !instruction.constructorTarget && !instruction.lambdaTarget &&
         !instruction.bodyTarget && !instruction.nativeCalleeType &&
         !instruction.receiver && !instruction.loan && !instruction.ownership &&
         instruction.constructorKind == ConstructorKind::Ordinary &&
         instruction.intrinsic == IntrinsicKind::None &&
         instruction.operation == MirOperation::None &&
         instruction.unsafeOperation == UnsafeOperationKind::None &&
         !instruction.rawMemoryAccess &&
         instruction.synchronization.kind ==
             SynchronizationOperationKind::None &&
         instruction.dispatch == CallDispatch::Static &&
         instruction.callSite == 0 && !instruction.callableBoundary &&
         !instruction.callableInvocation &&
         instruction.callableArguments.empty() &&
         !instruction.nativeCallbackAdapter && !instruction.threadTaskAdapter &&
         instruction.scopedThreadTasks.empty() &&
         instruction.borrowOrigin == BorrowOriginKind::None &&
         instruction.borrowArguments.empty() &&
         instruction.borrowFields.empty() && !instruction.borrowPlace &&
         !instruction.dependentTextPublication &&
         !instruction.restoresReferenceResult &&
         instruction.restoredBorrowFields.empty() &&
         instruction.objectAllocation == 0 &&
         instruction.definedFailure.empty() &&
         instruction.localFailureSites.empty();
}

} // namespace

bool generatedDefaultConstruction(const MirInstruction &instruction) {
  return neutralTargetlessConstruction(instruction) &&
         instruction.operands.empty() && instruction.parameterTypes.empty();
}

bool passiveUnionFieldConstruction(const MirProgram &program,
                                   const MirInstruction &instruction) {
  if (!neutralTargetlessConstruction(instruction) ||
      instruction.operands.size() != 1 ||
      instruction.parameterTypes.size() != 1 || instruction.enumOwner ||
      instruction.enumValue || instruction.enumVariant ||
      instruction.payloadIndex || instruction.payloadExtractionKind ||
      instruction.literal || instruction.objectLayoutType ||
      !instruction.closureCaptureTypes.empty() ||
      !instruction.closureCaptureModes.empty() ||
      instruction.functionPointerFunctionTarget ||
      instruction.functionPointerLambdaTarget || instruction.neverReturns ||
      instruction.noNormalBorrowResult || instruction.tracksCaller ||
      instruction.callerLocation || instruction.callerLocationSite != 0 ||
      instruction.forwardsCallerLocation || instruction.sourceLocation ||
      instruction.constructorInitializer != 0 || instruction.callInputRole ||
      instruction.retainedOwnerPlace || instruction.preparedParameterDrop ||
      instruction.successResultDrop || instruction.successResultDestination ||
      instruction.elementCleanup || instruction.replacementCleanup ||
      instruction.replacementPair != 0 || !instruction.lifecycle.empty())
    return false;
  const MirClassInstance *owner = nullptr;
  for (const auto &candidate : program.classInstances()) {
    if (candidate.type != instruction.info.type)
      continue;
    if (owner != nullptr)
      return false;
    owner = &candidate;
  }
  if (owner == nullptr || owner->kind != ClassKind::Union ||
      !owner->unionLayout || owner->abstract || owner->polymorphic ||
      owner->compilerCapability != CompilerCapabilityTypeKind::None ||
      !owner->bases.empty() || !owner->structuralBases.empty() ||
      owner->destructor || owner->requiresActiveCleanup ||
      owner->requiresActiveDropState || owner->traits.containsBorrowedState ||
      owner->traits.drop != DropKind::Trivial ||
      instruction.info.traits != owner->traits || !owner->fields.empty() ||
      !owner->fieldDropOrder.empty() || owner->generatedDefaultRequiresSchedule)
    return false;
  const auto &layout = *owner->unionLayout;
  if (layout.sizeBytes == 0 || layout.abiAlignmentBytes == 0 ||
      layout.sizeBytes % layout.abiAlignmentBytes != 0 ||
      layout.fields.empty() ||
      layout.fields.size() != owner->declaredFields.size())
    return false;
  for (std::size_t index = 0; index < layout.fields.size(); ++index) {
    const auto &field = owner->declaredFields[index];
    const auto &native = layout.fields[index];
    if (field.field == 0 || field.symbol == 0 ||
        field.type == SemanticType::Unknown ||
        field.dropKind != DropKind::Trivial || field.requiresActiveCleanup ||
        native.field != field.symbol || native.type != field.type ||
        native.sizeBytes == 0 || native.abiAlignmentBytes == 0 ||
        native.sizeBytes > layout.sizeBytes ||
        layout.abiAlignmentBytes % native.abiAlignmentBytes != 0)
      return false;
  }
  const auto &type = owner->declaredFields.front().type;
  const auto &input = instruction.operands.front();
  return instruction.parameterTypes.front() == type && input.type == type &&
         (input.kind == MirOperandKind::Value ||
          input.kind == MirOperandKind::Constant);
}

MirScalarReturnConversion scalarReturnConversion(const MirBody &body,
                                                 const MirOperand &operand) {
  if (!isPassiveScalarValueType(body.returnType))
    return MirScalarReturnConversion::NotApplicable;
  switch (operand.kind) {
  case MirOperandKind::Value:
  case MirOperandKind::Constant:
    break;
  case MirOperandKind::Copy:
  case MirOperandKind::Move: {
    const auto *place = body.findPlace(operand.place);
    if (place == nullptr || place->type != operand.type)
      return MirScalarReturnConversion::Invalid;
    break;
  }
  default:
    return MirScalarReturnConversion::Invalid;
  }
  if (operand.type == body.returnType)
    return MirScalarReturnConversion::Exact;
  return isImplicitScalarInitializationConversion(body.returnType, operand.type)
             ? MirScalarReturnConversion::Initialization
             : MirScalarReturnConversion::Invalid;
}

bool generatedUniqueConstruction(const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.intrinsic != IntrinsicKind::AllocateUniqueOwner ||
      instruction.constructorTarget || instruction.functionTarget ||
      instruction.receiver || !instruction.result ||
      instruction.info.type.kind != SemanticType::UniqueOwner ||
      instruction.info.type.arguments.size() != 1 ||
      instruction.info.type.arguments.front().kind != SemanticType::Class)
    return false;
  if (instruction.constructorKind == ConstructorKind::Ordinary)
    return instruction.operands.empty() && instruction.parameterTypes.empty();
  if (instruction.operands.size() != 1 ||
      instruction.parameterTypes.size() != 1)
    return false;
  const auto &pointee = instruction.info.type.arguments.front();
  const auto &parameter = instruction.parameterTypes.front();
  const auto &operand = instruction.operands.front();
  if (operand.kind != MirOperandKind::Value || operand.value == 0 ||
      operand.place != 0 || operand.loan != 0 || operand.literal ||
      operand.type != parameter)
    return false;
  return (instruction.constructorKind == ConstructorKind::Copy &&
          parameter.kind == SemanticType::Reference &&
          parameter.referenceAccess == AccessMode::ReadOnly &&
          parameter.arguments == std::vector<SemanticType>{pointee}) ||
         (instruction.constructorKind == ConstructorKind::Move &&
          parameter == pointee);
}

bool bindingReceivedStoredLoan(const MirBody &body, HirBindingId binding,
                               MirLoanId dependency, std::size_t depth) {
  const auto *loan = body.findLoan(dependency);
  if (depth > body.places.size() || loan == nullptr ||
      loan->kind != MirLoanKind::Stored || !loan->lifecycleBound)
    return false;
  const MirInstruction *publication = nullptr;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      const auto *place = instruction.destination
                              ? body.findPlace(*instruction.destination)
                              : nullptr;
      if (instruction.kind != MirInstructionKind::Initialize ||
          place == nullptr || place->root != MirPlaceRootKind::Binding ||
          place->binding != binding || !place->projections.empty())
        continue;
      if (publication != nullptr)
        return false;
      publication = &instruction;
    }
  if (publication == nullptr || publication->operands.size() != 1 ||
      publication->operands.front().kind != MirOperandKind::Value)
    return false;
  const auto *producer =
      definitionFor(body, publication->operands.front().value);
  const auto *destination = body.findPlace(*publication->destination);
  if (producer == nullptr || destination == nullptr ||
      producer->info.type != destination->type ||
      !destination->traits.containsBorrowedState)
    return false;
  if (producer->loan == dependency)
    return true;
  if (producer->kind != MirInstructionKind::Move ||
      producer->operands.size() != 1 ||
      producer->operands.front().kind != MirOperandKind::Move)
    return false;
  const auto *previous = body.findPlace(producer->operands.front().place);
  return previous != nullptr && previous->root == MirPlaceRootKind::Binding &&
         previous->projections.empty() && previous->type == destination->type &&
         bindingReceivedStoredLoan(body, previous->binding, dependency,
                                   depth + 1);
}

bool completeObjectType(const MirProgram &program,
                        const SemanticType &selected) {
  const auto eligible = [&](const auto &self, const SemanticType &type,
                            std::size_t depth) -> bool {
    if (depth > 128 || type.arrayLengthParameterId != 0)
      return false;
    switch (type.kind) {
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64:
    case SemanticType::Float:
    case SemanticType::Double:
    case SemanticType::Bool:
    case SemanticType::Char:
      return type == SemanticType(type.kind) ||
             (type.nativeCScalar != NativeCScalarKind::None &&
              type == SemanticType::nativeCScalarType(type.nativeCScalar,
                                                      program.target()));
    case SemanticType::RawPointer:
      return type.arguments.size() == 1 &&
             type.arguments.front().kind != SemanticType::TypeParameter &&
             type.arguments.front().kind != SemanticType::Unknown;
    case SemanticType::StringView:
    case SemanticType::CString:
      return type == SemanticType(type.kind);
    case SemanticType::Enum:
      return program.findIntegralEnum(type) != nullptr ||
             program.findPayloadEnum(type) != nullptr;
    case SemanticType::Array:
      return type.arguments.size() == 1 && type.arrayLength > 0 &&
             self(self, type.arguments.front(), depth + 1);
    case SemanticType::Class: {
      const MirClassInstance *owner = nullptr;
      for (const MirClassInstance &candidate : program.classInstances()) {
        if (candidate.type == type) {
          if (owner != nullptr)
            return false;
          owner = &candidate;
        }
      }
      return owner != nullptr && owner->kind != ClassKind::Interface &&
             !owner->abstract && !owner->cOpaqueHandle &&
             owner->compilerCapability == CompilerCapabilityTypeKind::None;
    }
    default:
      return false;
    }
  };
  return eligible(eligible, selected, 0);
}

namespace {
// Caller attribution is independent of the operation's object/unsafe shape.
// Admit only the immutable selected declaration's contract and the canonical
// caller anchor, then retain it in the exact comparison. All other metadata
// remains neutral; this helper cannot erase evidence before validation.
bool exactWithIntrinsicCallerContract(const MirProgram &program,
                                      const MirInstruction &instruction,
                                      MirInstruction exact) {
  if (const auto &contract = instruction.intrinsicCallContract; contract) {
    if (instruction.kind != MirInstructionKind::Call ||
        contract->declaration() == 0 ||
        contract->snapshot() != program.semanticSnapshot() ||
        contract->intrinsic() != instruction.intrinsic ||
        contract->neverReturns() != exact.neverReturns ||
        contract->tracksCaller() != instruction.tracksCaller ||
        instruction.tracksCaller != instruction.callerLocation.has_value() ||
        instruction.tracksCaller != (instruction.callerLocationSite != 0) ||
        (instruction.callerLocation &&
         program.failureMetadata().callerSiteFor(*instruction.callerLocation) !=
             instruction.callerLocationSite) ||
        (!instruction.tracksCaller && instruction.forwardsCallerLocation))
      return false;
    exact.intrinsicCallContract = contract;
    exact.tracksCaller = instruction.tracksCaller;
    exact.callerLocation = instruction.callerLocation;
    exact.callerLocationSite = instruction.callerLocationSite;
    exact.forwardsCallerLocation = instruction.forwardsCallerLocation;
  }
  return instruction == exact;
}
} // namespace

bool constantCharacterStorage(const MirProgram &program,
                              const MirInstruction &instruction) {
  if ((instruction.intrinsic != IntrinsicKind::ConstantConstructText &&
       instruction.intrinsic != IntrinsicKind::ConstantDestroyChars) ||
      instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{} ||
      !constantCharacterStorageParameters(instruction.intrinsic,
                                          instruction.parameterTypes) ||
      instruction.operands.size() != instruction.parameterTypes.size())
    return false;
  for (std::size_t i = 0; i < instruction.operands.size(); ++i)
    if (instruction.operands[i].kind != MirOperandKind::Value ||
        instruction.operands[i].type != instruction.parameterTypes[i])
      return false;
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = instruction.intrinsic,
                             .info = instruction.info};
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool objectRelocate(const MirProgram &program,
                    const MirInstruction &instruction) {
  const bool range =
      instruction.intrinsic == IntrinsicKind::ObjectRelocateRange;
  if (instruction.kind != MirInstructionKind::Call ||
      (!range && instruction.intrinsic != IntrinsicKind::ObjectRelocate) ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{} ||
      instruction.operands.size() != (range ? 3 : 2) ||
      instruction.parameterTypes.size() != (range ? 3 : 2))
    return false;
  const auto &pointer = instruction.parameterTypes.front();
  if (pointer.kind != SemanticType::RawPointer ||
      pointer.pointerAccess != AccessMode::Mutable ||
      pointer.arguments.size() != 1 ||
      !completeObjectType(program, pointer.arguments.front()) ||
      mirTypeRelocationKind(program, pointer.arguments.front()) ==
          RelocationKind::Unavailable ||
      !mirTypeRelocationIsDefinedFailureFree(program,
                                             pointer.arguments.front()) ||
      (range && mirTypeRelocationKind(program, pointer.arguments.front()) !=
                    RelocationKind::Bitwise) ||
      instruction.parameterTypes[1] != pointer ||
      !std::all_of(instruction.operands.begin(),
                   instruction.operands.begin() + 2,
                   [&](const MirOperand &operand) {
                     return operand.kind == MirOperandKind::Value &&
                            operand.type == pointer;
                   }))
    return false;
  if (range && (instruction.parameterTypes[2] != SemanticType::UInt64 ||
                instruction.operands[2].kind != MirOperandKind::Value ||
                instruction.operands[2].type != SemanticType::UInt64))
    return false;
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = instruction.intrinsic,
                             .info = instruction.info};
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool objectTake(const MirProgram &program, const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.intrinsic != IntrinsicKind::ObjectTake ||
      !instruction.result ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits.containsBorrowedState ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{} ||
      instruction.operands.size() != 1 ||
      instruction.parameterTypes.size() != 1)
    return false;
  const auto &pointer = instruction.parameterTypes.front();
  const auto &element = instruction.info.type;
  if (pointer != SemanticType::rawPointerTo(element, AccessMode::Mutable) ||
      !completeObjectType(program, element) ||
      mirTypeRelocationKind(program, element) == RelocationKind::Unavailable ||
      !mirTypeRelocationIsDefinedFailureFree(program, element) ||
      instruction.operands[0].kind != MirOperandKind::Value ||
      instruction.operands[0].type != pointer)
    return false;
  // The result creates one ordinary owned temporary. The general lifecycle
  // verifier binds its obligation to this exact result and checks every exit;
  // taking raw storage cannot consume a checked source obligation here.
  if (instruction.lifecycle.size() > 1 ||
      std::any_of(instruction.lifecycle.begin(), instruction.lifecycle.end(),
                  [](const MirLifecycleEvent &event) {
                    return event.kind != MirLifecycleEventKind::Initialize ||
                           event.source != 0 || event.target == 0 ||
                           event.conditional || event.failureCleanup;
                  }))
    return false;
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .result = instruction.result,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = instruction.intrinsic,
                             .info = instruction.info,
                             .lifecycle = instruction.lifecycle};
  return instruction == exact;
}

bool objectDestroy(const MirProgram &program,
                   const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.intrinsic != IntrinsicKind::ObjectDestroy ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.result || instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{} ||
      instruction.operands.size() != 1 ||
      instruction.parameterTypes.size() != 1)
    return false;
  const auto &pointer = instruction.parameterTypes.front();
  if (pointer.kind != SemanticType::RawPointer ||
      pointer.pointerAccess != AccessMode::Mutable ||
      pointer.arguments.size() != 1 ||
      !completeObjectType(program, pointer.arguments.front()) ||
      instruction.operands.front().kind != MirOperandKind::Value ||
      instruction.operands.front().type != pointer ||
      !instruction.definedFailure.localOrigins.empty() ||
      (instruction.definedFailure.propagation != FailurePropagationKind::None &&
       instruction.definedFailure.propagation !=
           FailurePropagationKind::Destructor))
    return false;
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = IntrinsicKind::ObjectDestroy,
                             .definedFailure = instruction.definedFailure,
                             .elementCleanup = instruction.elementCleanup,
                             .info = instruction.info};
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool objectLayoutQuery(const MirProgram &program,
                       const MirInstruction &instruction) {
  if ((instruction.intrinsic != IntrinsicKind::ObjectSize &&
       instruction.intrinsic != IntrinsicKind::ObjectAlignment) ||
      !instruction.objectLayoutType ||
      instruction.kind != MirInstructionKind::Call || !instruction.result ||
      instruction.info.type != SemanticType::UInt64 ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::UInt64))
    return false;
  // All unlisted fields must remain neutral, including future ownership,
  // failure and invocation metadata. Provenance IDs do not grant authority.
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .result = instruction.result,
                             .intrinsic = instruction.intrinsic,
                             .objectLayoutType = instruction.objectLayoutType,
                             .info = instruction.info};
  if (!exactWithIntrinsicCallerContract(program, instruction, exact))
    return false;
  return completeObjectType(program, *instruction.objectLayoutType);
}

bool objectRelocateOwned(const MirProgram &program,
                         const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.intrinsic != IntrinsicKind::ObjectRelocateOwned ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.result || instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.parameterTypes.size() != 4 ||
      instruction.operands.size() != 4)
    return false;
  const auto &pointer = instruction.parameterTypes[0];
  if (pointer.kind != SemanticType::RawPointer ||
      pointer.pointerAccess != AccessMode::Mutable ||
      pointer.arguments.size() != 1 ||
      instruction.parameterTypes[2] != pointer ||
      !completeObjectType(program, pointer.arguments.front()) ||
      mirTypeMoveRelocationKind(program, pointer.arguments.front()) ==
          RelocationKind::Unavailable ||
      !mirTypeRelocationIsDefinedFailureFree(program,
                                             pointer.arguments.front()))
    return false;
  for (std::size_t index = 0; index < 4; ++index) {
    const auto &type = instruction.parameterTypes[index];
    const auto &operand = instruction.operands[index];
    const bool owner = index == 1 || index == 3;
    if (owner && (type.kind != SemanticType::Reference ||
                  type.referenceAccess != AccessMode::Mutable ||
                  type.arguments.size() != 1 ||
                  !completeObjectType(program, type.arguments.front())))
      return false;
    if (operand.type != type ||
        !(operand.kind == MirOperandKind::Value ||
          (owner && operand.kind == MirOperandKind::Loan && operand.loan)))
      return false;
  }
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = IntrinsicKind::ObjectRelocateOwned,
                             .info = instruction.info};
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool objectInitializeOwned(const MirProgram &program,
                           const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Call ||
      instruction.intrinsic != IntrinsicKind::ObjectInitializeOwned ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.result || instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.parameterTypes.size() != 3 ||
      instruction.operands.size() != 3)
    return false;
  const auto &element = instruction.parameterTypes[2];
  const auto &owner = instruction.parameterTypes[1];
  if (instruction.parameterTypes[0] !=
          SemanticType::rawPointerTo(element, AccessMode::Mutable) ||
      owner.kind != SemanticType::Reference ||
      owner.referenceAccess != AccessMode::Mutable ||
      owner.arguments.size() != 1 ||
      !completeObjectType(program, owner.arguments.front()) ||
      !completeObjectType(program, element) ||
      mirTypeMoveRelocationKind(program, element) ==
          RelocationKind::Unavailable ||
      !mirTypeRelocationIsDefinedFailureFree(program, element))
    return false;
  for (std::size_t index = 0; index < 3; ++index) {
    const auto &operand = instruction.operands[index];
    // Reference inputs can directly name an existing checked loan; only the
    // raw pointer and completed payload require by-value preparation. The
    // body verifier independently checks the loan's activity and access.
    const bool prepared = operand.kind == MirOperandKind::Value ||
                          (index == 1 && operand.kind == MirOperandKind::Loan &&
                           operand.loan != 0);
    if (!prepared || operand.type != instruction.parameterTypes[index])
      return false;
  }
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = IntrinsicKind::ObjectInitializeOwned,
                             .info = instruction.info,
                             .lifecycle = instruction.lifecycle};
  // The ordinary call-input verifier must independently check the prepared
  // value's ownership handoff. No constructor or fallible user move runs here.
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool objectConstruct(const MirProgram &program,
                     const MirInstruction &instruction) {
  const bool owned =
      instruction.intrinsic == IntrinsicKind::ObjectConstructOwned;
  const std::size_t argumentOffset = owned ? 2 : 1;
  if (instruction.kind != MirInstructionKind::Call ||
      (!owned && instruction.intrinsic != IntrinsicKind::ObjectConstruct) ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.result || instruction.info.type != SemanticType::Void ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.info.traits != semanticTraits(SemanticType::Void) ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{} ||
      instruction.parameterTypes.size() < argumentOffset ||
      instruction.parameterTypes.size() != instruction.operands.size())
    return false;
  const auto &pointer = instruction.parameterTypes.front();
  if (pointer.kind != SemanticType::RawPointer ||
      pointer.pointerAccess != AccessMode::Mutable ||
      pointer.arguments.size() != 1 ||
      !completeObjectType(program, pointer.arguments.front()) ||
      !instruction.definedFailure.localOrigins.empty() ||
      (instruction.definedFailure.propagation != FailurePropagationKind::None &&
       instruction.definedFailure.propagation !=
           FailurePropagationKind::Constructor))
    return false;
  if (owned) {
    const auto &owner = instruction.parameterTypes[1];
    if (owner.kind != SemanticType::Reference ||
        owner.referenceAccess != AccessMode::Mutable ||
        owner.arguments.size() != 1 ||
        !completeObjectType(program, owner.arguments.front()))
      return false;
  }
  // Call-input/lifecycle verification proves every prepared parameter and its
  // handoff; the program verifier binds constructor identity/signature/failure.
  for (std::size_t index = 0; index < instruction.operands.size(); ++index)
    if ((instruction.operands[index].kind != MirOperandKind::Value &&
         !(owned && index == 1 &&
           instruction.operands[index].kind == MirOperandKind::Loan &&
           instruction.operands[index].loan)) ||
        instruction.operands[index].type != instruction.parameterTypes[index])
      return false;
  const auto &element = pointer.arguments.front();
  if (element.kind == SemanticType::Class) {
    for (const auto &owner : program.classInstances()) {
      if (owner.type != element)
        continue;
      if (!owned && owner.traits.containsBorrowedState)
        return false;
      if (!instruction.constructorTarget) {
        const bool transfer =
            instruction.parameterTypes.size() == argumentOffset + 1 &&
            instruction.parameterTypes[argumentOffset] == element &&
            ((instruction.constructorKind == ConstructorKind::Copy &&
              owner.traits.copyable) ||
             (instruction.constructorKind == ConstructorKind::Move &&
              owner.traits.movable));
        const bool defaultConstruction =
            instruction.parameterTypes.size() == argumentOffset &&
            instruction.constructorKind == ConstructorKind::Ordinary &&
            owner.defaultConstructor == SpecialMemberStatus::Generated &&
            !owner.generatedDefaultRequiresSchedule;
        if (!transfer && !defaultConstruction)
          return false;
      }
    }
  } else {
    const bool exactValue =
        instruction.parameterTypes.size() == argumentOffset + 1 &&
        instruction.parameterTypes[argumentOffset] == element;
    const auto *payload = program.findPayloadEnum(element);
    const bool payloadTransfer =
        exactValue && payload != nullptr &&
        (owned || !payload->traits.containsBorrowedState) &&
        ((instruction.constructorKind == ConstructorKind::Copy &&
          payload->traits.copyable) ||
         (instruction.constructorKind == ConstructorKind::Move &&
          payload->traits.movable));
    // Exact owned carrier parameters participate in the ordinary prepared
    // argument handoff. The program's call-input/lifecycle proof verifies each
    // transfer; omitting it would leak a live owning enum/result parameter.
    const bool carrierHandoff =
        exactValue && mirUniqueCleanupType(program, element).has_value();
    if (instruction.constructorTarget ||
        (!instruction.lifecycle.empty() && !carrierHandoff) ||
        (instruction.constructorKind != ConstructorKind::Ordinary &&
         !payloadTransfer) ||
        !instruction.definedFailure.empty() ||
        instruction.parameterTypes.size() > argumentOffset + 1 ||
        (instruction.parameterTypes.size() == argumentOffset + 1 &&
         !exactValue))
      return false;
  }
  const MirInstruction exact{.id = instruction.id,
                             .kind = MirInstructionKind::Call,
                             .hirValue = instruction.hirValue,
                             .hirStatement = instruction.hirStatement,
                             .callSite = instruction.callSite,
                             .unsafeOperation =
                                 UnsafeOperationKind::ObjectLifetime,
                             .operands = instruction.operands,
                             .parameterTypes = instruction.parameterTypes,
                             .intrinsic = instruction.intrinsic,
                             .definedFailure = instruction.definedFailure,
                             .constructorTarget = instruction.constructorTarget,
                             .constructorKind = instruction.constructorKind,
                             .info = instruction.info,
                             .lifecycle = instruction.lifecycle};
  return exactWithIntrinsicCallerContract(program, instruction, exact);
}

bool rawPointerConversion(const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Compute ||
      instruction.operation != MirOperation::Convert ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly ||
      instruction.operands.size() != 1 || !instruction.result ||
      instruction.operands.front().kind != MirOperandKind::Value ||
      instruction.intrinsic != IntrinsicKind::None || instruction.loan ||
      instruction.rawMemoryAccess ||
      instruction.unsafeOperation != UnsafeOperationKind::None ||
      instruction.borrowOrigin != BorrowOriginKind::None ||
      !instruction.lifecycle.empty() || instruction.ownership ||
      !instruction.definedFailure.empty() ||
      !instruction.localFailureSites.empty())
    return false;
  const auto &source = instruction.operands.front().type;
  const auto &target = instruction.info.type;
  return source.kind == SemanticType::RawPointer &&
         target.kind == SemanticType::RawPointer &&
         source.arguments.size() == 1 && target.arguments.size() == 1 &&
         (source.pointerAccess == AccessMode::Mutable ||
          target.pointerAccess == AccessMode::ReadOnly) &&
         (source.arguments.front() == target.arguments.front() ||
          source.arguments.front() == SemanticType::Void ||
          target.arguments.front() == SemanticType::Void);
}

namespace {

[[nodiscard]] std::optional<std::uint64_t>
signedMinimumMagnitude(const SemanticType &type) {
  switch (type.kind) {
  case SemanticType::Int8:
    return std::uint64_t{1} << 7U;
  case SemanticType::Int16:
    return std::uint64_t{1} << 15U;
  case SemanticType::Int32:
    return std::uint64_t{1} << 31U;
  case SemanticType::Int64:
    return std::uint64_t{1} << 63U;
  default:
    return std::nullopt;
  }
}

[[nodiscard]] bool integerLiteralCarrierCanRepresent(const SemanticType &type,
                                                     std::uint64_t magnitude) {
  switch (type.kind) {
  case SemanticType::Int8:
    return magnitude <= static_cast<std::uint64_t>(INT8_MAX);
  case SemanticType::Int16:
    return magnitude <= static_cast<std::uint64_t>(INT16_MAX);
  case SemanticType::Int32:
    return magnitude <= static_cast<std::uint64_t>(INT32_MAX);
  case SemanticType::Int64:
    return magnitude <= static_cast<std::uint64_t>(INT64_MAX);
  case SemanticType::UInt8:
    return magnitude <= UINT8_MAX;
  case SemanticType::UInt16:
    return magnitude <= UINT16_MAX;
  case SemanticType::UInt32:
    return magnitude <= UINT32_MAX;
  case SemanticType::UInt64:
    return true;
  default:
    return false;
  }
}

} // namespace

// GTI parses the signed minimum as a positive magnitude followed by unary
// negation. The magnitude is intentionally one past the positive range, so it
// has no independently spellable value of the result type. Fuse the exact
// one-use source chain. Parentheses can retain an explicit MIR Identity
// between the magnitude and negation; those identities must be exact,
// failure-free, same-type, and single-use. Program-constant substitution may
// retain the result type on the magnitude, while a contextually typed direct
// literal may use a wider integer carrier that can represent the positive
// magnitude.
[[nodiscard]] const MirInstruction *
fusedSignedMinimumLiteral(const MirBody &body, const MirInstruction &negation) {
  if (negation.kind != MirInstructionKind::Compute ||
      negation.operation != MirOperation::Negate || !negation.result ||
      negation.operands.size() != 1 ||
      negation.operands.front().kind != MirOperandKind::Value ||
      !negation.localFailureSites.empty() || !negation.definedFailure.empty()) {
    return nullptr;
  }
  const MirInstruction *consumer = &negation;
  const MirValue *operand = body.findValue(negation.operands.front().value);
  const MirInstruction *literal = nullptr;
  while (operand != nullptr) {
    const MirInstruction *producer = definitionFor(body, operand->id);
    if (producer == nullptr || !producer->result ||
        *producer->result != operand->id) {
      return nullptr;
    }
    const std::vector<MirValueUse> &uses = body.usesOf(operand->id);
    if (uses.size() != 1 ||
        uses.front().kind != MirValueUseKind::InstructionOperand ||
        uses.front().instruction != consumer->id ||
        uses.front().operandIndex != 0) {
      return nullptr;
    }
    if (producer->operation != MirOperation::Identity) {
      literal = producer;
      break;
    }
    if (producer->kind != MirInstructionKind::Compute ||
        producer->operands.size() != 1 ||
        producer->operands.front().kind != MirOperandKind::Value ||
        producer->info.type != producer->operands.front().type ||
        !producer->localFailureSites.empty() ||
        !producer->definedFailure.empty()) {
      return nullptr;
    }
    consumer = producer;
    operand = body.findValue(producer->operands.front().value);
  }
  const std::optional<std::uint64_t> minimum =
      signedMinimumMagnitude(negation.info.type);
  const auto *magnitude = literal != nullptr && literal->literal
                              ? std::get_if<std::uint64_t>(&*literal->literal)
                              : nullptr;
  if (literal == nullptr || literal->kind != MirInstructionKind::Compute ||
      literal->operation != MirOperation::Literal || !literal->result ||
      operand == nullptr || *literal->result != operand->id ||
      literal->info.type != negation.operands.front().type ||
      !literal->localFailureSites.empty() || !literal->definedFailure.empty() ||
      !minimum || magnitude == nullptr || *magnitude != *minimum ||
      (literal->info.type != negation.info.type &&
       !integerLiteralCarrierCanRepresent(literal->info.type, *magnitude))) {
    return nullptr;
  }
  return literal;
}

[[nodiscard]] const MirInstruction *
fusedSignedMinimumNegation(const MirBody &body, const MirInstruction &carrier) {
  const auto ownsCarrier = [&](const MirInstruction &candidate) {
    const MirInstruction *literal = fusedSignedMinimumLiteral(body, candidate);
    if (literal == nullptr) {
      return false;
    }
    const MirValue *operand = body.findValue(candidate.operands.front().value);
    while (operand != nullptr) {
      const MirInstruction *producer = definitionFor(body, operand->id);
      if (producer == nullptr) {
        return false;
      }
      if (producer == &carrier) {
        return true;
      }
      if (producer == literal ||
          producer->operation != MirOperation::Identity ||
          producer->operands.size() != 1 ||
          producer->operands.front().kind != MirOperandKind::Value) {
        return false;
      }
      operand = body.findValue(producer->operands.front().value);
    }
    return false;
  };
  // Every link of a fused chain has exactly one use, at operand zero of the
  // next link, so at most one negation can own a carrier: the first
  // non-Identity reached by following those uses forward. Confirm it with the
  // negation's own chain. Searching every negation instead would make each
  // query cost the whole body.
  const MirInstruction *current = &carrier;
  for (std::size_t depth = 0; depth <= body.values.size(); ++depth) {
    if (!current->result) {
      return nullptr;
    }
    const std::vector<MirValueUse> &uses = body.usesOf(*current->result);
    if (uses.size() != 1 ||
        uses.front().kind != MirValueUseKind::InstructionOperand ||
        uses.front().operandIndex != 0) {
      return nullptr;
    }
    const MirBlock *block = body.findBlock(uses.front().block);
    const auto consumer =
        block == nullptr
            ? std::vector<MirInstruction>::const_iterator{}
            : std::find_if(block->instructions.begin(),
                           block->instructions.end(),
                           [&](const MirInstruction &instruction) {
                             return instruction.id == uses.front().instruction;
                           });
    if (block == nullptr || consumer == block->instructions.end()) {
      break;
    }
    if (consumer->operation != MirOperation::Identity) {
      return ownsCarrier(*consumer) ? &*consumer : nullptr;
    }
    current = &*consumer;
  }
  // The use index did not locate a consumer; search every negation.
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &candidate : block.instructions) {
      if (ownsCarrier(candidate)) {
        return &candidate;
      }
    }
  }
  return nullptr;
}

const MirInstruction *definitionFor(const MirBody &body, MirValueId valueId) {
  const MirValue *value = body.findValue(valueId);
  const MirBlock *block =
      value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
  if (block == nullptr) {
    return nullptr;
  }
  if (const auto indexed = indexedInstruction(body, *block, value->definition))
    return *indexed;
  const auto found =
      std::find_if(block->instructions.begin(), block->instructions.end(),
                   [&](const MirInstruction &instruction) {
                     return instruction.id == value->definition;
                   });
  return found == block->instructions.end() ? nullptr : &*found;
}

std::optional<MirPlaceId> borrowSourceForPlace(const MirBody &body,
                                               MirPlaceId placeId,
                                               std::size_t depth) {
  if (depth > body.places.size() + body.values.size() + body.loans.size()) {
    return std::nullopt;
  }
  const MirPlace *place = body.findPlace(placeId);
  if (place == nullptr) {
    return std::nullopt;
  }
  if (place->root == MirPlaceRootKind::Loan) {
    const MirLoan *loan = body.findLoan(place->loan);
    return loan == nullptr ? std::nullopt
                           : std::optional<MirPlaceId>{loan->source};
  }
  if (place->root == MirPlaceRootKind::Value) {
    const std::optional<MirPlaceId> source =
        borrowSourceForValue(body, place->value, depth + 1);
    return source ? source : std::optional<MirPlaceId>{placeId};
  }
  if (place->root == MirPlaceRootKind::Binding) {
    // Each lane of a formal pack is its own source, even when other lanes
    // of the same grouped binding carry entry loans too.
    if (place->projections.size() == 1 &&
        place->projections.front().kind == MirProjectionKind::PackElement &&
        std::any_of(body.loans.begin(), body.loans.end(),
                    [&](const MirLoan &loan) {
                      return loan.entry && loan.source == placeId;
                    }))
      return placeId;
    const MirLoan *carrier = nullptr;
    for (const MirLoan &loan : body.loans) {
      if (std::find(loan.carriers.begin(), loan.carriers.end(),
                    place->binding) == loan.carriers.end()) {
        continue;
      }
      if (carrier != nullptr && carrier->source != loan.source) {
        return std::nullopt;
      }
      carrier = &loan;
    }
    if (carrier != nullptr) {
      return carrier->source;
    }
  }
  // A by-reference capture has an environment slot rather than a binding
  // carrier. Only its exact whole referent resolves to the slot's entry loan;
  // fields and elements must retain their selected-place identity.
  if (place->root == MirPlaceRootKind::Symbol && place->capture != 0 &&
      place->projections.size() == 1 &&
      place->projections.front().kind == MirProjectionKind::Dereference) {
    for (const auto &loan : body.loans) {
      const auto *slot = body.findPlace(loan.source);
      if (loan.entry && loan.kind == MirLoanKind::Parameter && !loan.parent &&
          slot && slot->root == MirPlaceRootKind::Symbol &&
          slot->symbol == place->symbol && slot->capture == place->capture &&
          slot->projections.empty() &&
          slot->type.kind == SemanticType::Reference &&
          slot->type.arguments.size() == 1 &&
          slot->type.arguments.front() == place->type)
        return slot->id;
    }
  }
  return placeId;
}

std::optional<MirPlaceId> borrowSourceForOperand(const MirBody &body,
                                                 const MirOperand &operand,
                                                 std::size_t depth) {
  switch (operand.kind) {
  case MirOperandKind::Loan: {
    const MirLoan *loan = body.findLoan(operand.loan);
    return loan == nullptr ? std::nullopt
                           : std::optional<MirPlaceId>{loan->source};
  }
  case MirOperandKind::BorrowRead:
  case MirOperandKind::BorrowWrite: {
    // An explicit reference to a whole by-value binding names that object's
    // address, even when its contents retain several independent owners.
    // Receiver operands carry the object type; reference argument operands
    // carry reference-to-object. Both are physical borrows of this binding.
    // Reference bindings and projected/indirect places still need the
    // ordinary alias reconstruction below.
    const auto *place = body.findPlace(operand.place);
    if (place && place->root == MirPlaceRootKind::Binding &&
        place->projections.empty() &&
        place->type.kind != SemanticType::Reference &&
        (operand.type == place->type ||
         (operand.type.kind == SemanticType::Reference &&
          operand.type.arguments.size() == 1 &&
          operand.type.arguments.front() == place->type)))
      return place->id;
    return borrowSourceForPlace(body, operand.place, depth + 1);
  }
  case MirOperandKind::Address:
  case MirOperandKind::Copy:
  case MirOperandKind::Move:
    return borrowSourceForPlace(body, operand.place, depth + 1);
  case MirOperandKind::Value:
    return borrowSourceForValue(body, operand.value, depth + 1);
  case MirOperandKind::Constant:
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<MirPlaceId> borrowSourceForValue(const MirBody &body,
                                               MirValueId valueId,
                                               std::size_t depth) {
  if (depth > body.places.size() + body.values.size() + body.loans.size()) {
    return std::nullopt;
  }
  const MirInstruction *definition = definitionFor(body, valueId);
  if (definition == nullptr) {
    return std::nullopt;
  }
  if (definition->loan) {
    const MirLoan *loan = body.findLoan(*definition->loan);
    if (loan != nullptr) {
      return loan->source;
    }
  }
  if (definition->operands.size() == 1) {
    return borrowSourceForOperand(body, definition->operands.front(),
                                  depth + 1);
  }
  return std::nullopt;
}

const MirLoan *rawBorrowResultLoan(const MirBody &body,
                                   const MirInstruction &instruction) {
  const bool mutableBorrow =
      instruction.intrinsic == IntrinsicKind::RawBorrowMut ||
      instruction.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut;
  if ((!mutableBorrow && instruction.intrinsic != IntrinsicKind::RawBorrow &&
       instruction.intrinsic != IntrinsicKind::ObjectBorrowOwned) ||
      instruction.kind != MirInstructionKind::Call || !instruction.result ||
      instruction.functionTarget || instruction.receiver ||
      instruction.destination || instruction.operands.size() != 2 ||
      instruction.parameterTypes.size() != 2 ||
      instruction.unsafeOperation != UnsafeOperationKind::RawDereference ||
      !instruction.definedFailure.empty() ||
      !instruction.localFailureSites.empty() ||
      !instruction.lifecycle.empty() || !instruction.loan ||
      instruction.borrowOrigin != BorrowOriginKind::Argument ||
      instruction.borrowArgument != 1 || !instruction.borrowArguments.empty() ||
      !instruction.borrowFields.empty() || instruction.borrowPlace)
    return nullptr;
  const auto access =
      mutableBorrow ? AccessMode::Mutable : AccessMode::ReadOnly;
  const auto &pointer = instruction.operands[0];
  const auto &witness = instruction.operands[1];
  const auto *address = pointer.kind == MirOperandKind::Value
                            ? body.findValue(pointer.value)
                            : nullptr;
  const auto source = borrowSourceForOperand(body, witness);
  const auto *loan = body.findLoan(*instruction.loan);
  const auto *parent = witness.kind == MirOperandKind::Loan
                           ? body.findLoan(witness.loan)
                           : nullptr;
  if (!address || address->info.type != pointer.type ||
      pointer.type.kind != SemanticType::RawPointer ||
      pointer.type.arguments.size() != 1 ||
      pointer.type.arguments.front() == SemanticType::Void ||
      (mutableBorrow && pointer.type.pointerAccess != AccessMode::Mutable) ||
      instruction.parameterTypes[0] != pointer.type ||
      instruction.parameterTypes[1].kind != SemanticType::Reference ||
      instruction.parameterTypes[1].arguments.size() != 1 ||
      instruction.parameterTypes[1].referenceAccess != access ||
      witness.type != instruction.parameterTypes[1] ||
      instruction.info.type != pointer.type.arguments.front() ||
      instruction.info.category != ValueCategory::Place ||
      instruction.info.access != access || instruction.borrowAccess != access ||
      !source || !loan || loan->kind != MirLoanKind::CallResult ||
      loan->source != *source || loan->access != access ||
      loan->producedBy != instruction.hirValue || loan->entry ||
      loan->escapes || loan->lifecycleBound ||
      (witness.kind == MirOperandKind::Loan &&
       (!parent || (mutableBorrow && parent->access != AccessMode::Mutable))))
    return nullptr;
  return loan;
}

bool rawBorrowNamesWitness(const MirBody &body,
                           const MirInstruction &instruction) {
  const MirLoan *const loan = rawBorrowResultLoan(body, instruction);
  const auto &witness = instruction.operands[1];
  return loan &&
         (witness.kind != MirOperandKind::Loan || loan->parent == witness.loan);
}

bool ownedContentEntry(const MirBody &entryBody, const MirLoan &entryLoan,
                       const MirProgram *program) {
  std::vector<std::pair<const MirBody *, MirLoanId>> path;
  const auto prove = [&](const auto &self, const MirBody &body,
                         const MirLoan &loan) -> bool {
    const auto key = std::pair{&body, loan.id};
    if (std::find(path.begin(), path.end(), key) != path.end())
      return false;
    const auto *source = body.findPlace(loan.source);
    const bool receiver = source && source->root == MirPlaceRootKind::This &&
                          source->type.kind == SemanticType::Class;
    const bool parameter = source &&
                           source->root == MirPlaceRootKind::Binding &&
                           source->initiallyAvailable &&
                           source->type.kind == SemanticType::Reference &&
                           source->type.arguments.size() == 1;
    if ((!receiver && !parameter) || !source->projections.empty() ||
        loan.kind != MirLoanKind::Stored || !loan.entry || loan.escapes ||
        loan.access != AccessMode::ReadOnly || loan.parent ||
        loan.storedDependency || loan.lifecycleBound || loan.producedBy ||
        loan.storedField || loan.twoPhase || !loan.conditions.empty() ||
        !loan.designatedFields.empty() ||
        !loan.additionalDependencies.empty() ||
        std::find(loan.carriers.begin(), loan.carriers.end(),
                  source->binding) != loan.carriers.end())
      return false;
    const auto ownerAccess =
        receiver ? source->access : source->type.referenceAccess;
    const auto witnessType =
        receiver ? SemanticType::referenceTo(source->type, ownerAccess)
                 : source->type;
    const auto sameOwnerPlace = [&](MirPlaceId id) {
      const auto *place = body.findPlace(id);
      // A method called through a reference formal uses its dereferenced
      // place as the receiver, while the entry witness names the formal.
      // It may select an owned field below that checked dereference, just as
      // a method can select a field below `this`. No indexing or additional
      // dereference can acquire the root's content authority. Whole-program
      // checking below verifies the selected field's exact callee owner type.
      auto projectedKey = source->key;
      if (projectedKey && place && !place->projections.empty())
        for (auto part = place->projections.begin() + 1;
             part != place->projections.end(); ++part)
          projectedKey->projections.push_back(
              {.kind = PlaceProjectionKind::Field,
               .field = part->field,
               .selection = part->selection});
      const bool referenceReceiver =
          parameter && place && !place->foreignStorage &&
          place->root == MirPlaceRootKind::Binding &&
          place->binding == source->binding &&
          place->symbol == source->symbol && place->key &&
          (place->key == source->key || place->key == projectedKey) &&
          (place->access == AccessMode::ReadOnly ||
           ownerAccess == AccessMode::Mutable) &&
          !place->projections.empty() &&
          place->projections.front().kind == MirProjectionKind::Dereference &&
          (place->projections.size() != 1 ||
           place->type == source->type.arguments.front()) &&
          std::all_of(place->projections.begin() + 1, place->projections.end(),
                      [](const auto &part) {
                        return part.kind == MirProjectionKind::Field;
                      });
      return id == source->id || referenceReceiver ||
             (receiver && place && place->root == MirPlaceRootKind::This &&
              place->access == source->access &&
              std::all_of(place->projections.begin(), place->projections.end(),
                          [](const auto &part) {
                            return part.kind == MirProjectionKind::Field;
                          }));
    };
    path.push_back(key);
    bool proven = false;
    for (const auto &block : body.blocks)
      for (const auto &read : block.instructions) {
        if (read.tombstone ||
            !mirTypeMayHoldDependencies(read.info.type, read.info.traits))
          continue;
        const bool direct =
            read.intrinsic == IntrinsicKind::ObjectBorrowOwned ||
            read.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut;
        const bool viaReceiver =
            !direct && read.borrowOrigin == BorrowOriginKind::Receiver;
        const MirLoan *result = direct      ? rawBorrowResultLoan(body, read)
                                : read.loan ? body.findLoan(*read.loan)
                                            : nullptr;
        if (!direct &&
            (read.kind != MirInstructionKind::Call ||
             read.intrinsic != IntrinsicKind::None || !read.functionTarget ||
             read.dispatch != CallDispatch::Static || !read.result ||
             read.info.category != ValueCategory::Place ||
             read.info.access != read.borrowAccess ||
             (!viaReceiver &&
              read.borrowOrigin != BorrowOriginKind::Argument) ||
             (read.borrowAccess == AccessMode::Mutable &&
              ownerAccess != AccessMode::Mutable) ||
             !read.borrowArguments.empty() || !read.borrowFields.empty() ||
             (viaReceiver
                  ? !read.receiver
                  : read.borrowArgument >= read.operands.size() ||
                        read.borrowArgument >= read.parameterTypes.size() ||
                        (!receiver &&
                         read.parameterTypes[read.borrowArgument] !=
                             witnessType)) ||
             !result || result->kind != MirLoanKind::CallResult ||
             result->producedBy != read.hirValue || result->entry ||
             result->escapes || !sameOwnerPlace(result->source) ||
             result->access != read.borrowAccess || result->lifecycleBound ||
             !result->additionalDependencies.empty()))
          continue;
        const auto *shell = result ? body.findLoan(result->parent) : nullptr;
        const bool shellProof =
            receiver ? result && result->parent == 0 &&
                           sameOwnerPlace(result->source)
                     : shell && shell->entry &&
                           shell->kind == MirLoanKind::Parameter &&
                           shell->source == source->id &&
                           shell->access == ownerAccess &&
                           shell->storedDependency == loan.id;
        if (!result || !shellProof || result->storedDependency != loan.id ||
            (result->access == AccessMode::Mutable &&
             ownerAccess != AccessMode::Mutable))
          continue;
        if (direct) {
          proven = true;
          continue;
        }
        const auto &actualOperand =
            viaReceiver ? *read.receiver : read.operands[read.borrowArgument];
        // An ordinary method can stage its receiver before the call. Keep
        // that stage's physical field selection: alias recovery below is
        // deliberately allowed to collapse a reference back to its formal.
        const MirOperand *physicalOperand = &actualOperand;
        if (viaReceiver && parameter &&
            actualOperand.kind == MirOperandKind::Value) {
          const auto *stage = definitionFor(body, actualOperand.value);
          if (!stage || stage->tombstone ||
              stage->kind != MirInstructionKind::CallInput ||
              stage->result != actualOperand.value ||
              stage->callSite != read.callSite ||
              stage->callInputRole != MirCallInputRole::Receiver ||
              stage->operands.size() != 1 ||
              stage->info.type != actualOperand.type ||
              (stage->callInputKind != HirCallInputKind::ReadBorrow &&
               stage->callInputKind != HirCallInputKind::MutableBorrow))
            continue;
          physicalOperand = &stage->operands.front();
        }
        // Reconstructing a reference's alias may collapse its dereference to
        // the formal root. Check the physical receiver first so an unrelated
        // projection cannot borrow that root's contents authority.
        if (viaReceiver && parameter &&
            (physicalOperand->kind == MirOperandKind::BorrowRead ||
             physicalOperand->kind == MirOperandKind::BorrowWrite) &&
            !sameOwnerPlace(physicalOperand->place))
          continue;
        const auto actual = borrowSourceForOperand(body, actualOperand);
        if (!actual || !sameOwnerPlace(*actual))
          continue;
        // Body checking establishes the local edge shape. Whole-program
        // checking must additionally reach an actual primitive in source MIR;
        // a recursive cycle or an external declaration grants no authority.
        if (!program) {
          proven = true;
          continue;
        }
        const auto *callee =
            program->findFunctionInstance(*read.functionTarget);
        if (!callee || !program->definedFunction(*callee) ||
            callee->returnBorrowOrigin != read.borrowOrigin ||
            (!viaReceiver &&
             callee->returnBorrowParameter != read.borrowArgument) ||
            !callee->returnBorrowParameters.empty() ||
            !callee->returnBorrowFields.empty() ||
            callee->returnType !=
                SemanticType::referenceTo(read.info.type, read.borrowAccess) ||
            callee->parameterTypes != read.parameterTypes ||
            (!viaReceiver &&
             read.borrowArgument >= callee->parameterBindings.size()))
          continue;
        if (viaReceiver) {
          const auto *owner = callee->owner
                                  ? program->findClassInstance(*callee->owner)
                                  : nullptr;
          const auto *actualPlace = body.findPlace(*actual);
          // Alias recovery can erase the checked field selection. The physical
          // receiver retains its type and was checked against this owner above.
          if (parameter &&
              (physicalOperand->kind == MirOperandKind::BorrowRead ||
               physicalOperand->kind == MirOperandKind::BorrowWrite))
            actualPlace = body.findPlace(physicalOperand->place);
          if (!owner || callee->staticMember ||
              (receiverAllowsMutation(callee->receiverMutability) &&
               ownerAccess != AccessMode::Mutable) ||
              !actualPlace ||
              (parameter && actualPlace->id == source->id
                   ? source->type.arguments.front() != owner->type ||
                         actualOperand.type != owner->type
                   : actualPlace->type != owner->type))
            continue;
        }
        if (program->checkedPackageDefinition(callee->id)) {
          proven |= readsOwnedContents(
              *program, *callee,
              viaReceiver ? std::nullopt : std::optional{read.borrowArgument});
          continue;
        }
        for (const auto &contents : callee->body.loans) {
          const auto *formal = callee->body.findPlace(contents.source);
          if (formal &&
              (viaReceiver
                   ? formal->root == MirPlaceRootKind::This
                   : formal->root == MirPlaceRootKind::Binding &&
                         formal->binding ==
                             callee->parameterBindings[read.borrowArgument]) &&
              self(self, callee->body, contents))
            proven = true;
        }
      }
    path.pop_back();
    return proven;
  };
  return prove(prove, entryBody, entryLoan);
}

bool readsOwnedContents(const MirProgram &program,
                        const MirFunctionInstance &function,
                        std::optional<std::size_t> parameter) {
  if (program.checkedPackageDefinition(function.id)) {
    const auto answers =
        BodyAnswers::read(program.checkedPackageRetention(function.id));
    return answers &&
           std::ranges::find(answers->owned, parameter ? *parameter + 1 : 0) !=
               answers->owned.end();
  }
  const auto &body = function.body;
  return std::ranges::any_of(body.loans, [&](const auto &entry) {
    const auto *formal = body.findPlace(entry.source);
    return formal &&
           (parameter
                ? formal->root == MirPlaceRootKind::Binding &&
                      *parameter < function.parameterBindings.size() &&
                      formal->binding == function.parameterBindings[*parameter]
                : formal->root == MirPlaceRootKind::This) &&
           ownedContentEntry(body, entry, &program);
  });
}

const MirInstruction *callResultReferenceAliases(const MirBody &body,
                                                 const MirLoan &loan,
                                                 const MirBlock &consumer,
                                                 std::size_t consumerPosition) {
  if (loan.kind != MirLoanKind::CallResult || loan.entry || loan.escapes ||
      loan.carriers.empty() || loan.producedBy == 0 ||
      consumerPosition > consumer.instructions.size())
    return nullptr;
  const MirInstruction *producer = nullptr;
  const MirBlock *producerBlock = nullptr;
  std::size_t producerPosition = 0;
  for (const auto &block : body.blocks)
    for (std::size_t position = 0; position < block.instructions.size();
         ++position) {
      const auto &instruction = block.instructions[position];
      if (instruction.loan != loan.id ||
          instruction.kind == MirInstructionKind::EndBorrow ||
          instruction.kind == MirInstructionKind::ActivateBorrow)
        continue;
      if (producer || instruction.kind != MirInstructionKind::Call ||
          !instruction.result || instruction.hirValue != loan.producedBy ||
          instruction.info.category != ValueCategory::Place ||
          instruction.info.access != loan.access ||
          instruction.borrowAccess != loan.access)
        return nullptr;
      producer = &instruction;
      producerBlock = &block;
      producerPosition = position;
    }
  if (!producer)
    return nullptr;
  const auto precedes = [&](const MirBlock &first, std::size_t firstPosition,
                            const MirBlock &second,
                            std::size_t secondPosition) {
    if (first.id == second.id)
      return firstPosition < secondPosition;
    const auto dominance = computeMirDominance(body);
    return dominance && dominance->dominates(first.id, second.id);
  };
  std::unordered_set<HirBindingId> seen;
  for (const auto binding : loan.carriers) {
    if (!binding || !seen.insert(binding).second)
      return nullptr;
    const MirPlace *root = nullptr;
    for (const auto &place : body.places)
      if (place.root == MirPlaceRootKind::Binding && place.binding == binding &&
          place.projections.empty()) {
        if (root)
          return nullptr;
        root = &place;
      }
    if (!root || root->initiallyAvailable ||
        root->type.kind != SemanticType::Reference ||
        root->type.arguments.size() != 1 ||
        root->type.arguments.front() != producer->info.type ||
        (root->type.referenceAccess == AccessMode::Mutable &&
         loan.access != AccessMode::Mutable))
      return nullptr;
    const auto exposesStorage = [&](const MirOperand &operand) {
      const auto *place = body.findPlace(operand.place);
      return place && place->root == MirPlaceRootKind::Binding &&
             place->binding == binding && place->projections.empty();
    };
    const MirInstruction *initializer = nullptr;
    const MirBlock *initialBlock = nullptr;
    std::size_t initialPosition = 0;
    for (const auto &block : body.blocks) {
      if ((block.terminator.value && exposesStorage(*block.terminator.value)) ||
          std::any_of(block.terminator.targetArguments.begin(),
                      block.terminator.targetArguments.end(), exposesStorage) ||
          std::any_of(block.terminator.elseArguments.begin(),
                      block.terminator.elseArguments.end(), exposesStorage) ||
          std::any_of(
              block.terminator.switchTargets.begin(),
              block.terminator.switchTargets.end(), [&](const auto &target) {
                return std::any_of(target.arguments.begin(),
                                   target.arguments.end(), exposesStorage);
              }))
        return nullptr;
      for (std::size_t position = 0; position < block.instructions.size();
           ++position) {
        const auto &instruction = block.instructions[position];
        if ((instruction.receiver && exposesStorage(*instruction.receiver)) ||
            std::any_of(instruction.operands.begin(),
                        instruction.operands.end(), exposesStorage))
          return nullptr;
        const auto *destination = instruction.destination
                                      ? body.findPlace(*instruction.destination)
                                      : nullptr;
        if (!destination || destination->root != MirPlaceRootKind::Binding ||
            destination->binding != binding ||
            !destination->projections.empty())
          continue;
        if (initializer || instruction.kind != MirInstructionKind::Initialize ||
            instruction.operands.size() != 1 ||
            instruction.operands.front().kind != MirOperandKind::Loan ||
            instruction.operands.front().loan != loan.id ||
            instruction.operands.front().value != 0 ||
            instruction.operands.front().type != root->type.arguments.front())
          return nullptr;
        // A lowered reference initializer may publish its runtime address
        // explicitly. It must be the very same unprojected CallResult, never
        // another carrier or a selected subobject with the same owner loan.
        if (instruction.operands.front().place != 0) {
          const auto *referent =
              body.findPlace(instruction.operands.front().place);
          // Or the referent of another alias carrying this same result: an
          // alias of an alias names the same address.
          const bool throughAlias =
              referent && referent->root == MirPlaceRootKind::Binding &&
              referent->binding != binding &&
              referent->projections.size() == 1 &&
              referent->projections.front().kind ==
                  MirProjectionKind::Dereference &&
              std::find(loan.carriers.begin(), loan.carriers.end(),
                        referent->binding) != loan.carriers.end() &&
              referent->type == producer->info.type;
          if (!referent ||
              (!throughAlias &&
               (referent->root != MirPlaceRootKind::Loan ||
                referent->loan != loan.id || !referent->projections.empty() ||
                referent->type != producer->info.type ||
                referent->access != loan.access)))
            return nullptr;
        }
        initializer = &instruction;
        initialBlock = &block;
        initialPosition = position;
      }
    }
    if (!initializer ||
        !precedes(*producerBlock, producerPosition, *initialBlock,
                  initialPosition) ||
        !precedes(*initialBlock, initialPosition, consumer, consumerPosition))
      return nullptr;
  }
  return producer;
}

bool restoredReferenceReturnWitness(const MirBody &body, const MirLoan &loan) {
  const auto *witness = body.findLoan(loan.storedDependency);
  const auto *source = witness ? body.findPlace(witness->source) : nullptr;
  return witness && source && !loan.lifecycleBound &&
         loan.additionalDependencies.empty() && loan.parent == witness->id &&
         witness->kind == MirLoanKind::Parameter && witness->entry &&
         !witness->escapes && !witness->lifecycleBound &&
         witness->additionalDependencies.empty() && witness->parent == 0 &&
         witness->storedDependency == 0 && loan.source == witness->source &&
         loan.access == witness->access && loan.designatedFields.empty() &&
         witness->designatedFields.empty() &&
         source->root == MirPlaceRootKind::Binding &&
         source->projections.empty() && source->initiallyAvailable &&
         source->type.kind == SemanticType::Reference &&
         source->type.arguments.size() == 1 &&
         source->type.referenceAccess == witness->access &&
         witness->carriers == std::vector<HirBindingId>{source->binding} &&
         restoredBorrowAuthority(body, loan);
}

bool restoredReferenceReturnAliases(const MirBody &body, const MirLoan &loan,
                                    const MirBlock &consumer,
                                    std::size_t consumerPosition) {
  return restoredReferenceReturnWitness(body, loan) &&
         callResultReferenceAliases(body, loan, consumer, consumerPosition);
}

const MirInstruction *restoredBorrowAuthority(const MirBody &body,
                                              const MirLoan &loan) {
  const auto *witness = body.findLoan(loan.storedDependency);
  if (!witness || witness->id == loan.id ||
      (loan.access == AccessMode::Mutable &&
       witness->access != AccessMode::Mutable))
    return nullptr;
  std::unordered_set<MirLoanId> visiting;
  const auto trace = [&](const auto &self,
                         const MirLoan &current) -> const MirInstruction * {
    if (!visiting.insert(current.id).second ||
        current.storedDependency != witness->id)
      return nullptr;
    const MirInstruction *producer = nullptr;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.loan == current.id &&
            (instruction.kind == MirInstructionKind::Call ||
             instruction.kind == MirInstructionKind::Borrow)) {
          if (producer)
            return nullptr;
          producer = &instruction;
        }
    if (producer && producer->kind == MirInstructionKind::Call &&
        producer->restoresReferenceResult &&
        producer->borrowOrigin == BorrowOriginKind::Argument &&
        producer->borrowArgument < producer->operands.size() &&
        producer->borrowArgument < producer->parameterTypes.size() &&
        producer->parameterTypes[producer->borrowArgument].kind ==
            SemanticType::Reference &&
        current.kind == MirLoanKind::CallResult && !current.entry &&
        !current.escapes && current.parent == witness->id &&
        current.producedBy == producer->hirValue &&
        current.source == witness->source &&
        borrowSourceForOperand(body,
                               producer->operands[producer->borrowArgument]) ==
            witness->source)
      return producer;
    if (producer && producer->kind == MirInstructionKind::Borrow &&
        producer->operands.size() == 1 &&
        producer->operands.front().kind == MirOperandKind::Loan) {
      const auto *input = body.findLoan(producer->operands.front().loan);
      if (input && input->source == current.source &&
          (current.access == AccessMode::ReadOnly ||
           input->access == AccessMode::Mutable))
        if (const auto *authority = self(self, *input))
          return authority;
    }
    const auto *parent = body.findLoan(current.parent);
    return parent && parent->id != witness->id ? self(self, *parent) : nullptr;
  };
  return trace(trace, loan);
}

const MirLoan *erasedReferenceResultLoan(const MirProgram &program,
                                         const MirBody &body,
                                         const MirInstruction &instruction) {
  const bool restoring =
      instruction.intrinsic == IntrinsicKind::RestoreReference ||
      instruction.intrinsic == IntrinsicKind::RestoreReferenceMut;
  const bool erasing =
      instruction.intrinsic == IntrinsicKind::EraseReference ||
      instruction.intrinsic == IntrinsicKind::EraseReferenceMut;
  const auto access =
      instruction.intrinsic == IntrinsicKind::EraseReferenceMut ||
              instruction.intrinsic == IntrinsicKind::RestoreReferenceMut
          ? AccessMode::Mutable
          : AccessMode::ReadOnly;
  if ((!restoring && !erasing) ||
      instruction.kind != MirInstructionKind::Call || !instruction.result ||
      !instruction.loan || instruction.functionTarget || instruction.receiver ||
      instruction.destination || instruction.operands.size() != 1 ||
      instruction.parameterTypes.size() != 1 ||
      instruction.parameterTypes.front().kind != SemanticType::Reference ||
      instruction.parameterTypes.front().arguments.size() != 1 ||
      instruction.parameterTypes.front().referenceAccess != access ||
      instruction.operands.front().type != instruction.parameterTypes.front() ||
      instruction.info.category != ValueCategory::Place ||
      instruction.info.access != access ||
      instruction.borrowOrigin != BorrowOriginKind::Argument ||
      instruction.borrowArgument != 0 || instruction.borrowAccess != access ||
      !instruction.borrowArguments.empty() ||
      !instruction.borrowFields.empty() || instruction.borrowPlace ||
      !instruction.definedFailure.empty() ||
      !instruction.localFailureSites.empty() ||
      instruction.unsafeOperation !=
          (restoring ? UnsafeOperationKind::ErasedReferenceRestore
                     : UnsafeOperationKind::None))
    return nullptr;
  const auto &opaque =
      restoring ? instruction.parameterTypes.front().arguments.front()
                : instruction.info.type;
  const bool exactOpaque =
      opaque.kind == SemanticType::Class && opaque.arguments.empty() &&
      std::any_of(program.classInstances().begin(),
                  program.classInstances().end(), [&](const auto &owner) {
                    return owner.type == opaque &&
                           owner.compilerCapability ==
                               CompilerCapabilityTypeKind::ErasedObject;
                  });
  const auto source =
      borrowSourceForOperand(body, instruction.operands.front());
  const auto *loan = body.findLoan(*instruction.loan);
  if (!exactOpaque || !source || !loan ||
      loan->kind != MirLoanKind::CallResult || loan->source != *source ||
      loan->access != access || loan->producedBy != instruction.hirValue ||
      loan->entry || loan->escapes || loan->lifecycleBound)
    return nullptr;
  return loan;
}

const SemanticType *functionPointerSignature(const MirProgram &program,
                                             const SemanticType &type) {
  if (type.kind != SemanticType::Class || type.arguments.size() != 1 ||
      !type.valueArguments.empty())
    return nullptr;
  const auto owner = program.findClassByType(type);
  if (owner == program.classInstances().end() ||
      owner->compilerCapability != CompilerCapabilityTypeKind::FunctionPointer)
    return nullptr;
  const auto &signature = type.arguments.front();
  return signature.kind == SemanticType::FunctionSignature &&
                 !signature.arguments.empty() &&
                 signature.signatureReceiver == ReceiverMutability::ReadOnly
             ? &signature
             : nullptr;
}

// A signature whose result is a reference carries a result-origin contract:
// exactly one reference parameter of the result's access owns the result. A
// reference to an erased object is a weak candidate, considered only when no
// typed reference parameter is eligible (semantics applies the same rule).
std::optional<std::size_t>
functionPointerSignatureOrigin(const MirProgram &program,
                               const SemanticType &signature) {
  if (signature.kind != SemanticType::FunctionSignature ||
      signature.arguments.empty() ||
      signature.arguments.front().kind != SemanticType::Reference)
    return std::nullopt;
  const AccessMode access = signature.arguments.front().referenceAccess;
  std::vector<SemanticType> parameters;
  for (const auto &parameter : std::span(signature.arguments).subspan(1))
    SemanticType::appendExpandedArgument(parameters, parameter);
  const auto erased = [&](const SemanticType &parameter) {
    return parameter.arguments.size() == 1 &&
           std::any_of(program.classInstances().begin(),
                       program.classInstances().end(), [&](const auto &owner) {
                         return owner.type == parameter.arguments.front() &&
                                owner.compilerCapability ==
                                    CompilerCapabilityTypeKind::ErasedObject;
                       });
  };
  const auto eligible = [&](const SemanticType &parameter) {
    return parameter.kind == SemanticType::Reference &&
           parameter.referenceAccess == access;
  };
  const bool typedCandidate = std::any_of(
      parameters.begin(), parameters.end(), [&](const SemanticType &parameter) {
        return eligible(parameter) && !erased(parameter);
      });
  std::optional<std::size_t> origin;
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const SemanticType &parameter = parameters[index];
    if (!eligible(parameter) || (typedCandidate && erased(parameter)))
      continue;
    if (origin)
      return std::nullopt;
    origin = index;
  }
  return origin;
}

bool callerTextResult(const MirBody &body, const MirInstruction &call) {
  if (call.kind != MirInstructionKind::Call || call.loan || call.borrowPlace ||
      call.info.category != ValueCategory::Value ||
      call.borrowAccess != AccessMode::ReadOnly ||
      !textFieldResult(call.info.type, call.borrowOrigin, call.borrowArgument,
                       call.borrowFields))
    return false;
  const bool receiver = call.borrowOrigin == BorrowOriginKind::Receiver;
  if (receiver ? !call.receiver : call.borrowArgument >= call.operands.size())
    return false;
  const MirOperand *held =
      receiver ? &*call.receiver : &call.operands[call.borrowArgument];
  if (held->kind == MirOperandKind::Value) {
    const MirInstruction *input = definitionFor(body, held->value);
    if (!input || input->kind != MirInstructionKind::CallInput ||
        input->callSite != call.callSite || input->operands.size() != 1)
      return false;
    held = &input->operands.front();
  }
  if (held->kind == MirOperandKind::Value)
    return false;
  const MirLoan *loan =
      held->kind == MirOperandKind::Loan ? body.findLoan(held->loan) : nullptr;
  const MirPlace *place = body.findPlace(loan ? loan->source : held->place);
  if (!place || place->capture)
    return false;
  // Only the formal reference itself may be followed: another reference could
  // lead to an object that is not the caller's.
  std::span<const MirPlaceProjection> path = place->projections;
  if (place->root == MirPlaceRootKind::Binding) {
    if (!place->initiallyAvailable)
      return false;
    if (!path.empty() && path.front().kind == MirProjectionKind::Dereference)
      path = path.subspan(1);
  } else if (place->root != MirPlaceRootKind::This) {
    return false;
  }
  return std::ranges::all_of(path, [](const auto &part) {
    return part.kind == MirProjectionKind::Field;
  });
}

bool overrideKeepsRootBorrow(const MirFunctionInstance &target,
                             const MirFunctionInstance &root) {
  if (root.returnBorrowAccess != target.returnBorrowAccess)
    return false;
  if (target.returnBorrowOrigin == BorrowOriginKind::None &&
      root.returnBorrowOrigin == BorrowOriginKind::Receiver)
    return root.returnBorrowAccess == AccessMode::ReadOnly &&
           root.returnType.kind == SemanticType::StringView;
  if (root.returnBorrowOrigin != target.returnBorrowOrigin)
    return false;
  if (root.returnBorrowOrigin != BorrowOriginKind::Argument)
    return root.returnBorrowParameter == target.returnBorrowParameter &&
           root.returnBorrowParameters == target.returnBorrowParameters;
  const auto kept = [&](std::size_t supplier) {
    return supplier == root.returnBorrowParameter ||
           std::ranges::find(root.returnBorrowParameters, supplier) !=
               root.returnBorrowParameters.end();
  };
  return kept(target.returnBorrowParameter) &&
         std::ranges::all_of(target.returnBorrowParameters, kept);
}

bool textFieldResult(const SemanticType &returnType, BorrowOriginKind origin,
                     std::size_t parameter,
                     std::span<const BorrowedFieldOrigin> fields) {
  if ((returnType.kind != SemanticType::StringView &&
       returnType.kind != SemanticType::CString) ||
      fields.size() != 1)
    return false;
  const BorrowedFieldOrigin &mapping = fields.front();
  return mapping.resultFields.empty() && mapping.sourceFields.size() == 1 &&
         mapping.resultConditions.empty() && mapping.sourceConditions.empty() &&
         mapping.access == AccessMode::ReadOnly && mapping.origin == origin &&
         mapping.parameter == parameter &&
         (origin == BorrowOriginKind::Receiver ||
          origin == BorrowOriginKind::Argument);
}

std::optional<MirReturnOriginFormal>
returnOriginFormal(std::span<const SemanticType> parameterTypes,
                   std::span<const HirBindingId> parameterBindings,
                   std::size_t expandedIndex) {
  if (expandedIndex >= parameterTypes.size() || parameterBindings.empty())
    return std::nullopt;
  // One binding per declared formal: the final one groups a concrete pack's
  // lanes, so a later expanded position names its element.
  if (parameterBindings.size() < parameterTypes.size() &&
      expandedIndex + 1 >= parameterBindings.size())
    return MirReturnOriginFormal{
        .binding = parameterBindings.back(),
        .elementWithinBinding = expandedIndex - (parameterBindings.size() - 1)};
  if (expandedIndex >= parameterBindings.size()) {
    return std::nullopt;
  }
  const HirBindingId binding = parameterBindings[expandedIndex];
  std::size_t first = expandedIndex;
  while (first > 0 && parameterBindings[first - 1] == binding) {
    --first;
  }
  return MirReturnOriginFormal{.binding = binding,
                               .elementWithinBinding = expandedIndex - first};
}

// RFC 0004: a signature type erases its regions, so under signature
// contracts a read-only reference result borrows every eligible read-only
// reference parameter when there are several (a shared higher-ranked region).
std::vector<std::size_t>
functionPointerSignatureOrigins(const MirProgram &program,
                                const SemanticType &signature) {
  if (signature.kind != SemanticType::FunctionSignature ||
      signature.arguments.empty() ||
      signature.arguments.front().kind != SemanticType::Reference ||
      signature.arguments.front().referenceAccess != AccessMode::ReadOnly)
    return {};
  std::vector<SemanticType> parameters;
  for (const auto &parameter : std::span(signature.arguments).subspan(1))
    SemanticType::appendExpandedArgument(parameters, parameter);
  const auto erased = [&](const SemanticType &parameter) {
    return parameter.arguments.size() == 1 &&
           std::any_of(program.classInstances().begin(),
                       program.classInstances().end(), [&](const auto &owner) {
                         return owner.type == parameter.arguments.front() &&
                                owner.compilerCapability ==
                                    CompilerCapabilityTypeKind::ErasedObject;
                       });
  };
  const auto readOnly = [](const SemanticType &parameter) {
    return parameter.kind == SemanticType::Reference &&
           parameter.referenceAccess == AccessMode::ReadOnly;
  };
  const bool typed =
      std::any_of(parameters.begin(), parameters.end(),
                  [&](const auto &p) { return readOnly(p) && !erased(p); });
  std::vector<std::size_t> origins;
  for (std::size_t index = 0; index < parameters.size(); ++index)
    if (readOnly(parameters[index]) && !(typed && erased(parameters[index])))
      origins.push_back(index);
  if (origins.size() < 2)
    origins.clear();
  return origins;
}

bool functionPointerOperation(const MirProgram &program,
                              const MirInstruction &instruction) {
  const bool forming =
      instruction.intrinsic == IntrinsicKind::FunctionPointerFromItem;
  if ((!forming &&
       instruction.intrinsic != IntrinsicKind::FunctionPointerInvoke) ||
      instruction.kind != MirInstructionKind::Call ||
      instruction.functionTarget || instruction.lambdaTarget ||
      instruction.constructorTarget || instruction.bodyTarget ||
      instruction.receiver || instruction.destination ||
      instruction.unsafeOperation != UnsafeOperationKind::None ||
      instruction.dispatch != CallDispatch::Static ||
      !instruction.borrowFields.empty() || instruction.borrowPlace ||
      instruction.parameterTypes.size() != instruction.operands.size())
    return false;
  const SemanticType *signature = nullptr;
  if (forming) {
    signature = functionPointerSignature(program, instruction.info.type);
    if (!instruction.result || !signature || instruction.operands.size() != 1 ||
        instruction.loan ||
        instruction.borrowOrigin != BorrowOriginKind::None ||
        instruction.functionPointerFunctionTarget.has_value() ==
            instruction.functionPointerLambdaTarget.has_value() ||
        !instruction.definedFailure.empty() ||
        !instruction.localFailureSites.empty())
      return false;
  } else {
    if (instruction.parameterTypes.empty() ||
        instruction.functionPointerFunctionTarget ||
        instruction.functionPointerLambdaTarget)
      return false;
    const auto &receiver = instruction.parameterTypes.front();
    if (receiver.kind != SemanticType::Reference ||
        receiver.arguments.size() != 1 ||
        receiver.referenceAccess != AccessMode::ReadOnly)
      return false;
    signature = functionPointerSignature(program, receiver.arguments.front());
    if (!signature || instruction.info.traits.containsBorrowedState ||
        instruction.definedFailure.propagation !=
            FailurePropagationKind::Callable)
      return false;
  }
  std::vector<SemanticType> parameters;
  for (const auto &parameter : std::span(signature->arguments).subspan(1))
    SemanticType::appendExpandedArgument(parameters, parameter);
  const SemanticType &result = signature->arguments.front();
  const std::vector<std::size_t> origins =
      functionPointerSignatureOrigins(program, *signature);
  const std::optional<std::size_t> origin =
      origins.empty() ? functionPointerSignatureOrigin(program, *signature)
                      : std::optional<std::size_t>(origins.front());
  if (result.kind == SemanticType::Reference && !origin)
    return false;
  std::vector<std::size_t> expectedArguments;
  for (const std::size_t index : origins)
    expectedArguments.push_back(index + 1);
  if (instruction.borrowArguments != expectedArguments &&
      !(forming && instruction.borrowArguments.empty()))
    return false;
  if (!forming) {
    // The invocation result borrows the origin argument (operand 0 is the
    // pointer itself); an owned result borrows nothing.
    if (result.kind == SemanticType::Reference) {
      if (result.arguments.size() != 1 ||
          instruction.info.type != result.arguments.front() ||
          instruction.borrowOrigin != BorrowOriginKind::Argument ||
          instruction.borrowArgument != *origin + 1 ||
          instruction.borrowAccess != result.referenceAccess)
        return false;
    } else if (instruction.info.type != result ||
               instruction.borrowOrigin != BorrowOriginKind::None ||
               instruction.loan) {
      return false;
    }
    return parameters ==
           std::vector<SemanticType>(instruction.parameterTypes.begin() + 1,
                                     instruction.parameterTypes.end());
  }
  const auto &targetType = instruction.parameterTypes.front();
  // The target's own result-origin contract names the signature's origin.
  const auto originMatches =
      [&](BorrowOriginKind targetOrigin, std::size_t targetParameter,
          AccessMode targetAccess,
          std::span<const std::size_t> targetSeveral = {}) {
        if (!origin)
          return targetOrigin == BorrowOriginKind::None;
        if (targetOrigin != BorrowOriginKind::Argument ||
            targetAccess != result.referenceAccess)
          return false;
        if (origins.empty())
          return targetParameter == *origin &&
                 std::all_of(
                     targetSeveral.begin(), targetSeveral.end(),
                     [&](std::size_t supplier) { return supplier == *origin; });
        // Under the union contract the target borrows any subset of them.
        const auto eligible = [&](std::size_t supplier) {
          return std::find(origins.begin(), origins.end(), supplier) !=
                 origins.end();
        };
        return targetSeveral.empty()
                   ? eligible(targetParameter)
                   : std::all_of(targetSeveral.begin(), targetSeveral.end(),
                                 eligible);
      };
  if (instruction.functionPointerFunctionTarget) {
    const auto *target = program.findFunctionInstance(
        *instruction.functionPointerFunctionTarget);
    return target && targetType.hasFunctionItemShape() &&
           targetType.functionId == target->declaration && !target->owner &&
           target->linkage == LanguageLinkage::Gti && !target->requiresUnsafe &&
           program.definedFunction(*target) &&
           originMatches(
               target->returnBorrowOrigin, target->returnBorrowParameter,
               target->returnBorrowAccess, target->returnBorrowParameters) &&
           !target->tracksCaller &&
           target->entryKind == ProgramEntryKind::None &&
           target->returnType == result && target->parameterTypes == parameters;
  }
  const auto *target =
      program.findLambda(*instruction.functionPointerLambdaTarget);
  return target && target->type == targetType && target->captureTypes.empty() &&
         target->capability == CallableInvocationCapability::Read &&
         originMatches(target->returnBorrowOrigin,
                       target->returnBorrowParameter,
                       target->returnBorrowAccess) &&
         target->returnType == result && target->parameterTypes == parameters;
}

const MirLoan *textAddressResultLoan(const MirBody &body,
                                     const MirInstruction &instruction,
                                     const MirProgram *program) {
  const bool counted =
      instruction.intrinsic == IntrinsicKind::TextViewFromAddress;
  const std::size_t witness = counted ? 2 : 1;
  if ((!counted &&
       instruction.intrinsic != IntrinsicKind::CStringFromAddress) ||
      instruction.kind != MirInstructionKind::Call || !instruction.result ||
      instruction.functionTarget || instruction.constructorTarget ||
      instruction.lambdaTarget || instruction.bodyTarget ||
      instruction.receiver || instruction.destination ||
      instruction.callableInvocation || instruction.callableBoundary ||
      !instruction.callableArguments.empty() ||
      instruction.dispatch != CallDispatch::Static ||
      instruction.operation != MirOperation::None ||
      instruction.operands.size() != witness + 1 ||
      instruction.parameterTypes.size() != witness + 1 ||
      instruction.unsafeOperation != UnsafeOperationKind::RawDereference ||
      !instruction.definedFailure.empty() ||
      !instruction.localFailureSites.empty() ||
      !instruction.safetyDischarges.empty() || !instruction.lifecycle.empty() ||
      !instruction.loan || instruction.callSite == 0 ||
      instruction.borrowOrigin != BorrowOriginKind::Argument ||
      instruction.borrowArgument != witness ||
      instruction.borrowAccess != AccessMode::ReadOnly ||
      !instruction.borrowArguments.empty() ||
      !instruction.borrowFields.empty() || instruction.borrowPlace ||
      instruction.info.type !=
          (counted ? SemanticType::StringView : SemanticType::CString) ||
      instruction.info.category != ValueCategory::Value ||
      instruction.info.access != AccessMode::ReadOnly)
    return nullptr;
  // No representation, failure, synchronization, lifecycle or future metadata
  // can acquire meaning merely by accompanying a valid carrier assertion.
  MirInstruction exact{.id = instruction.id,
                       .kind = MirInstructionKind::Call,
                       .hirValue = instruction.hirValue,
                       .hirStatement = instruction.hirStatement,
                       .callSite = instruction.callSite,
                       .unsafeOperation = UnsafeOperationKind::RawDereference,
                       .result = instruction.result,
                       .operands = instruction.operands,
                       .parameterTypes = instruction.parameterTypes,
                       .loan = instruction.loan,
                       .borrowOrigin = BorrowOriginKind::Argument,
                       .borrowArgument = witness,
                       .borrowAccess = AccessMode::ReadOnly,
                       .intrinsic = instruction.intrinsic,
                       .info = instruction.info};
  auto traits = semanticTraits(instruction.info.type);
  traits.ownership = OwnershipKind::Borrowed;
  traits.copyAssignable = false;
  traits.moveAssignable = false;
  traits.containsBorrowedState = true;
  traits.transferCapable = false;
  traits.shareCapable = false;
  // Body verification has no artifact table. It checks the source snapshot
  // and forwarding relation here; program verification and every backend
  // caller additionally require the canonical artifact-local caller anchor.
  bool exactShape = false;
  if (program) {
    exactShape = exactWithIntrinsicCallerContract(*program, instruction, exact);
  } else {
    if (const auto &contract = instruction.intrinsicCallContract; contract) {
      if (!contract->declaration() ||
          contract->snapshot() != body.placeDomain.snapshot ||
          contract->intrinsic() != instruction.intrinsic ||
          contract->neverReturns() || !contract->tracksCaller() ||
          !instruction.tracksCaller || !instruction.callerLocation ||
          !instruction.callerLocationSite ||
          instruction.forwardsCallerLocation != body.hasCallerLocation)
        return nullptr;
      exact.intrinsicCallContract = contract;
      exact.tracksCaller = instruction.tracksCaller;
      exact.callerLocation = instruction.callerLocation;
      exact.callerLocationSite = instruction.callerLocationSite;
      exact.forwardsCallerLocation = instruction.forwardsCallerLocation;
    }
    exactShape = instruction == exact;
  }
  if (!exactShape || instruction.info.traits != traits ||
      instruction.info.updateArithmeticType != UpdateArithmeticDomain{})
    return nullptr;
  for (std::size_t index = 0; index <= witness; ++index) {
    const auto &operand = instruction.operands[index];
    const auto *stage = operand.kind == MirOperandKind::Value
                            ? definitionFor(body, operand.value)
                            : nullptr;
    if (!stage || stage->kind != MirInstructionKind::CallInput ||
        stage->result != operand.value ||
        stage->callSite != instruction.callSite ||
        stage->callInputRole != MirCallInputRole::Argument ||
        stage->callInputIndex != index || stage->operands.size() != 1 ||
        stage->callInputKind != (index == witness ? HirCallInputKind::ReadBorrow
                                                  : HirCallInputKind::Value) ||
        stage->info.type != instruction.parameterTypes[index] ||
        operand.type != instruction.parameterTypes[index] || operand.place ||
        operand.loan || operand.literal)
      return nullptr;
  }
  if (instruction.parameterTypes.front() !=
          SemanticType::rawPointerTo(SemanticType::Char,
                                     AccessMode::ReadOnly) ||
      (counted && instruction.parameterTypes[1] != SemanticType::UInt64))
    return nullptr;
  const auto &owner = instruction.parameterTypes[witness];
  if (owner.kind != SemanticType::Reference || owner.arguments.size() != 1 ||
      owner.referenceAccess != AccessMode::ReadOnly)
    return nullptr;
  const auto source =
      borrowSourceForOperand(body, instruction.operands[witness]);
  const auto *loan = body.findLoan(*instruction.loan);
  if (!source || !loan || loan->source != *source ||
      (loan->kind != MirLoanKind::CallResult &&
       loan->kind != MirLoanKind::Stored) ||
      loan->access != AccessMode::ReadOnly ||
      loan->producedBy != instruction.hirValue || loan->entry ||
      loan->escapes || loan->lifecycleBound)
    return nullptr;
  return loan;
}

} // namespace lang::mir_detail
