// Draft RFC 0015, async slice 1: frame lowering and its final-form checks.
//
// An async function's body before lowering suspends with `Suspend`. Lowering
// keeps that body, blocks and identities intact and makes it the frame's
// resume body:
//
// - a new entry block loads the frame's state and dispatches
//   (`AsyncLoadState`, `ResumeDispatch`); state 0 continues at the original
//   entry, state k at the resume block of the k-th suspension;
// - each suspension block stores its state and returns (`AsyncStoreState`,
//   `SuspendReturn`), naming its resume block as the virtual successor;
// - each `Return` publishes the result into the frame (`AsyncComplete`);
// - each `PropagateFailure` contains the failure (`ContainFailure`).
//
// The virtual CFG those terminators present is the CFG before lowering, so
// every ownership, loan and dominance proof applies to the resume body
// unchanged. What the virtual CFG cannot show is storage: a resume function
// returns at a suspension, so whatever is live across it must live in the
// frame. That residency is the frame's slot table, which this file derives
// and, independently of the record, re-derives to verify.
#include "gti/mir.h"
#include "gti/mir_editor.h"
#include "gti/mir_verifier.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lang {
namespace mir_detail {

struct AsyncFrameLowering {
  static std::vector<MirFunctionInstance> &functions(MirProgram &program) {
    return program.functions;
  }
  static std::vector<MirLambdaInstance> &lambdas(MirProgram &program) {
    return program.lambdas;
  }
};

} // namespace mir_detail

namespace {

// The storage a backend allocates for a place: a binding or temporary root.
// Projections, globals and program-owned symbols never form a frame slot.
using RootKey = std::tuple<MirPlaceRootKind, std::size_t, SymbolId>;

[[nodiscard]] std::optional<RootKey> storageRoot(const MirPlace &place) {
  if (place.foreignStorage)
    return std::nullopt;
  if (place.root == MirPlaceRootKind::Binding)
    return RootKey{place.root, place.binding, place.symbol};
  if (place.root == MirPlaceRootKind::Temporary)
    return RootKey{place.root, place.temporary, 0};
  return std::nullopt;
}

// The successors every MIR proof follows: a suspension continues to its
// resume block, and a resume dispatch only to the initial state's block.
[[nodiscard]] std::vector<MirBlockId> virtualSuccessors(const MirBlock &block) {
  return mir_detail::terminatorSuccessors(block.terminator);
}

void addPlaceValues(const MirBody &body, MirPlaceId id,
                    std::set<MirValueId> &values) {
  const MirPlace *place = body.findPlace(id);
  if (place == nullptr)
    return;
  if (place->root == MirPlaceRootKind::Value && place->value != 0)
    values.insert(place->value);
  for (const MirPlaceProjection &projection : place->projections)
    if ((projection.kind == MirProjectionKind::Index ||
         projection.kind == MirProjectionKind::RawIndex) &&
        projection.index != 0)
      values.insert(projection.index);
}

// Every value a reference to `loan` reads: the value roots and indices of the
// places it protects, through its parents.
void addLoanValues(const MirBody &body, MirLoanId id,
                   std::set<MirValueId> &values, std::set<MirLoanId> &visited) {
  const MirLoan *loan = body.findLoan(id);
  if (!visited.insert(id).second)
    return;
  for (const MirPlaceId place : mirPossibleLoanSources(body, id))
    addPlaceValues(body, place, values);
  if (!loan)
    return;
  addPlaceValues(body, loan->source, values);
  for (const MirLoanDependency &dependency : loan->additionalDependencies) {
    addPlaceValues(body, dependency.source, values);
    if (dependency.parent != 0)
      addLoanValues(body, dependency.parent, values, visited);
  }
  if (loan->parent != 0)
    addLoanValues(body, loan->parent, values, visited);
  if (loan->storedDependency != 0)
    addLoanValues(body, loan->storedDependency, values, visited);
  if (loan->referenceSelection) {
    values.insert(loan->referenceSelection->value);
    addPlaceValues(body, loan->referenceSelection->carrier, values);
  }
}

// The values each block reads, including those read through a place or a
// loan the block names. SSA operands are exact through the use table; a
// place or loan reference reads the values that root or index its storage.
[[nodiscard]] std::vector<std::set<MirValueId>>
blockValueReads(const MirBody &body) {
  std::vector<std::set<MirValueId>> reads(body.blocks.size() + 1);
  for (const auto &uses : body.valueUses)
    for (const MirValueUse &use : uses)
      if (use.block != 0 && use.block <= body.blocks.size())
        reads[use.block].insert(use.value);
  for (const MirBlock &block : body.blocks) {
    std::set<MirValueId> &into = reads[block.id];
    std::set<MirLoanId> visited;
    const auto operand = [&](const MirOperand &value) {
      addPlaceValues(body, value.place, into);
      if (value.loan != 0)
        addLoanValues(body, value.loan, into, visited);
    };
    const auto obligation = [&](MirDropObligationId id) {
      if (const MirDropObligation *drop = body.findDropObligation(id)) {
        addPlaceValues(body, drop->place, into);
        if (drop->generatedValue != 0)
          into.insert(drop->generatedValue);
      }
    };
    const auto lifecycle = [&](const std::vector<MirLifecycleEvent> &events) {
      for (const MirLifecycleEvent &event : events) {
        obligation(event.source);
        obligation(event.target);
      }
    };
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.receiver)
        operand(*instruction.receiver);
      for (const MirOperand &value : instruction.operands)
        operand(value);
      if (instruction.destination)
        addPlaceValues(body, *instruction.destination, into);
      if (instruction.successResultDestination)
        addPlaceValues(body, *instruction.successResultDestination, into);
      if (instruction.retainedOwnerPlace)
        addPlaceValues(body, *instruction.retainedOwnerPlace, into);
      if (instruction.loan)
        addLoanValues(body, *instruction.loan, into, visited);
      if (instruction.preparedParameterDrop)
        obligation(*instruction.preparedParameterDrop);
      if (instruction.successResultDrop)
        obligation(*instruction.successResultDrop);
      obligation(instruction.objectAllocation);
      lifecycle(instruction.lifecycle);
    }
    const MirTerminator &terminator = block.terminator;
    if (terminator.value)
      operand(*terminator.value);
    if (terminator.returnLoan)
      addLoanValues(body, *terminator.returnLoan, into, visited);
    lifecycle(terminator.successLifecycle);
  }
  // A place rooted at a loan reads through it wherever the place is read;
  // the place scan above already named such a place's loan root by id.
  for (const MirBlock &block : body.blocks) {
    std::set<MirLoanId> visited;
    std::set<MirValueId> extra;
    const auto loanRoot = [&](MirPlaceId id) {
      const MirPlace *place = body.findPlace(id);
      if (place != nullptr && place->root == MirPlaceRootKind::Loan)
        addLoanValues(body, place->loan, extra, visited);
    };
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.receiver)
        loanRoot(instruction.receiver->place);
      for (const MirOperand &value : instruction.operands)
        loanRoot(value.place);
      if (instruction.destination)
        loanRoot(*instruction.destination);
    }
    reads[block.id].insert(extra.begin(), extra.end());
  }
  return reads;
}

// SSA values live on entry to some suspension's resume block over the
// virtual CFG. Such a value is defined before the suspension and read after
// it, so it must reside in the frame.
[[nodiscard]] std::set<MirValueId>
crossingValues(const MirBody &body, const std::vector<MirBlockId> &resumes) {
  const std::size_t count = body.blocks.size();
  const std::vector<std::set<MirValueId>> reads = blockValueReads(body);
  std::vector<std::set<MirValueId>> defined(count + 1);
  for (const MirBlock &block : body.blocks) {
    for (const MirBlockParameter &parameter : block.parameters)
      defined[block.id].insert(parameter.value);
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone && instruction.result)
        defined[block.id].insert(*instruction.result);
  }
  std::vector<std::set<MirValueId>> liveIn(count + 1);
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t index = count; index >= 1; --index) {
      const MirBlock &block = body.blocks[index - 1];
      std::set<MirValueId> live;
      for (const MirBlockId successor : virtualSuccessors(block))
        if (successor != 0 && successor <= count)
          live.insert(liveIn[successor].begin(), liveIn[successor].end());
      for (const MirValueId value : reads[block.id])
        live.insert(value);
      for (const MirValueId value : defined[block.id])
        live.erase(value);
      if (live != liveIn[block.id]) {
        liveIn[block.id] = std::move(live);
        changed = true;
      }
    }
  }
  std::set<MirValueId> result;
  for (const MirBlockId resume : resumes)
    if (resume != 0 && resume <= count)
      result.insert(liveIn[resume].begin(), liveIn[resume].end());
  return result;
}

// Canonical root place (lowest id, no projections) of each storage root.
[[nodiscard]] std::map<RootKey, MirPlaceId> rootPlaces(const MirBody &body) {
  std::map<RootKey, MirPlaceId> roots;
  for (const MirPlace &place : body.places)
    if (place.projections.empty())
      if (const auto key = storageRoot(place))
        roots.try_emplace(*key, place.id);
  return roots;
}

// Storage lifetimes (RFC 0015 question 6). A resume function returns at
// every suspension and is entered afresh at the next resumption, so storage
// survives a suspension only in the frame. Storage must be frame-resident
// when its contents may be needed across a suspension; everything else stays
// an ordinary stack slot of the resume function.
//
// The analysis works on storage entities: binding and temporary roots (a
// binding's every symbol key is one entity, since a destructured name lives
// in its binding's storage), SSA values and loans. A body names an entity at
// a position (its block entry, an instruction, its terminator) when that
// position reads, writes, borrows, moves, drops or transfers it; an entity's
// storage lifetime is every position some mention reaches and from which
// some mention is reachable. Lifetimes are deliberately coarse where storage
// can be shared without a name:
//
// - an instruction joins the non-scalar entities it writes or produces with
//   each other and with the non-scalar entities it reads into one storage
//   class (a value constructed into a place, a temporary a value
//   materializes, an aggregate and its elements, a callee's result and its
//   arguments), and a class's lifetime is the union of its members';
// - a loan's own storage (the address it publishes) lives from its start to
//   its `EndBorrow` and wherever it is named; every place it protects,
//   through its parents and dependencies, covers that lifetime, and also the
//   lifetime of its carriers and of every entity an instruction that starts
//   or passes it writes;
// - a loan protects what its own instruction reads and what the loans passed
//   there protect, whatever owners the loan itself notes;
// - an instruction can store one of its inputs in another without an output to
//   show for it, such as `cell.set(view)`. So every storage that it reads or
//   reaches, through a loan or through what it covers, and that can hold a
//   borrow, covers all the others;
// - an argument of a CFG edge and its block parameter share a storage class;
// - an address formed from a root (`Address` operand) escapes the analysis:
//   its class is resident in a suspending body and shares no storage.
//
// So the relation follows what instructions are given, and a loan that lowering
// did not note, or noted with too few owners, cannot end a lifetime early. The
// lifetime check judges borrows by type and does not read those notes.
//
// A class is resident when it escapes or when some mention reaches a
// suspension and some mention is reachable from its resume block. Two
// classes may share frame storage when no position lies in both lifetimes.
constexpr std::size_t blockEntry = 0;
constexpr std::size_t blockExit = std::numeric_limits<std::size_t>::max();
// The terminator's position is fixed, so lowering's appended frame
// instructions leave every interval where it was.
constexpr std::size_t terminatorPosition = blockExit - 1;

// Scalars are SSA values: no other storage aliases them, so they join no
// storage class. Every other type may designate storage.
[[nodiscard]] bool scalarStorage(const SemanticType &type) {
  switch (type.kind) {
  case SemanticType::Void:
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
  case SemanticType::NullPtr:
    return true;
  default:
    return false;
  }
}

class Bits {
public:
  explicit Bits(std::size_t size = 0) : words((size + 63) / 64, 0) {}
  void set(std::size_t index) { words[index / 64] |= bit(index); }
  [[nodiscard]] bool test(std::size_t index) const {
    return (words[index / 64] & bit(index)) != 0;
  }
  // Unites `other` into this set and reports whether it grew.
  bool unite(const Bits &other) {
    bool grew = false;
    for (std::size_t index = 0; index < words.size(); ++index) {
      const std::uint64_t merged = words[index] | other.words[index];
      grew = grew || merged != words[index];
      words[index] = merged;
    }
    return grew;
  }

private:
  static std::uint64_t bit(std::size_t index) {
    return std::uint64_t{1} << (index % 64);
  }
  std::vector<std::uint64_t> words;
};

// A cleanup that touches no storage: no destructor, no children, nothing
// to release.
[[nodiscard]] bool inertCleanup(const MirDropType &recipe) {
  return !recipe.requiresActiveCleanup && !recipe.destructor &&
         !recipe.fixedArray && !recipe.uniquePointeeClass &&
         !recipe.polymorphicCleanup && !recipe.recursiveCleanup &&
         recipe.aggregate.empty() &&
         (recipe.type.kind == SemanticType::Class ||
          scalarStorage(recipe.type));
}

// A Drop that retires only binding obligations with inert cleanups, each
// over the whole root storage the instruction names.
[[nodiscard]] bool inertBindingDrop(const MirBody &body,
                                    const MirInstruction &instruction) {
  if (instruction.kind != MirInstructionKind::Drop ||
      instruction.replacementCleanup || !instruction.operands.empty() ||
      instruction.receiver || instruction.result || instruction.loan)
    return false;
  bool dropped = false;
  for (const MirLifecycleEvent &event : instruction.lifecycle) {
    if (event.kind != MirLifecycleEventKind::Drop || event.target != 0)
      return false;
    const MirDropObligation *drop = body.findDropObligation(event.source);
    const MirPlace *place =
        drop == nullptr ? nullptr : body.findPlace(drop->place);
    if (drop == nullptr || place == nullptr ||
        drop->kind != MirDropObligationKind::Binding ||
        drop->generatedValue != 0 || !place->projections.empty() ||
        (instruction.destination && *instruction.destination != drop->place) ||
        !inertCleanup(drop->dropType))
      return false;
    dropped = true;
  }
  return dropped;
}

struct StorageLifetimes {
  std::map<std::pair<MirPlaceRootKind, std::size_t>, std::size_t> roots;
  std::size_t valueBase = 0;
  std::size_t loanBase = 0;
  std::size_t entities = 0;
  std::vector<std::size_t> classOf;
  std::vector<bool> resident;
  std::vector<bool> escaped;
  std::set<std::pair<std::size_t, std::size_t>> interfering;
  // On request: by block, the first and last position of each class's
  // lifetime there.
  std::vector<std::map<std::size_t, std::pair<std::size_t, std::size_t>>> live;

  [[nodiscard]] std::optional<std::size_t> root(const MirPlace &place) const {
    if (place.foreignStorage)
      return std::nullopt;
    const auto found = roots.find(
        {place.root, place.root == MirPlaceRootKind::Binding ? place.binding
                     : place.root == MirPlaceRootKind::Temporary
                         ? place.temporary
                         : 0});
    if (found == roots.end())
      return std::nullopt;
    return found->second;
  }
  [[nodiscard]] std::optional<std::size_t> value(MirValueId id) const {
    if (id == 0 || valueBase + id > loanBase)
      return std::nullopt;
    return valueBase + id - 1;
  }
  [[nodiscard]] std::optional<std::size_t> loan(MirLoanId id) const {
    if (id == 0 || loanBase + id > entities)
      return std::nullopt;
    return loanBase + id - 1;
  }
  // Whether the storage of two resident classes may be live at once.
  [[nodiscard]] bool interfere(std::size_t left, std::size_t right) const {
    return left == right || escaped[left] || escaped[right] ||
           interfering.contains(std::minmax(left, right));
  }
};

struct Suspension {
  MirBlockId suspend = 0;
  MirBlockId resume = 0;
};

[[nodiscard]] StorageLifetimes
analyzeStorage(const std::vector<HirBindingId> &parameters, const MirBody &body,
               MirBlockId initial, const std::vector<Suspension> &suspensions,
               bool recordLifetimes = false) {
  StorageLifetimes result;
  for (const MirPlace &place : body.places)
    if (!place.foreignStorage && (place.root == MirPlaceRootKind::Binding ||
                                  place.root == MirPlaceRootKind::Temporary))
      result.roots.try_emplace(
          {place.root, place.root == MirPlaceRootKind::Binding
                           ? place.binding
                           : place.temporary},
          result.roots.size());
  result.valueBase = result.roots.size();
  result.loanBase = result.valueBase + body.values.size();
  result.entities = result.loanBase + body.loans.size();
  const std::size_t entities = result.entities;
  const std::size_t blocks = body.blocks.size();

  std::vector<std::size_t> parent(entities);
  for (std::size_t index = 0; index < entities; ++index)
    parent[index] = index;
  const auto find = [&](std::size_t entity) {
    while (parent[entity] != entity) {
      parent[entity] = parent[parent[entity]];
      entity = parent[entity];
    }
    return entity;
  };
  const auto join = [&](std::size_t left, std::size_t right) {
    left = find(left);
    right = find(right);
    if (left != right)
      parent[std::max(left, right)] = std::min(left, right);
  };

  // What one position names: every entity it mentions, the non-scalar ones
  // it reads from (inputs) and writes or produces (outputs), and the loans it
  // starts or passes on. Outputs join each other and their inputs: an output
  // may be built in, or be, an input's storage. Inputs of one position are
  // not related to each other through it.
  enum class Role { Mention, Input, Output };
  struct Touch {
    std::vector<std::size_t> mentioned;
    std::vector<std::size_t> inputs;
    std::vector<std::size_t> outputs;
    std::vector<MirLoanId> loans;
  };
  std::vector<std::vector<std::pair<std::size_t, std::size_t>>> mentions(
      blocks + 1);
  std::set<std::size_t> escapedEntities;
  std::vector<std::pair<std::size_t, MirLoanId>> carriers;
  struct Given {
    std::vector<std::size_t> inputs;
    std::vector<MirLoanId> loans;
    MirLoanId started = 0;
  };
  std::vector<Given> given;
  const auto relate = [](Touch &touch, std::size_t entity, Role role) {
    touch.mentioned.push_back(entity);
    if (role == Role::Input)
      touch.inputs.push_back(entity);
    else if (role == Role::Output)
      touch.outputs.push_back(entity);
  };
  const auto touchValue = [&](Touch &touch, MirValueId id, Role role) {
    const auto entity = result.value(id);
    if (!entity)
      return;
    const MirValue *value = body.findValue(id);
    relate(touch, *entity,
           value != nullptr && scalarStorage(value->info.type) ? Role::Mention
                                                               : role);
  };
  const auto touchLoan = [&](Touch &touch, MirLoanId id, bool passes) {
    if (const auto entity = result.loan(id)) {
      touch.mentioned.push_back(*entity);
      if (passes)
        touch.loans.push_back(id);
    }
  };
  const auto touchPlace = [&](Touch &touch, MirPlaceId id, Role role,
                              bool address) {
    const MirPlace *place = body.findPlace(id);
    if (place == nullptr)
      return;
    std::optional<std::size_t> entity;
    if (place->root == MirPlaceRootKind::Value)
      entity = result.value(place->value);
    else if (place->root == MirPlaceRootKind::Loan)
      touchLoan(touch, place->loan, role != Role::Mention);
    else
      entity = result.root(*place);
    if (entity) {
      relate(touch, *entity, role);
      if (address)
        escapedEntities.insert(*entity);
    }
    for (const MirPlaceProjection &projection : place->projections)
      if (projection.index != 0)
        touchValue(touch, projection.index, Role::Mention);
  };
  const auto touchOperand = [&](Touch &touch, const MirOperand &operand,
                                Role role) {
    if (operand.place != 0)
      touchPlace(touch, operand.place, role,
                 operand.kind == MirOperandKind::Address);
    if (operand.value != 0)
      touchValue(touch, operand.value, role);
    if (operand.loan != 0)
      touchLoan(touch, operand.loan, role != Role::Mention);
  };
  const auto touchObligation = [&](Touch &touch, MirDropObligationId id,
                                   Role role) {
    const MirDropObligation *drop = body.findDropObligation(id);
    if (drop == nullptr)
      return;
    if (drop->place != 0)
      touchPlace(touch, drop->place, role, false);
    if (drop->generatedValue != 0)
      touchValue(touch, drop->generatedValue, role);
  };
  // A transfer moves an obligation's storage to another's: the two join,
  // and nothing else at that position joins them.
  const auto touchLifecycle = [&](Touch &touch,
                                  const std::vector<MirLifecycleEvent> &events,
                                  bool transfers) {
    for (const MirLifecycleEvent &event : events) {
      Touch pair;
      touchObligation(pair, event.source, Role::Output);
      touchObligation(pair, event.target, Role::Output);
      touch.mentioned.insert(touch.mentioned.end(), pair.mentioned.begin(),
                             pair.mentioned.end());
      if (transfers && event.kind != MirLifecycleEventKind::Drop)
        for (const std::size_t entity : pair.outputs)
          join(pair.outputs.front(), entity);
    }
  };
  const auto record = [&](MirBlockId block, std::size_t position,
                          const Touch &touch) {
    for (const std::size_t entity : touch.mentioned)
      mentions[block].emplace_back(entity, position);
    if (touch.outputs.empty())
      return;
    for (const std::size_t entity : touch.outputs)
      join(touch.outputs.front(), entity);
    for (const std::size_t entity : touch.inputs)
      join(touch.outputs.front(), entity);
    for (const MirLoanId loan : touch.loans)
      for (const std::size_t entity : touch.outputs)
        carriers.emplace_back(entity, loan);
  };

  for (const MirBlock &block : body.blocks) {
    if (block.id == 0 || block.id > blocks)
      continue;
    {
      Touch touch;
      for (const MirBlockParameter &parameter : block.parameters)
        touchValue(touch, parameter.value, Role::Mention);
      record(block.id, blockEntry, touch);
    }
    for (std::size_t index = 0; index < block.instructions.size(); ++index) {
      const MirInstruction &instruction = block.instructions[index];
      if (instruction.tombstone)
        continue;
      // A drop or an ended loan names storage without relating it to
      // anything else.
      const bool relates = instruction.kind != MirInstructionKind::Drop &&
                           instruction.kind != MirInstructionKind::EndBorrow;
      const Role input = relates ? Role::Input : Role::Mention;
      const Role output = relates ? Role::Output : Role::Mention;
      Touch touch;
      // Retiring a binding whose cleanup does nothing reads only its drop
      // flag, never its storage, so the scope end of such a binding is no
      // use of the binding.
      if (inertBindingDrop(body, instruction)) {
        record(block.id, index + 1, touch);
        continue;
      }
      if (instruction.receiver)
        touchOperand(touch, *instruction.receiver, input);
      for (const MirOperand &operand : instruction.operands)
        touchOperand(touch, operand, input);
      if (instruction.destination)
        touchPlace(touch, *instruction.destination, output, false);
      if (instruction.successResultDestination)
        touchPlace(touch, *instruction.successResultDestination, output, false);
      if (instruction.retainedOwnerPlace)
        touchPlace(touch, *instruction.retainedOwnerPlace, output, false);
      if (instruction.result)
        touchValue(touch, *instruction.result, output);
      if (instruction.loan)
        touchLoan(touch, *instruction.loan, relates);
      if (instruction.preparedParameterDrop)
        touchObligation(touch, *instruction.preparedParameterDrop, input);
      if (instruction.successResultDrop)
        touchObligation(touch, *instruction.successResultDrop, output);
      if (instruction.objectAllocation != 0)
        touchObligation(touch, instruction.objectAllocation, output);
      touchLifecycle(touch, instruction.lifecycle, relates);
      for (const MirScopedThreadTask &task : instruction.scopedThreadTasks)
        touchLoan(touch, task.dependency, true);
      record(block.id, index + 1, touch);
      if (relates &&
          (instruction.loan || touch.inputs.size() + touch.loans.size() > 1))
        given.push_back({.inputs = std::move(touch.inputs),
                         .loans = std::move(touch.loans),
                         .started = instruction.loan.value_or(0)});
    }
    const MirTerminator &terminator = block.terminator;
    Touch touch;
    if (terminator.value)
      touchOperand(touch, *terminator.value, Role::Mention);
    if (terminator.returnLoan)
      touchLoan(touch, *terminator.returnLoan, false);
    for (const MirOperand &argument : terminator.targetArguments)
      touchOperand(touch, argument, Role::Mention);
    for (const MirOperand &argument : terminator.elseArguments)
      touchOperand(touch, argument, Role::Mention);
    for (const MirSwitchTarget &target : terminator.switchTargets)
      for (const MirOperand &argument : target.arguments)
        touchOperand(touch, argument, Role::Mention);
    touchLifecycle(touch, terminator.successLifecycle, true);
    record(block.id, terminatorPosition, touch);
    const auto passEdge = [&](MirBlockId target,
                              const std::vector<MirOperand> &arguments) {
      const MirBlock *successor = body.findBlock(target);
      if (successor == nullptr)
        return;
      for (std::size_t index = 0;
           index < std::min(arguments.size(), successor->parameters.size());
           ++index) {
        Touch edge;
        touchValue(edge, successor->parameters[index].value, Role::Output);
        touchOperand(edge, arguments[index], Role::Input);
        record(block.id, terminatorPosition, edge);
      }
    };
    passEdge(terminator.target, terminator.targetArguments);
    passEdge(terminator.elseTarget, terminator.elseArguments);
    for (const MirSwitchTarget &target : terminator.switchTargets)
      passEdge(target.target, target.arguments);
  }

  // The ramp writes each parameter and publishes each entry loan before the
  // body's first position; an initially available root is written there.
  if (initial != 0 && initial <= blocks) {
    Touch touch;
    for (const HirBindingId binding : parameters)
      if (const auto found =
              result.roots.find({MirPlaceRootKind::Binding, binding});
          found != result.roots.end())
        touch.mentioned.push_back(found->second);
    for (const MirPlace &place : body.places)
      if (place.initiallyAvailable)
        if (const auto entity = result.root(place))
          touch.mentioned.push_back(*entity);
    for (const MirLoan &loan : body.loans)
      if (loan.entry)
        touchLoan(touch, loan.id, false);
    record(initial, blockEntry, touch);
  }

  // Loan liveness: from the instruction that starts a loan (entry loans from
  // the body's start) to its EndBorrow, joined over predecessors.
  const std::size_t loans = body.loans.size();
  {
    std::vector<std::vector<char>> liveIn(blocks + 1,
                                          std::vector<char>(loans, 0));
    if (initial != 0 && initial <= blocks)
      for (const MirLoan &loan : body.loans)
        if (loan.entry && loan.id != 0 && loan.id <= loans)
          liveIn[initial][loan.id - 1] = 1;
    const auto transfer = [&](const MirInstruction &instruction,
                              std::vector<char> &live) {
      if (instruction.tombstone || !instruction.loan ||
          *instruction.loan == 0 || *instruction.loan > loans)
        return;
      if (instruction.kind == MirInstructionKind::EndBorrow)
        live[*instruction.loan - 1] = 0;
      else
        live[*instruction.loan - 1] = 1;
    };
    for (bool changed = true; changed;) {
      changed = false;
      for (const MirBlock &block : body.blocks) {
        if (block.id == 0 || block.id > blocks)
          continue;
        std::vector<char> live = liveIn[block.id];
        for (const MirInstruction &instruction : block.instructions)
          transfer(instruction, live);
        for (const MirBlockId successor : virtualSuccessors(block)) {
          if (successor == 0 || successor > blocks)
            continue;
          for (std::size_t index = 0; index < loans; ++index)
            if (live[index] && !liveIn[successor][index]) {
              liveIn[successor][index] = 1;
              changed = true;
            }
        }
      }
    }
    for (const MirBlock &block : body.blocks) {
      if (block.id == 0 || block.id > blocks)
        continue;
      std::vector<char> live = liveIn[block.id];
      const auto mentionLive = [&](std::size_t position) {
        for (std::size_t index = 0; index < loans; ++index)
          if (live[index])
            mentions[block.id].emplace_back(result.loanBase + index, position);
      };
      mentionLive(blockEntry);
      for (std::size_t index = 0; index < block.instructions.size(); ++index) {
        mentionLive(index + 1);
        transfer(block.instructions[index], live);
        mentionLive(index + 1);
      }
      mentionLive(terminatorPosition);
    }
  }

  // Classes, numbered by their first entity.
  result.classOf.assign(entities, 0);
  std::vector<std::size_t> classOfRoot(entities, entities);
  std::size_t classes = 0;
  for (std::size_t entity = 0; entity < entities; ++entity) {
    const std::size_t representative = find(entity);
    if (classOfRoot[representative] == entities)
      classOfRoot[representative] = classes++;
    result.classOf[entity] = classOfRoot[representative];
  }

  // Coverage: a class covers another when its storage must stay live for
  // the other's whole lifetime.
  std::vector<std::set<std::size_t>> coveredBy(classes);
  bool unknownOwners = false;
  const auto protectedEntities = [&](MirLoanId id) {
    std::set<std::size_t> found;
    std::set<MirLoanId> visited;
    const auto addPlace = [&](MirPlaceId place) {
      Touch touch;
      touchPlace(touch, place, Role::Mention, false);
      found.insert(touch.mentioned.begin(), touch.mentioned.end());
    };
    std::vector<MirLoanId> pending{id};
    while (!pending.empty()) {
      const MirLoanId current = pending.back();
      pending.pop_back();
      const MirLoan *loan = body.findLoan(current);
      if (!visited.insert(current).second)
        continue;
      const auto sources = mirLoanProtectedSources(body, current);
      if (!loan || !sources) {
        // All classes become resident and mutually interfering below.
        // No need to materialize a quadratic set of covering edges.
        unknownOwners = true;
        break;
      }
      for (const MirPlaceId place : *sources)
        addPlace(place);
      addPlace(loan->source);
      for (const MirLoanDependency &dependency : loan->additionalDependencies) {
        addPlace(dependency.source);
        if (dependency.parent != 0)
          pending.push_back(dependency.parent);
      }
      if (loan->parent != 0)
        pending.push_back(loan->parent);
      if (loan->storedDependency != 0)
        pending.push_back(loan->storedDependency);
      if (loan->referenceSelection) {
        addPlace(loan->referenceSelection->carrier);
        if (const auto value = result.value(loan->referenceSelection->value))
          found.insert(*value);
      }
    }
    return found;
  };
  // A scalar holds no borrow.
  std::vector<char> scalarEntity(entities, 0);
  for (const MirPlace &place : body.places)
    if (place.projections.empty() && scalarStorage(place.type))
      if (const auto entity = result.root(place))
        scalarEntity[*entity] = 1;
  for (const MirValue &value : body.values)
    if (scalarStorage(value.info.type))
      if (const auto entity = result.value(value.id))
        scalarEntity[*entity] = 1;
  std::vector<std::set<std::size_t>> protecting(loans + 1);
  for (const MirLoan &loan : body.loans) {
    if (loan.id == 0 || loan.id > loans || body.findLoan(loan.id) != &loan) {
      unknownOwners = true;
      continue;
    }
    protecting[loan.id] = protectedEntities(loan.id);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (const Given &at : given) {
      if (at.started == 0 || at.started > loans)
        continue;
      auto &owners = protecting[at.started];
      const std::size_t before = owners.size();
      owners.insert(at.inputs.begin(), at.inputs.end());
      for (const MirLoanId passed : at.loans)
        if (passed != at.started && passed <= loans)
          owners.insert(protecting[passed].begin(), protecting[passed].end());
      changed = changed || owners.size() != before;
    }
  }
  for (const MirLoan &loan : body.loans) {
    if (loan.id == 0 || loan.id > loans || body.findLoan(loan.id) != &loan)
      continue;
    std::vector<std::size_t> covered{*result.loan(loan.id)};
    for (const HirBindingId binding : loan.carriers)
      if (const auto found =
              result.roots.find({MirPlaceRootKind::Binding, binding});
          found != result.roots.end())
        covered.push_back(found->second);
    for (const std::size_t source : protecting[loan.id])
      for (const std::size_t entity : covered)
        coveredBy[result.classOf[entity]].insert(result.classOf[source]);
  }
  for (const auto &[entity, loan] : carriers)
    if (loan != 0 && loan <= loans)
      for (const std::size_t source : protecting[loan])
        coveredBy[result.classOf[entity]].insert(result.classOf[source]);

  // What an instruction is given may end up in everything that it reaches: in
  // `holder.add(view)` also in the list that `holder` refers to.
  std::vector<char> holds(classes, 0);
  for (std::size_t entity = 0; entity < entities; ++entity)
    if (!scalarEntity[entity])
      holds[result.classOf[entity]] = 1;
  std::vector<std::set<std::size_t>> reaches(given.size());
  for (std::size_t index = 0; index < given.size(); ++index) {
    for (const std::size_t input : given[index].inputs)
      reaches[index].insert(result.classOf[input]);
    for (const MirLoanId passed : given[index].loans)
      if (passed <= loans)
        for (const std::size_t source : protecting[passed])
          reaches[index].insert(result.classOf[source]);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (std::set<std::size_t> &reached : reaches) {
      std::vector<std::size_t> pending(reached.begin(), reached.end());
      while (!pending.empty()) {
        const std::size_t current = pending.back();
        pending.pop_back();
        for (const std::size_t next : coveredBy[current])
          if (reached.insert(next).second)
            pending.push_back(next);
      }
      for (const std::size_t holder : reached)
        if (holds[holder])
          for (const std::size_t content : reached)
            changed = coveredBy[holder].insert(content).second || changed;
    }
  }

  // Every class whose lifetime includes each class's mentions: itself and
  // every class that covers it, transitively.
  std::vector<std::vector<std::size_t>> including(classes);
  for (std::size_t start = 0; start < classes; ++start) {
    std::vector<char> seen(classes, 0);
    std::vector<std::size_t> pending{start};
    seen[start] = 1;
    while (!pending.empty()) {
      const std::size_t current = pending.back();
      pending.pop_back();
      including[start].push_back(current);
      for (const std::size_t next : coveredBy[current])
        if (!seen[next]) {
          seen[next] = 1;
          pending.push_back(next);
        }
    }
    std::sort(including[start].begin(), including[start].end());
  }
  result.escaped.assign(classes, unknownOwners);
  for (const std::size_t entity : escapedEntities)
    for (const std::size_t covering : including[result.classOf[entity]])
      result.escaped[covering] = true;

  // Each class's first and last mention in each block.
  using Interval = std::pair<std::size_t, std::size_t>;
  std::vector<std::map<std::size_t, Interval>> named(blocks + 1);
  std::vector<Bits> mentioned(blocks + 1, Bits(classes));
  for (std::size_t block = 1; block <= blocks; ++block)
    for (const auto &[entity, position] : mentions[block])
      for (const std::size_t covering : including[result.classOf[entity]]) {
        auto [found, inserted] =
            named[block].try_emplace(covering, Interval{position, position});
        if (!inserted) {
          found->second.first = std::min(found->second.first, position);
          found->second.second = std::max(found->second.second, position);
        }
        mentioned[block].set(covering);
      }

  // Some mention reaches a position (forward) and some mention is reachable
  // from it (backward), over the virtual CFG.
  std::vector<Bits> reachesIn(blocks + 1, Bits(classes));
  std::vector<Bits> reachesOut = mentioned;
  std::vector<Bits> neededOut(blocks + 1, Bits(classes));
  std::vector<Bits> neededIn = mentioned;
  for (bool changed = true; changed;) {
    changed = false;
    for (const MirBlock &block : body.blocks) {
      if (block.id == 0 || block.id > blocks)
        continue;
      for (const MirBlockId successor : virtualSuccessors(block)) {
        if (successor == 0 || successor > blocks)
          continue;
        if (reachesIn[successor].unite(reachesOut[block.id])) {
          reachesOut[successor].unite(reachesIn[successor]);
          changed = true;
        }
        if (neededOut[block.id].unite(neededIn[successor])) {
          neededIn[block.id].unite(neededOut[block.id]);
          changed = true;
        }
      }
    }
  }

  result.resident.assign(classes, false);
  if (suspensions.empty())
    return result;
  for (std::size_t index = 0; index < classes; ++index) {
    bool crosses = result.escaped[index];
    for (const Suspension &suspension : suspensions)
      if (!crosses && suspension.suspend != 0 && suspension.suspend <= blocks &&
          suspension.resume != 0 && suspension.resume <= blocks)
        crosses = reachesOut[suspension.suspend].test(index) &&
                  neededIn[suspension.resume].test(index);
    result.resident[index] = crosses;
  }

  // Interference among resident classes, from their intervals in each block.
  const auto lifetime = [&](std::size_t block,
                            std::size_t index) -> std::optional<Interval> {
    const bool in = reachesIn[block].test(index);
    const bool out = neededOut[block].test(index);
    if (const auto found = named[block].find(index);
        found != named[block].end())
      return Interval{in ? blockEntry : found->second.first,
                      out ? blockExit : found->second.second};
    if (in && out)
      return Interval{blockEntry, blockExit};
    return std::nullopt;
  };
  if (recordLifetimes) {
    result.live.resize(blocks + 1);
    for (std::size_t block = 1; block <= blocks; ++block)
      for (std::size_t index = 0; index < classes; ++index)
        if (const auto interval = lifetime(block, index))
          result.live[block].emplace(index, *interval);
  }
  for (std::size_t block = 1; block <= blocks; ++block) {
    std::vector<std::pair<std::size_t, Interval>> live;
    for (std::size_t index = 0; index < classes; ++index) {
      if (!result.resident[index] || result.escaped[index])
        continue;
      if (const auto interval = lifetime(block, index))
        live.push_back({index, *interval});
    }
    for (std::size_t left = 0; left < live.size(); ++left)
      for (std::size_t right = left + 1; right < live.size(); ++right)
        if (live[left].second.first <= live[right].second.second &&
            live[right].second.first <= live[left].second.second)
          result.interfering.insert(
              std::minmax(live[left].first, live[right].first));
  }
  return result;
}

// Child-frame placement (RFC 0015 question 6, slice 6 phase 1b). A call of
// an async function made by an async body creates the callee's frame inside
// the caller's frame when the caller's body keeps the task until an `await`
// of its own takes it; otherwise the callee's ramp allocates the frame on the
// heap. The rule is fixed and reads only the body and the program's call
// graph, never the optimization level.

// A callable whose frame this program lowers and lays out: an async source
// body, of a function or a lambda. Only such a callee's frame size is visible
// to its callers.
[[nodiscard]] bool loweredAsyncFunction(const MirFunctionInstance &function) {
  return function.definitionKind == MirDefinitionKind::Source &&
         function.body.async && function.body.kind == MirBodyKind::Function;
}
[[nodiscard]] bool loweredAsyncFunction(const MirLambdaInstance &lambda) {
  return lambda.body.async && lambda.body.kind == MirBodyKind::Lambda;
}

struct AsyncCallee {
  MirBodyAddress address;
  bool lowered = false;
};

// The async callable a call instruction starts, if any.
[[nodiscard]] std::optional<AsyncCallee>
asyncCallee(const MirProgram &program, const MirInstruction &instruction) {
  if (instruction.tombstone || instruction.kind != MirInstructionKind::Call)
    return std::nullopt;
  if (instruction.functionTarget) {
    const MirFunctionInstance *target =
        program.findFunctionInstance(*instruction.functionTarget);
    if (target == nullptr || !target->body.async)
      return std::nullopt;
    return AsyncCallee{
        .address = {.kind = MirBodyKind::Function, .owner = target->id},
        .lowered = loweredAsyncFunction(*target)};
  }
  const MirLambdaInstance *lambda =
      instruction.lambdaTarget ? program.findLambda(*instruction.lambdaTarget)
                               : nullptr;
  if (lambda == nullptr || !lambda->body.async)
    return std::nullopt;
  return AsyncCallee{
      .address = {.kind = MirBodyKind::Lambda, .owner = lambda->id},
      .lowered = loweredAsyncFunction(*lambda)};
}

// Visits every async callable that has a lowered or lowerable body.
template <typename Visit>
void forEachAsyncInstance(const MirProgram &program, Visit visit) {
  for (const MirFunctionInstance &function : program.functionInstances())
    if (loweredAsyncFunction(function))
      visit(function, MirBodyAddress{.kind = MirBodyKind::Function,
                                     .owner = function.id});
  for (const MirLambdaInstance &lambda : program.lambdaInstances())
    if (loweredAsyncFunction(lambda))
      visit(lambda,
            MirBodyAddress{.kind = MirBodyKind::Lambda, .owner = lambda.id});
}

using BodyKey = std::pair<MirBodyKind, std::size_t>;
[[nodiscard]] BodyKey bodyKey(MirBodyAddress address) {
  return {address.kind, address.owner};
}

// The awaits of a body: the HIR value of each suspension, before or after
// lowering. An await's `await_resume` call carries the same HIR value.
[[nodiscard]] std::set<HirValueId> bodyAwaits(const MirBody &body) {
  std::set<HirValueId> awaits;
  for (const MirBlock &block : body.blocks)
    if (block.terminator.kind == MirTerminatorKind::Suspend ||
        block.terminator.kind == MirTerminatorKind::SuspendReturn)
      awaits.insert(block.terminator.hirValue);
  awaits.erase(0);
  return awaits;
}

// Whether the task that `call` produces stays owned by this body until one
// of its own awaits takes it. The task is followed through every storage
// that may hold it: the call's result value, the places rooted at a carrier
// value, a binding or temporary it initializes, and the value a move or a
// by-value call input produces from a carrier. Each mention of a carrier must
// be one of these steps, a read-only borrow (await_suspend, await_cancel, any
// `T&` argument: a reference can neither move a task out nor replace it),
// the end of a borrow, a lifecycle event or a drop (scope end, a moved-out
// temporary, failure cleanup), or the by-value operand of the `await_resume`
// call of an await of this body, which takes the task (`std.async` alone
// declares awaitable conformance, and a task's `await_resume` takes it). Any
// other mention, such as a move into another call, a copy, a mutable borrow,
// an address, a field projection, a return or a block argument, may let the
// task outlive the body's ownership, so the frame goes to the heap. Roots are
// followed as a whole, whatever value they hold at a given point, which only
// over-approximates where the task may be.
[[nodiscard]] bool taskStaysInBody(const MirProgram &program,
                                   const MirBody &body,
                                   const MirInstruction &call,
                                   const std::set<HirValueId> &awaits) {
  if (!call.result)
    return false;
  using Root = std::pair<MirPlaceRootKind, std::size_t>;
  std::set<MirValueId> values{*call.result};
  std::set<Root> roots;
  enum class Held { None, Whole, Part };
  const auto held = [&](MirPlaceId id) {
    const MirPlace *place = body.findPlace(id);
    if (place == nullptr)
      return Held::None;
    bool carrier = false;
    if (place->root == MirPlaceRootKind::Value)
      carrier = values.contains(place->value);
    else if (!place->foreignStorage &&
             (place->root == MirPlaceRootKind::Binding ||
              place->root == MirPlaceRootKind::Temporary))
      carrier =
          roots.contains({place->root, place->root == MirPlaceRootKind::Binding
                                           ? place->binding
                                           : place->temporary});
    if (!carrier)
      return Held::None;
    return place->projections.empty() ? Held::Whole : Held::Part;
  };
  // A binding or temporary that comes to hold the task.
  const auto adopt = [&](MirPlaceId id, bool &changed) {
    const MirPlace *place = body.findPlace(id);
    if (place == nullptr || !place->projections.empty() ||
        place->foreignStorage ||
        (place->root != MirPlaceRootKind::Binding &&
         place->root != MirPlaceRootKind::Temporary))
      return false;
    changed = roots
                  .insert({place->root, place->root == MirPlaceRootKind::Binding
                                            ? place->binding
                                            : place->temporary})
                  .second ||
              changed;
    return true;
  };
  const auto carries = [&](const MirOperand &operand) {
    return (operand.value != 0 && values.contains(operand.value)) ||
           (operand.place != 0 && held(operand.place) != Held::None);
  };
  // A read-only borrow of a whole carrier, or an operand naming no carrier.
  const auto readOnly = [&](const MirOperand &operand) {
    if (operand.value != 0 && values.contains(operand.value))
      return false;
    if (operand.place == 0)
      return true;
    const Held state = held(operand.place);
    return state == Held::None ||
           (state == Held::Whole && operand.kind == MirOperandKind::BorrowRead);
  };
  const auto placeFree = [&](std::optional<MirPlaceId> place) {
    return !place || held(*place) == Held::None;
  };
  const auto awaitResume = [&](const MirInstruction &instruction) {
    if (!awaits.contains(instruction.hirValue) || instruction.receiver ||
        instruction.operands.empty())
      return false;
    if (instruction.intrinsic == IntrinsicKind::AsyncTaskTake) {
      const MirOperand &taken = instruction.operands.front();
      return instruction.operands.size() == 1 &&
             taken.kind == MirOperandKind::Value &&
             values.contains(taken.value);
    }
    if (!instruction.functionTarget)
      return false;
    const MirFunctionInstance *target =
        program.findFunctionInstance(*instruction.functionTarget);
    const MirOperand &task = instruction.operands.front();
    return target != nullptr && !target->body.async &&
           !target->parameterTypes.empty() &&
           target->parameterTypes.front() == call.info.type &&
           task.kind == MirOperandKind::Value && values.contains(task.value);
  };

  // The call's own destination, if it writes the task to a local directly.
  for (const std::optional<MirPlaceId> &place :
       {call.destination, call.successResultDestination})
    if (place) {
      bool changed = false;
      if (!adopt(*place, changed))
        return false;
    }
  for (bool changed = true; changed;) {
    changed = false;
    for (const MirBlock &block : body.blocks) {
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone || instruction.id == call.id)
          continue;
        const bool anyCarrier =
            (instruction.receiver && carries(*instruction.receiver)) ||
            std::any_of(instruction.operands.begin(),
                        instruction.operands.end(), carries) ||
            !placeFree(instruction.destination) ||
            !placeFree(instruction.successResultDestination) ||
            !placeFree(instruction.retainedOwnerPlace);
        if (!anyCarrier)
          continue;
        switch (instruction.kind) {
        case MirInstructionKind::Drop:
        case MirInstructionKind::EndBorrow:
        case MirInstructionKind::Lifecycle:
          continue;
        case MirInstructionKind::Move:
          // `std::move(t)` or the consumption of an await operand: the
          // moved-out value carries the task.
          if (instruction.receiver || instruction.operands.size() != 1 ||
              instruction.operands.front().kind != MirOperandKind::Move ||
              held(instruction.operands.front().place) != Held::Whole ||
              (instruction.destination &&
               !adopt(*instruction.destination, changed)))
            return false;
          if (instruction.result)
            changed = values.insert(*instruction.result).second || changed;
          continue;
        case MirInstructionKind::Initialize:
        case MirInstructionKind::CallInput: {
          // A carrier value initializing a local or a by-value argument
          // temporary; or a read-only borrow of a carrier.
          if (instruction.receiver ||
              !placeFree(instruction.retainedOwnerPlace))
            return false;
          bool moved = false;
          for (const MirOperand &operand : instruction.operands) {
            if (operand.value != 0 && values.contains(operand.value)) {
              if (operand.kind != MirOperandKind::Value ||
                  (operand.place != 0 && held(operand.place) != Held::None))
                return false;
              moved = true;
            } else if (!readOnly(operand)) {
              return false;
            }
          }
          if (moved) {
            if (instruction.operands.size() != 1)
              return false;
            if (instruction.destination &&
                !adopt(*instruction.destination, changed))
              return false;
            if (instruction.result)
              changed = values.insert(*instruction.result).second || changed;
          } else if (!placeFree(instruction.destination)) {
            // Writing a new value into a local that held the task: the old
            // task is no longer there, and the root stays followed.
            if (instruction.kind != MirInstructionKind::Initialize)
              return false;
          }
          continue;
        }
        case MirInstructionKind::Borrow:
        case MirInstructionKind::ActivateBorrow:
          if (instruction.receiver && !readOnly(*instruction.receiver))
            return false;
          if (!std::all_of(instruction.operands.begin(),
                           instruction.operands.end(), readOnly) ||
              !placeFree(instruction.destination))
            return false;
          continue;
        case MirInstructionKind::Call: {
          if (!placeFree(instruction.destination) ||
              !placeFree(instruction.successResultDestination) ||
              (instruction.receiver && !readOnly(*instruction.receiver)))
            return false;
          const bool consumes = awaitResume(instruction);
          for (std::size_t index = 0; index < instruction.operands.size();
               ++index)
            if (!(consumes && index == 0) &&
                !readOnly(instruction.operands[index]))
              return false;
          continue;
        }
        default:
          return false;
        }
      }
      const MirTerminator &terminator = block.terminator;
      const auto argumentsFree = [&](const std::vector<MirOperand> &list) {
        return std::none_of(list.begin(), list.end(), carries);
      };
      if ((terminator.value && carries(*terminator.value)) ||
          !argumentsFree(terminator.targetArguments) ||
          !argumentsFree(terminator.elseArguments) ||
          std::any_of(terminator.switchTargets.begin(),
                      terminator.switchTargets.end(),
                      [&](const MirSwitchTarget &target) {
                        return !argumentsFree(target.arguments);
                      }))
        return false;
    }
  }
  return true;
}

// Every async call each async body makes, with its placement. A call whose
// task the body keeps and whose callee is lowered here is a candidate; a
// candidate on a cycle of candidates (direct or mutual recursion) is heap,
// and every other candidate is inline, so inline placements form an acyclic
// graph and each frame has a finite size.
using PlacementPlan = std::map<BodyKey, std::vector<MirAsyncCall>>;

[[nodiscard]] PlacementPlan planPlacements(const MirProgram &program) {
  PlacementPlan plan;
  std::map<BodyKey, std::set<BodyKey>> edges;
  forEachAsyncInstance(
      program, [&](const auto &instance, MirBodyAddress address) {
        const MirBody &body = instance.body;
        const std::set<HirValueId> awaits = bodyAwaits(body);
        std::vector<MirAsyncCall> &calls = plan[bodyKey(address)];
        for (const MirBlock &block : body.blocks)
          for (const MirInstruction &instruction : block.instructions) {
            const auto target = asyncCallee(program, instruction);
            if (!target)
              continue;
            MirAsyncCall call{.block = block.id,
                              .instruction = instruction.id,
                              .callee = target->address};
            if (!target->lowered)
              call.placement = MirAsyncPlacement::External;
            else if (!taskStaysInBody(program, body, instruction, awaits))
              call.placement = MirAsyncPlacement::Moved;
            else {
              call.placement = MirAsyncPlacement::Inline;
              edges[bodyKey(address)].insert(bodyKey(target->address));
            }
            calls.push_back(call);
          }
      });
  // A candidate edge lies on a cycle when its caller is reachable from its
  // callee over candidate edges.
  std::map<BodyKey, std::set<BodyKey>> reachable;
  const auto reach = [&](BodyKey start) -> const std::set<BodyKey> & {
    auto [found, inserted] = reachable.try_emplace(start);
    if (!inserted)
      return found->second;
    std::set<BodyKey> &seen = found->second;
    std::vector<BodyKey> pending{start};
    while (!pending.empty()) {
      const BodyKey current = pending.back();
      pending.pop_back();
      if (const auto next = edges.find(current); next != edges.end())
        for (const BodyKey &callee : next->second)
          if (seen.insert(callee).second)
            pending.push_back(callee);
    }
    return seen;
  };
  for (auto &[caller, calls] : plan)
    for (MirAsyncCall &call : calls)
      if (call.placement == MirAsyncPlacement::Inline &&
          (bodyKey(call.callee) == caller ||
           reach(bodyKey(call.callee)).contains(caller)))
        call.placement = MirAsyncPlacement::Recursive;
  return plan;
}

// The frame slots a body needs, in their fixed order: by-value parameters in
// declaration order; then, when the body suspends, every other binding and
// temporary root (by root place), loan and value whose storage class is
// resident, every value live across a suspension, and one child frame per
// inline call. Each parameter has a storage of its own; every other slot
// shares the first earlier storage whose slots' classes it never overlaps.
struct FrameDerivation {
  std::vector<MirAsyncSlot> slots;
  std::vector<std::uint32_t> parameterSlots;
  std::vector<MirAsyncCall> calls;
  std::map<RootKey, std::uint32_t> rootSlots;
  StorageLifetimes lifetimes;
};

// The storage class a slot holds, or none for a slot whose storage the
// analysis does not place (parameters, or anything outside the body).
[[nodiscard]] std::optional<std::size_t>
slotClass(const MirBody &body, const StorageLifetimes &lifetimes,
          const MirAsyncSlot &slot) {
  std::optional<std::size_t> entity;
  switch (slot.kind) {
  case MirAsyncSlotKind::Parameter:
    return std::nullopt;
  case MirAsyncSlotKind::Place:
    if (const MirPlace *place = body.findPlace(slot.place))
      entity = lifetimes.root(*place);
    break;
  case MirAsyncSlotKind::Loan:
    entity = lifetimes.loan(slot.loan);
    break;
  case MirAsyncSlotKind::Value:
  case MirAsyncSlotKind::ChildFrame:
    // A child frame lives exactly as long as the storage of its task.
    entity = lifetimes.value(slot.value);
    break;
  }
  if (!entity || *entity >= lifetimes.classOf.size())
    return std::nullopt;
  return lifetimes.classOf[*entity];
}

// Whether two slots may occupy one storage: neither is a parameter, both are
// resident storage classes, and their lifetimes never overlap.
[[nodiscard]] bool mayShareStorage(const MirBody &body,
                                   const StorageLifetimes &lifetimes,
                                   const MirAsyncSlot &left,
                                   const MirAsyncSlot &right) {
  const auto first = slotClass(body, lifetimes, left);
  const auto second = slotClass(body, lifetimes, right);
  return first && second && lifetimes.resident[*first] &&
         lifetimes.resident[*second] && !lifetimes.interfere(*first, *second);
}

template <typename Instance>
[[nodiscard]] FrameDerivation
deriveFrameSlots(const Instance &function, const MirBody &body,
                 MirBlockId initial, const std::vector<Suspension> &suspensions,
                 std::vector<MirAsyncCall> calls) {
  FrameDerivation result;
  result.calls = std::move(calls);
  result.lifetimes =
      analyzeStorage(function.parameterBindings, body, initial, suspensions);
  const StorageLifetimes &lifetimes = result.lifetimes;
  const std::map<RootKey, MirPlaceId> roots = rootPlaces(body);
  const auto add = [&](MirAsyncSlot slot) {
    result.slots.push_back(std::move(slot));
    return static_cast<std::uint32_t>(result.slots.size() - 1);
  };
  for (std::size_t index = 0; index < function.parameterBindings.size();
       ++index) {
    const HirBindingId binding = function.parameterBindings[index];
    MirPlaceId place = 0;
    for (const auto &[key, root] : roots)
      if (std::get<0>(key) == MirPlaceRootKind::Binding &&
          std::get<1>(key) == binding && (place == 0 || root < place))
        place = root;
    const std::uint32_t slot =
        add({.kind = MirAsyncSlotKind::Parameter,
             .binding = binding,
             .place = place,
             .type = index < function.parameterTypes.size()
                         ? function.parameterTypes[index]
                         : SemanticType::Unknown,
             .storage = static_cast<std::uint32_t>(index)});
    result.parameterSlots.push_back(slot);
    if (place != 0)
      if (const auto key = storageRoot(*body.findPlace(place)))
        result.rootSlots.emplace(*key, slot);
  }
  if (suspensions.empty())
    return result;
  const auto resident = [&](std::optional<std::size_t> entity) {
    return entity && lifetimes.resident[lifetimes.classOf[*entity]];
  };
  std::vector<std::pair<MirPlaceId, RootKey>> ordered;
  for (const auto &[key, place] : roots)
    if (!result.rootSlots.contains(key))
      ordered.emplace_back(place, key);
  std::sort(ordered.begin(), ordered.end());
  for (const auto &[place, key] : ordered) {
    const MirPlace &root = *body.findPlace(place);
    if (!resident(lifetimes.root(root)))
      continue;
    result.rootSlots.emplace(
        key, add({.kind = MirAsyncSlotKind::Place,
                  .binding =
                      root.root == MirPlaceRootKind::Binding ? root.binding : 0,
                  .place = place,
                  .type = root.type}));
  }
  for (const MirLoan &loan : body.loans) {
    if (!resident(lifetimes.loan(loan.id)))
      continue;
    const MirPlace *source = body.findPlace(loan.source);
    add({.kind = MirAsyncSlotKind::Loan,
         .loan = loan.id,
         .type = source == nullptr ? SemanticType::Unknown : source->type});
  }
  std::set<MirValueId> values;
  std::vector<MirBlockId> resumes;
  for (const Suspension &suspension : suspensions)
    resumes.push_back(suspension.resume);
  for (const MirValueId value : crossingValues(body, resumes))
    values.insert(value);
  for (const MirValue &value : body.values)
    if (!scalarStorage(value.info.type) && resident(lifetimes.value(value.id)))
      values.insert(value.id);
  for (const MirValueId value : values)
    if (const MirValue *crossing = body.findValue(value))
      add({.kind = MirAsyncSlotKind::Value,
           .value = value,
           .type = crossing->info.type});
  // Inline child frames, in call order. A child frame is always frame
  // storage: an await of this body takes its task, and the suspension of
  // that await lies between the call and the take.
  for (MirAsyncCall &call : result.calls) {
    if (call.placement != MirAsyncPlacement::Inline)
      continue;
    const MirBlock *block = body.findBlock(call.block);
    const MirInstruction *instruction = nullptr;
    if (block != nullptr)
      for (const MirInstruction &candidate : block->instructions)
        if (candidate.id == call.instruction)
          instruction = &candidate;
    if (instruction == nullptr || !instruction->result)
      continue;
    call.slot = add({.kind = MirAsyncSlotKind::ChildFrame,
                     .value = *instruction->result,
                     .callee = call.callee,
                     .instruction = call.instruction,
                     .type = instruction->info.type});
  }

  // Storage sharing: greedy, in slot order, so the result is a function of
  // the body alone.
  std::uint32_t storages =
      static_cast<std::uint32_t>(function.parameterBindings.size());
  std::vector<std::vector<std::size_t>> shared;
  for (std::size_t index = result.parameterSlots.size();
       index < result.slots.size(); ++index) {
    MirAsyncSlot &slot = result.slots[index];
    const auto group = std::find_if(
        shared.begin(), shared.end(),
        [&](const std::vector<std::size_t> &members) {
          return std::all_of(members.begin(), members.end(),
                             [&](std::size_t member) {
                               return mayShareStorage(body, lifetimes, slot,
                                                      result.slots[member]);
                             });
        });
    if (group == shared.end()) {
      slot.storage = storages++;
      shared.push_back({index});
    } else {
      slot.storage = result.slots[group->front()].storage;
      group->push_back(index);
    }
  }
  return result;
}

[[nodiscard]] std::optional<std::uint32_t>
expectedFrameSlot(const FrameDerivation &frame, const MirPlace &place) {
  const auto key = storageRoot(place);
  if (!key)
    return std::nullopt;
  const auto found = frame.rootSlots.find(*key);
  return found == frame.rootSlots.end()
             ? std::nullopt
             : std::optional<std::uint32_t>{found->second};
}

[[nodiscard]] MirInstructionId nextInstructionId(const MirBody &body) {
  MirInstructionId next = 0;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      next = std::max(next, instruction.id);
  return next + 1;
}

template <typename Instance>
[[nodiscard]] std::optional<MirTransformRecord>
lowerInstance(Instance &function, MirBodyAddress address,
              std::vector<MirAsyncCall> calls) {
  MirBody &body = function.body;
  if (!body.async || body.asyncResume || function.async ||
      body.kind != address.kind || body.entry == 0 ||
      body.entry > body.blocks.size())
    return std::nullopt;

  MirAsyncFunction lowered{.resultType = body.returnType,
                           .completionTarget = function.asyncCompletionTarget};
  std::vector<Suspension> suspensions;
  for (const MirBlock &block : body.blocks)
    if (block.terminator.kind == MirTerminatorKind::Suspend) {
      lowered.frame.states.push_back(
          {.index = static_cast<std::uint32_t>(lowered.frame.states.size() + 1),
           .await = block.terminator.hirValue,
           .suspendBlock = block.id,
           .resumeBlock = block.terminator.target});
      suspensions.push_back({block.id, block.terminator.target});
    }
  const FrameDerivation frame = deriveFrameSlots(function, body, body.entry,
                                                 suspensions, std::move(calls));
  lowered.frame.slots = frame.slots;
  lowered.frame.calls = frame.calls;
  lowered.ramp.parameterSlots = frame.parameterSlots;
  for (MirPlace &place : body.places)
    place.frameSlot = expectedFrameSlot(frame, place);

  // The resume entry, appended so every existing block keeps its identity.
  MirInstructionId instruction = nextInstructionId(body);
  const MirBlockId initial = body.entry;
  const MirBlockId dispatch = body.blocks.size() + 1;
  const MirValueId state = body.values.size() + 1;
  body.values.push_back({.id = state,
                         .info = {.type = SemanticType::UInt32},
                         .definitionBlock = dispatch,
                         .definition = instruction});
  MirBlock entry{.id = dispatch, .reachable = true};
  entry.instructions.push_back({.id = instruction++,
                                .kind = MirInstructionKind::AsyncLoadState,
                                .result = state,
                                .info = {.type = SemanticType::UInt32}});
  entry.terminator = {.kind = MirTerminatorKind::ResumeDispatch,
                      .value = MirOperand{.kind = MirOperandKind::Value,
                                          .value = state,
                                          .type = SemanticType::UInt32},
                      .target = initial};
  body.blocks.push_back(std::move(entry));
  body.entry = dispatch;
  lowered.frame.dispatchBlock = dispatch;
  lowered.frame.initialBlock = initial;

  for (const MirAsyncState &row : lowered.frame.states) {
    MirBlock &block = body.blocks[row.suspendBlock - 1];
    block.instructions.push_back(
        {.id = instruction++,
         .kind = MirInstructionKind::AsyncStoreState,
         .operands = {{.kind = MirOperandKind::Constant,
                       .literal = Literal{std::uint64_t{row.index}},
                       .type = SemanticType::UInt32}},
         .info = {.type = SemanticType::Void}});
    block.terminator.kind = MirTerminatorKind::SuspendReturn;
  }
  for (MirBlock &block : body.blocks) {
    if (block.terminator.kind == MirTerminatorKind::Return)
      block.instructions.push_back({.id = instruction++,
                                    .kind = MirInstructionKind::AsyncComplete,
                                    .functionTarget = lowered.completionTarget,
                                    .info = {.type = SemanticType::Void}});
    else if (block.terminator.kind == MirTerminatorKind::PropagateFailure)
      block.terminator.kind = MirTerminatorKind::ContainFailure;
  }
  body.asyncResume = true;
  (void)rebuildMirValueUses(body);

  MirTransformRecord record{.pass = "async-frame-lowering",
                            .kind = MirTransformKind::AsyncFrame,
                            .proof = MirTransformProofKind::AsyncFrameReplay,
                            .body = address,
                            .block = dispatch};
  for (const MirAsyncState &row : lowered.frame.states)
    record.relatedBlocks.push_back(row.suspendBlock);
  function.async = std::move(lowered);
  return record;
}

} // namespace

std::vector<MirTransformRecord> lowerMirAsyncFrames(MirProgram &program) {
  std::vector<MirTransformRecord> records;
  // Placement reads every async body's calls before any body is lowered;
  // lowering keeps those calls, so the verifier's plan is the same.
  const PlacementPlan plan = planPlacements(program);
  const auto lower = [&](auto &instance, MirBodyKind kind) {
    const MirBodyAddress address{.kind = kind, .owner = instance.id};
    const auto found = plan.find(bodyKey(address));
    if (auto record = lowerInstance(
            instance, address,
            found == plan.end() ? std::vector<MirAsyncCall>{} : found->second))
      records.push_back(std::move(*record));
  };
  for (MirFunctionInstance &function :
       mir_detail::AsyncFrameLowering::functions(program))
    lower(function, MirBodyKind::Function);
  for (MirLambdaInstance &lambda :
       mir_detail::AsyncFrameLowering::lambdas(program))
    lower(lambda, MirBodyKind::Lambda);
  return records;
}

std::map<std::pair<MirPlaceId, MirBlockId>, std::vector<bool>>
mirAsyncLostStorage(const MirProgram &program, MirBodyAddress address,
                    const std::set<MirPlaceId> &places) {
  std::map<std::pair<MirPlaceId, MirBlockId>, std::vector<bool>> result;
  const auto collect = [&](const auto &function) {
    if (!function.async || function.async->frame.states.empty())
      return;
    const MirBody &body = function.body;
    const MirAsyncFrame &frame = function.async->frame;
    std::vector<Suspension> suspensions;
    for (const MirAsyncState &state : frame.states)
      suspensions.push_back({state.suspendBlock, state.resumeBlock});
    const StorageLifetimes lifetimes =
        analyzeStorage(function.parameterBindings, body, frame.initialBlock,
                       suspensions, true);
    const std::size_t blocks = body.blocks.size();
    for (const MirPlaceId id : places) {
      const MirPlace *place = body.findPlace(id);
      const auto entity =
          place == nullptr ? std::nullopt : lifetimes.root(*place);
      if (!entity)
        continue;
      // The classes whose use of the frame storage overwrites this root.
      std::set<std::size_t> tenants;
      const bool inFrame =
          place->frameSlot && *place->frameSlot < frame.slots.size();
      const std::size_t own = lifetimes.classOf[*entity];
      if (inFrame) {
        const MirAsyncSlot &slot = frame.slots[*place->frameSlot];
        for (const MirAsyncSlot &other : frame.slots)
          if (&other != &slot && other.storage == slot.storage)
            if (const auto tenant = slotClass(body, lifetimes, other))
              tenants.insert(*tenant);
        if (tenants.empty())
          continue;
      }
      // Between two uses of the root's own class nothing else uses its
      // storage, so the value is lost only outside that lifetime.
      const auto occupied = [&](MirBlockId block, std::size_t index,
                                std::size_t position) {
        const auto found = lifetimes.live[block].find(index);
        return found != lifetimes.live[block].end() &&
               found->second.first <= position &&
               position <= found->second.second;
      };
      const auto after = [&](MirBlockId block, std::size_t position,
                             bool lost) {
        if (occupied(block, own, position))
          return false;
        return lost || std::any_of(tenants.begin(), tenants.end(),
                                   [&](std::size_t tenant) {
                                     return occupied(block, tenant, position);
                                   });
      };
      std::vector<char> lostIn(blocks + 1, 0);
      const auto flow = [&](const MirBlock &block) {
        std::vector<bool> lost;
        bool state = after(block.id, blockEntry, lostIn[block.id] != 0);
        lost.push_back(state);
        for (std::size_t index = 1; index <= block.instructions.size(); ++index)
          lost.push_back(state = after(block.id, index, state));
        state = after(block.id, terminatorPosition, state);
        if (!inFrame &&
            block.terminator.kind == MirTerminatorKind::SuspendReturn)
          state = true;
        return std::pair{std::move(lost), state};
      };
      for (bool changed = true; changed;) {
        changed = false;
        for (const MirBlock &block : body.blocks) {
          if (!flow(block).second)
            continue;
          for (const MirBlockId successor : virtualSuccessors(block))
            if (successor != 0 && successor <= blocks && !lostIn[successor]) {
              lostIn[successor] = 1;
              changed = true;
            }
        }
      }
      for (const MirBlock &block : body.blocks) {
        auto lost = flow(block).first;
        if (std::find(lost.begin(), lost.end(), true) != lost.end())
          result.emplace(std::pair{id, block.id}, std::move(lost));
      }
    }
  };
  if (address.kind == MirBodyKind::Function) {
    if (const auto *function = program.findFunctionInstance(address.owner))
      collect(*function);
  } else if (address.kind == MirBodyKind::Lambda) {
    if (const auto *lambda = program.findLambda(address.owner))
      collect(*lambda);
  }
  return result;
}

// Final-form checks of every lowered async callable, against the frame table
// and an independent re-derivation of its residency. Body-local shapes are
// verifyMirBody's; the ownership and loan proofs of the resume body are the
// ordinary ones over its virtual CFG.
MirVerificationResult
mir_detail::verifyMirAsyncFrames(const MirProgram &program) {
  MirVerificationResult result;
  const PlacementPlan plan = planPlacements(program);
  const auto verify = [&](const auto &function, MirBodyKind kind) {
    const MirBody &body = function.body;
    const auto reject = [&](std::string message, MirBlockId block = 0,
                            MirInstructionId instruction = 0) {
      result.errors.push_back({.bodyKind = kind,
                               .owner = function.id,
                               .block = block,
                               .instruction = instruction,
                               .message = std::move(message)});
    };
    if (!function.async) {
      if (body.asyncResume)
        reject("an async resume body has no frame record");
      return;
    }
    const MirAsyncFunction &async = *function.async;
    const MirAsyncFrame &frame = async.frame;
    if (!body.async || !body.asyncResume || body.kind != kind ||
        async.resultType != body.returnType ||
        function.returnType.kind != SemanticType::Class ||
        function.returnType.arguments.size() != 1 ||
        function.returnType.arguments.front() != async.resultType) {
      reject("an async frame record does not describe its resume body");
      return;
    }
    if (async.completionTarget != function.asyncCompletionTarget) {
      reject("an async frame names another completion hook than its "
             "function's");
      return;
    }
    if (async.completionTarget) {
      const MirFunctionInstance *completion =
          program.findFunctionInstance(*async.completionTarget);
      if (completion == nullptr ||
          completion->returnType != SemanticType::Void ||
          completion->parameterTypes.size() != 1 ||
          completion->parameterTypes.front().kind != SemanticType::Class) {
        reject("an async frame names an invalid completion hook");
        return;
      }
    }

    // States: 1..n in order, each the suspension block's stored state and
    // its resume edge, and no other suspension in the body.
    std::set<MirBlockId> suspensions;
    std::vector<Suspension> crossings;
    bool statesValid = true;
    for (std::size_t index = 0; index < frame.states.size(); ++index) {
      const MirAsyncState &row = frame.states[index];
      const MirBlock *block = body.findBlock(row.suspendBlock);
      const MirInstruction *store =
          block == nullptr || block->instructions.size() != 1
              ? nullptr
              : &block->instructions.front();
      const std::uint64_t *stored =
          store == nullptr || store->operands.size() != 1 ||
                  !store->operands.front().literal
              ? nullptr
              : std::get_if<std::uint64_t>(&*store->operands.front().literal);
      if (row.index != index + 1 || block == nullptr ||
          block->terminator.kind != MirTerminatorKind::SuspendReturn ||
          block->terminator.target != row.resumeBlock ||
          block->terminator.hirValue != row.await || store == nullptr ||
          store->kind != MirInstructionKind::AsyncStoreState ||
          stored == nullptr || *stored != row.index ||
          !suspensions.insert(row.suspendBlock).second) {
        reject("async frame state " + std::to_string(index + 1) +
                   " does not match its suspension",
               row.suspendBlock);
        statesValid = false;
        break;
      }
      // A failure report names the wait by its one source location.
      const auto located = [&](const MirAwaitLocation &location) {
        return location.await == row.await;
      };
      const auto location = std::find_if(body.awaitLocations.begin(),
                                         body.awaitLocations.end(), located);
      if (location == body.awaitLocations.end() || location->line < 1 ||
          program.failureMetadata().findSource(location->sourceUnit) ==
              nullptr ||
          std::any_of(std::next(location), body.awaitLocations.end(),
                      located)) {
        reject("async frame state " + std::to_string(index + 1) +
                   " has no source location of its await",
               row.suspendBlock);
        statesValid = false;
        break;
      }
      crossings.push_back({row.suspendBlock, row.resumeBlock});
    }
    if (!statesValid)
      return;
    for (const MirBlock &block : body.blocks)
      if ((block.terminator.kind == MirTerminatorKind::SuspendReturn &&
           !suspensions.contains(block.id)) ||
          block.terminator.kind == MirTerminatorKind::Suspend) {
        reject("an async resume body suspends outside its frame table",
               block.id);
        statesValid = false;
      }
    const MirBlock *dispatch = body.findBlock(frame.dispatchBlock);
    if (dispatch == nullptr || body.entry != frame.dispatchBlock ||
        dispatch->terminator.kind != MirTerminatorKind::ResumeDispatch ||
        dispatch->terminator.target != frame.initialBlock) {
      reject("an async resume body is not entered through its state dispatch",
             frame.dispatchBlock);
      return;
    }
    if (!statesValid)
      return;

    // Frame instructions appear only where the table puts them.
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if ((instruction.kind == MirInstructionKind::AsyncLoadState &&
             block.id != frame.dispatchBlock) ||
            (instruction.kind == MirInstructionKind::AsyncStoreState &&
             !suspensions.contains(block.id)) ||
            (instruction.kind == MirInstructionKind::AsyncComplete &&
             instruction.functionTarget != async.completionTarget))
          reject("an async frame instruction is outside its frame position",
                 block.id, instruction.id);
      }

    // Residency, re-derived from the resume body. The dispatch's state value
    // is read where it is defined, so the derivation over the virtual CFG
    // is the one the body had before lowering.
    const auto planned = plan.find({kind, function.id});
    const FrameDerivation expected = deriveFrameSlots(
        function, body, frame.initialBlock, crossings,
        planned == plan.end() ? std::vector<MirAsyncCall>{} : planned->second);
    // Placement first: a frame placed inline must satisfy the rule, and a
    // call the rule places inline must have its child frame.
    if (frame.calls != expected.calls) {
      const auto reason = [](MirAsyncPlacement placement) {
        switch (placement) {
        case MirAsyncPlacement::Inline:
          return "inline";
        case MirAsyncPlacement::Moved:
          return "on the heap: its task leaves the body's ownership";
        case MirAsyncPlacement::Recursive:
          return "on the heap: it closes a cycle of inline placements";
        case MirAsyncPlacement::External:
          return "on the heap: its callee's frame is not in this program";
        }
        return "nowhere";
      };
      std::string message =
          "async frame placements do not match the placement rule";
      for (std::size_t index = 0;
           index < std::max(frame.calls.size(), expected.calls.size());
           ++index) {
        if (index < frame.calls.size() && index < expected.calls.size() &&
            frame.calls[index] == expected.calls[index])
          continue;
        if (index < frame.calls.size() && index < expected.calls.size() &&
            frame.calls[index].instruction ==
                expected.calls[index].instruction &&
            frame.calls[index].placement != expected.calls[index].placement) {
          message = "async call i" +
                    std::to_string(expected.calls[index].instruction) +
                    " places its callee's frame " +
                    reason(frame.calls[index].placement) +
                    ", but the rule places it " +
                    reason(expected.calls[index].placement);
        } else if (index < expected.calls.size()) {
          message = "async call i" +
                    std::to_string(expected.calls[index].instruction) +
                    " is not recorded as placed " +
                    reason(expected.calls[index].placement);
        } else {
          message = "async frame records a call the body does not make";
        }
        break;
      }
      reject(std::move(message));
      return;
    }
    if (async.ramp.parameterSlots != expected.parameterSlots) {
      reject("the async ramp does not move each parameter into its frame "
             "slot");
      return;
    }
    const auto describe = [](const MirAsyncSlot &slot) {
      switch (slot.kind) {
      case MirAsyncSlotKind::Parameter:
        return "parameter binding " + std::to_string(slot.binding);
      case MirAsyncSlotKind::Place:
        return "root place " + std::to_string(slot.place);
      case MirAsyncSlotKind::Loan:
        return "loan " + std::to_string(slot.loan);
      case MirAsyncSlotKind::Value:
        return "value " + std::to_string(slot.value);
      case MirAsyncSlotKind::ChildFrame:
        return "the frame of the call i" + std::to_string(slot.instruction);
      }
      return std::string("an unknown slot");
    };
    // Slots that share a storage must be resident storage whose lifetimes
    // never overlap; a parameter's storage is its own.
    bool slotsValid = true;
    for (std::size_t left = 0; left < frame.slots.size() && slotsValid; ++left)
      for (std::size_t right = left + 1; right < frame.slots.size(); ++right)
        if (frame.slots[left].storage == frame.slots[right].storage &&
            !mayShareStorage(body, expected.lifetimes, frame.slots[left],
                             frame.slots[right])) {
          reject("async frame slots " + std::to_string(left) + " and " +
                 std::to_string(right) +
                 " share storage while both may be live");
          slotsValid = false;
          break;
        }
    if (!slotsValid)
      return;
    for (std::size_t index = 0;
         index < std::max(frame.slots.size(), expected.slots.size()); ++index) {
      if (index < frame.slots.size() && index < expected.slots.size() &&
          frame.slots[index] == expected.slots[index])
        continue;
      MirAsyncSlot moved =
          index < frame.slots.size() ? frame.slots[index] : MirAsyncSlot{};
      if (index < expected.slots.size())
        moved.storage = expected.slots[index].storage;
      reject(index < expected.slots.size() && index < frame.slots.size() &&
                     moved == expected.slots[index]
                 ? "async frame slot " + std::to_string(index) +
                       " is not in its storage " +
                       std::to_string(expected.slots[index].storage)
             : index < expected.slots.size()
                 ? "async frame slot " + std::to_string(index) +
                       " does not hold " + describe(expected.slots[index]) +
                       ", which is live across a suspension"
                 : "async frame slot " + std::to_string(index) +
                       " holds nothing live across a suspension");
      slotsValid = false;
      break;
    }
    if (!slotsValid)
      return;
    for (const MirPlace &place : body.places)
      if (place.frameSlot != expectedFrameSlot(expected, place)) {
        reject("place " + std::to_string(place.id) +
               " is not stored in its root's frame slot");
        break;
      }
  };
  for (const MirFunctionInstance &function : program.functionInstances())
    verify(function, MirBodyKind::Function);
  for (const MirLambdaInstance &lambda : program.lambdaInstances())
    verify(lambda, MirBodyKind::Lambda);
  return result;
}

} // namespace lang
