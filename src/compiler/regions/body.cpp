#include "body.h"
#include "override.h"

#include "gti/hir.h"
#include "gti/mir_effects.h"

#include <algorithm>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace lang::regions {
// The comparison proof needs the least solution, not just any closed set:
// a cycle with no incoming named lifetime must stay bound. Reconstruct the
// solution by reachability before the iterative solver changes its seeds.
bool CallableReplay::matches(const GeneratedBody &made,
                             const std::vector<bool> &mask) const {
  if (edges.size() != origins.size() || mask != bound ||
      requests.size() != made.rankCalls.size() ||
      edges.size() != made.problem.flows.size() ||
      origins.size() != made.flows.size())
    return false;
  for (const auto &[id, expected] : requests) {
    const auto got = made.rankCalls.find(id);
    if (got == made.rankCalls.end() || got->second.callee != expected.callee ||
        got->second.used != expected.used ||
        got->second.actual != expected.actual)
      return false;
  }
  for (std::size_t i = 0; i < edges.size(); ++i) {
    const auto &got = made.problem.flows[i];
    if (got.at != edges[i].at || got.longer != edges[i].longer ||
        got.shorter != edges[i].shorter ||
        made.flows[i].instruction != origins[i].instruction ||
        made.flows[i].role != origins[i].role ||
        made.flows[i].what != origins[i].what)
      return false;
  }
  return true;
}

std::optional<CallableReplay>
replayCallables(const GeneratedBody &output, const std::vector<bool> &undecided,
                const std::vector<CallableFlow> &callableFlows) {
  const auto &problem = output.problem;
  if (!output.rankCalls.empty() ||
      problem.flows.size() != output.flows.size() ||
      undecided.size() > problem.regions.size() ||
      (!undecided.empty() && undecided[staticRegion]))
    return std::nullopt;
  CallableReplay plan{
      .bound = undecided, .edges = problem.flows, .origins = output.flows};
  const auto valid = [&](Region r) {
    return r == boundRegion || r < problem.regions.size();
  };
  const auto bound = [&](Region r) {
    return r == boundRegion || (r < plan.bound.size() && plan.bound[r]);
  };
  std::vector<std::vector<Region>> successors(undecided.size());
  std::vector<Region> work;
  const auto arc = [&](Region from, Region to) {
    if (from == boundRegion || to == boundRegion || !bound(to))
      return;
    if (bound(from))
      successors[from].push_back(to);
    else
      work.push_back(to);
  };
  for (const auto &edge : callableFlows) {
    if (!valid(edge.from) || !valid(edge.to) || edge.at >= problem.pointCount)
      return std::nullopt;
    if (edge.kind == SlotKind::Value)
      continue;
    arc(edge.from, edge.to);
    if (edge.kind == SlotKind::FixedCallable)
      arc(edge.to, edge.from);
  }
  while (!work.empty()) {
    const auto r = work.back();
    work.pop_back();
    if (!plan.bound[r])
      continue;
    plan.bound[r] = false;
    for (const auto next : successors[r])
      work.push_back(next);
  }
  // Expansion is directional even when the decision to keep a slot
  // outside propagates in both directions. Preserve duplicate occurrences.
  for (const auto &edge : callableFlows) {
    const auto emit = [&](Region longer, Region shorter) {
      if (longer != staticRegion) {
        plan.edges.push_back({edge.at, longer, shorter});
        plan.origins.emplace_back(edge.instruction, edge.what);
      }
    };
    if (edge.from == edge.to)
      continue;
    if (bound(edge.from)) {
      if (!bound(edge.to) && edge.kind == SlotKind::FixedCallable)
        return std::nullopt;
      continue;
    }
    if (bound(edge.to))
      return std::nullopt;
    switch (edge.kind) {
    case SlotKind::Value:
    case SlotKind::CovariantCallable:
      emit(edge.from, edge.to);
      break;
    case SlotKind::ContravariantCallable:
      emit(edge.to, edge.from);
      break;
    case SlotKind::FixedCallable:
    case SlotKind::Callable:
      emit(edge.from, edge.to);
      emit(edge.to, edge.from);
      break;
    }
  }
  return plan;
}

namespace {

using Kind = SemanticType::Kind;

const char *kindName(Kind kind) {
  switch (kind) {
  case Kind::StringView:
    return "text view";
  case Kind::CString:
    return "C string";
  case Kind::RawPointer:
    return "raw pointer";
  case Kind::Array:
    return "array";
  case Kind::Class:
    return "class";
  case Kind::Enum:
    return "enum";
  case Kind::Reference:
    return "reference";
  case Kind::UniqueOwner:
    return "unique owner";
  case Kind::SharedPointer:
    return "shared pointer";
  case Kind::Lambda:
    return "closure";
  case Kind::TypePack:
    return "pack";
  case Kind::Unknown:
    return "unknown type";
  default:
    return "scalar";
  }
}

class Generator {
public:
  Generator(const HirProgram &hir, const MirProgram &program, TypeTable &types,
            MirBodyAddress address, const MirBody &body,
            const InferredTable &inferred, const std::set<CalleeKey> &lending,
            const HirBody *source, const BodyWrites &writes,
            const RankSignature *context = nullptr,
            const InferredRelations *ordinaryNeeds = nullptr,
            const RankCallPlan *rankCalls = nullptr)
      : hir(hir), program(program), types(types), address(address), body(body),
        inferred(inferred), lending(lending), source(source), writes(writes),
        context(context), ordinaryNeeds(ordinaryNeeds), rankCalls(rankCalls) {
    types.setReport([this](std::string reason) { unsupported(reason); });
    output.problem.regions.push_back({.universal = true});
  }
  ~Generator() { types.setReport({}); }

  GeneratedBody run() {
    if (body.async)
      unsupported("an async body");
    if (body.kind == MirBodyKind::HostedStartup)
      return std::move(output);
    index();
    if (source)
      for (const HirValue &value : source->values)
        if (value.fullExpression != 0)
          valueExpressions.emplace(value.id, value.fullExpression);
    enterSignature();
    findEarlyReceivers();
    constexpr std::uint32_t unreached = ~std::uint32_t{0};
    std::vector<std::uint32_t> blockOf(body.blocks.size() + 1, unreached);
    std::vector<const MirBlock *> order;
    for (const MirBlock &block : body.blocks)
      if (block.reachable || block.id == body.entry) {
        blockOf[block.id] = static_cast<std::uint32_t>(order.size());
        order.push_back(&block);
      }
    // Definitions dominate their uses, but their numeric block IDs need not
    // precede them. Visit the CFG in reverse postorder so reservations and
    // entry state exist before an instruction that uses them.
    std::vector<const MirBlock *> postorder;
    std::vector<std::vector<MirBlockId>> nextBlocks(body.blocks.size() + 1);
    for (const MirBlock *block : order)
      nextBlocks[block->id] = successors(block->terminator);
    std::vector<bool> seen(body.blocks.size() + 1);
    std::vector<std::pair<MirBlockId, std::size_t>> pending;
    if (body.entry && body.entry <= body.blocks.size()) {
      pending.emplace_back(body.entry, 0);
      seen[body.entry] = true;
    }
    while (!pending.empty()) {
      auto &[id, next] = pending.back();
      const MirBlock *block = body.findBlock(id);
      const auto &targets = nextBlocks[id];
      if (next < targets.size()) {
        const MirBlockId target = targets[next++];
        if (target && target <= body.blocks.size() && !seen[target] &&
            blockOf[target] != unreached) {
          seen[target] = true;
          pending.emplace_back(target, 0);
        }
      } else {
        postorder.push_back(block);
        pending.pop_back();
      }
    }
    std::reverse(postorder.begin(), postorder.end());
    for (const MirBlock *block : order)
      if (!seen[block->id])
        postorder.push_back(block);
    order = std::move(postorder);
    for (std::size_t i = 0; i < order.size(); ++i)
      blockOf[order[i]->id] = static_cast<std::uint32_t>(i);
    for (const MirBlock *block : order) {
      Block made;
      made.first = nextPoint();
      if (block->id == body.entry) {
        output.problem.entry = blockOf[block->id];
        enterBody(made.first);
      }
      endBindings(block->id, 0);
      for (const MirInstruction &instruction : block->instructions) {
        if (!instruction.tombstone) {
          borrowEarlyReceivers(instruction);
          current = instruction.id;
          if (const auto value = valueExpressions.find(instruction.hirValue);
              value != valueExpressions.end())
            madeIn.emplace(instruction.id, value->second);
          begin();
          makesLoan = ownLoan(instruction);
          if (instruction.kind == MirInstructionKind::Initialize ||
              instruction.kind == MirInstructionKind::InitializeBase)
            stagedInitializers.insert(instruction.constructorInitializer);
          stagedAt = output.problem.pointCount;
          const Point operandStart = stagedAt;
          output.problem.pointCount += stagedOperands(instruction);
          const Point at = nextPoint();
          stagedEnd = at;
          if (rankCalls && rankCalls->verifyDecisions &&
              instruction.kind == MirInstructionKind::Call &&
              instruction.functionTarget) {
            auto &trace = output.invocationSchedules[instruction.id];
            trace.first = operandStart;
            trace.call = at;
            observingCall = &trace;
          }
          receiverOperand =
              instruction.receiver ? &*instruction.receiver : nullptr;
          const auto firstRegion = output.problem.regions.size();
          formalRange.reset();
          generate(instruction, at);
          observingCall = nullptr;
          if (formalRange)
            output.storeSpans.emplace(
                instruction.id,
                InstructionSpan{at, firstRegion, output.problem.regions.size(),
                                formalRange->first, formalRange->second});
          stagedAt = stagedEnd;
          makesLoan = false;
          if (instruction.result) {
            results.emplace_back(*instruction.result, at);
            writeType(instruction, at,
                      storages[valueStorage(*instruction.result)].typed);
          }
          settle(instruction);
        }
        endBindings(block->id, instruction.id);
      }
      current = 0;
      begin();
      generate(block->terminator);
      settle(block->terminator);
      made.last = output.problem.pointCount - 1;
      for (const MirBlockId after : successors(block->terminator))
        if (after == 0)
          continue;
        else if (after > body.blocks.size() || blockOf[after] == unreached)
          unsupported("a step to a block that is not reachable");
        else if (std::find(made.successors.begin(), made.successors.end(),
                           blockOf[after]) == made.successors.end())
          made.successors.push_back(blockOf[after]);
      output.problem.blocks.push_back(std::move(made));
    }
    finish();
    checkWrites();
    return std::move(output);
  }

private:
  enum class Root : std::uint8_t {
    Binding,
    Temporary,
    Value,
    This,
    Loan,
    Symbol,
    Scratch
  };
  struct Storage {
    Root root;
    std::size_t id = 0;
    Typed typed;
    VariableIndex variable = noVariable;
    // MIR gives the referent's type to a value that is a reference.
    bool implicit = false;
    // Loans on the storage itself, not on something it refers to.
    bool borrowed = false;
    // Whether something gives it a value.
    bool filled = false;
  };
  struct Resolved {
    std::uint32_t storage = 0;
    Place place;
    Typed typed;
    // The references on the path: how many projections come before the step
    // through each, and its own region.
    std::vector<std::pair<std::size_t, Region>> references;
    // How many projections only name the variable: the one through `this`, a
    // variable that is a reference, or a captured one.
    std::size_t named = 0;
    // Whether the path goes through a member of a union or a payload.
    bool alternative = false;
  };
  // A two-phase borrow that has been reserved but not used.
  struct Reservation {
    Resolved source;
    LoanIndex loan = 0;
    Region region = 0;
  };

  const HirProgram &hir;
  const MirProgram &program;
  TypeTable &types;
  MirBodyAddress address;
  const MirBody &body;
  const InferredTable &inferred;
  const std::set<CalleeKey> &lending;
  // What the source has in this body, and the lifetimes it writes there.
  const HirBody *source;
  const BodyWrites &writes;
  const RankSignature *context;
  const InferredRelations *ordinaryNeeds;
  const RankCallPlan *rankCalls;
  struct RankCallState {
    CalleeKey callee;
    RankSignature signature;
    std::vector<std::optional<Region>> sources;
  };
  std::map<MirInstructionId, RankCallState> rankStates;
  RankCallState *passingRank = nullptr;
  std::size_t passingInput = 0;
  GeneratedBody output;
  std::optional<std::pair<std::size_t, std::size_t>> formalRange;
  MirInstructionId current = 0;

  std::vector<Storage> storages;
  std::map<std::pair<Root, std::size_t>, std::uint32_t> storageIndex;
  std::unordered_map<MirPlaceId, Resolved> places;
  std::unordered_map<HirBindingId, SemanticType> bindingTypes;
  std::unordered_map<MirTemporaryId, SemanticType> temporaryTypes;
  // The instruction that defines each value and produces each loan.
  std::vector<const MirInstruction *> definitions;
  std::vector<std::size_t> valueUses;
  std::unordered_set<MirValueId> receiverCalls;
  std::vector<const MirInstruction *> producers;
  std::unordered_set<MirLoanId> namedLoans;
  // Slots behind raw pointers that nothing they were made from shows.
  std::vector<Region> regained;
  std::map<std::pair<MirBlockId, MirInstructionId>, std::vector<HirBindingId>>
      endsAfter;
  // Temporaries wait for the end of the full expression that made them.
  std::vector<std::pair<MirInstructionId, std::uint32_t>> temporaries;
  struct FullEnd {
    MirInstructionId instruction = 0;
    Point at = 0;
    HirFullExpressionId expression = 0;
  };
  std::vector<FullEnd> fullEnds;
  // The full expressions of the source's values, and of the instructions that
  // stand for one.
  std::unordered_map<HirValueId, HirFullExpressionId> valueExpressions;
  std::unordered_map<MirInstructionId, HirFullExpressionId> madeIn;
  std::vector<Point> exits;
  std::unordered_map<MirValueId, Reservation> reservations;
  std::unordered_map<MirLoanId, Reservation> loanReservations;
  Typed declaredResult;
  bool hasResult = false;
  // Initializers of this constructor that an instruction names, and fields
  // that MIR fills through a loan or a published value.
  std::unordered_set<std::size_t> stagedInitializers;
  std::unordered_set<SymbolId> initializedFields;

  void unsupported(std::string reason) {
    ++output.unsupported[std::move(reason)];
    reported = true;
  }

  // ---- The problem under construction ----

  Point nextPoint() { return output.problem.pointCount++; }

  Region temporaryRegion() {
    output.problem.regions.push_back({});
    return static_cast<Region>(output.problem.regions.size() - 1);
  }
  Region callerRegion() {
    output.problem.regions.push_back({.universal = true});
    return static_cast<Region>(output.problem.regions.size() - 1);
  }

  // ---- Nothing is left out in silence ----

  // Every slot that enters or leaves an operation has to take part in a flow
  // there, or the operation says why it does not.
  enum class Unrelated : std::uint8_t {
    // The operation only looks at the value and keeps nothing of it.
    Read,
    // The value itself is dropped, like the left side of a comma.
    Discarded,
    // A null pointer refers to nothing.
    Null,
    // No value goes in, or the enum variant that is made does not have the
    // slot.
    Nothing,
    // One side is an address without a type; checkRegained follows the other.
    Untyped,
    // The operand is a place that the operation takes apart: the accesses and
    // the result speak for it.
    Place,
    // A staged receiver saves only its place here. Its call makes the borrow.
    DeferredReceiver,
    // The value ends here.
    Ends,
    // A record of the older analysis that nothing in the body names.
    Restated,
  };
  std::uint32_t operation = 0;
  // The last operation that related each region.
  std::vector<std::uint32_t> related;
  std::vector<Region> owed;
  std::size_t evaluated = 0;
  std::optional<Unrelated> whole;
  // The operation has been reported already.
  bool reported = false;

  void begin() {
    reported = false;
    ++operation;
    owed.clear();
    evaluated = 0;
    whole.reset();
    firstLoan = output.problem.loans.size();
    firstAccess = output.problem.accesses.size();
  }
  void relates(Region region) {
    if (region == boundRegion)
      return;
    if (related.size() <= region)
      related.resize(std::max<std::size_t>(region + 1, related.size() * 2));
    related[region] = operation;
  }
  void owe(const Typed &value) {
    owed.insert(owed.end(), value.regions.begin(), value.regions.end());
  }
  void leave(const Typed &value, Unrelated) {
    for (const Region region : value.regions)
      relates(region);
  }
  void leave(const std::vector<Typed> &values, Unrelated reason) {
    for (const Typed &value : values)
      leave(value, reason);
  }
  // The operands as a whole. A result still needs its flows.
  void leaveOperands(Unrelated reason) { whole = reason; }
  // Values that go into something without slots. Reading through a reference
  // leaves the reference behind; what the object itself borrows must not get
  // lost.
  void copyOut(const std::vector<Typed> &values) {
    for (Typed value : values)
      while (value.type.kind == Kind::Reference && !value.regions.empty()) {
        relates(value.regions.front());
        value = types.referent(value);
      }
  }
  // MIR can borrow several operands in one instruction, as the call of an
  // operator does. Each of them gets a point of its own before that of the
  // instruction, in their order, and is needed until then. The receiver is
  // borrowed last, like the two-phase borrow of a call whose arguments have
  // instructions of their own. What was made in an earlier instruction is
  // there already.
  InvocationSchedule *observingCall = nullptr;
  Point stagedAt = 0;
  Point stagedEnd = 0;
  const MirOperand *receiverOperand = nullptr;
  static bool usesPlace(const MirOperand &operand) {
    return operand.kind != MirOperandKind::Value &&
           operand.kind != MirOperandKind::Constant;
  }
  bool needsOperandPoint(const MirOperand &operand) const {
    if (usesPlace(operand))
      return true;
    const MirInstruction *input = operand.kind == MirOperandKind::Value
                                      ? definitionOf(operand.value)
                                      : nullptr;
    return input && input->kind == MirInstructionKind::CallInput &&
           mutates(input->callInputKind);
  }
  static bool hasMultipleInputs(const MirInstruction &instruction) {
    return instruction.operands.size() +
               static_cast<std::size_t>(instruction.receiver.has_value()) >=
           2;
  }
  Point stagedOperands(const MirInstruction &instruction) const {
    if (!hasMultipleInputs(instruction))
      return 0;
    return static_cast<Point>(
        std::ranges::count_if(instruction.operands, [&](const auto &operand) {
          return needsOperandPoint(operand);
        }));
  }

  // An operator borrows its receiver in the call itself, after the calls that
  // make its operand. That is right as long as none of those can change which
  // place the receiver is: a variable, or a part or an element of an array that
  // the variable holds by value. Any other receiver counts as borrowed before
  // its operand is made, read-only until the call as in a two-phase borrow.
  [[nodiscard]] bool keepsItsPlace(const Resolved &place) const {
    const auto &path = place.place.projections;
    const Root root = storages[place.storage].root;
    return (root == Root::Binding || root == Root::This) &&
           !place.alternative &&
           std::all_of(path.begin() + static_cast<std::ptrdiff_t>(
                                          std::min(place.named, path.size())),
                       path.end(), [](const Projection &step) {
                         return step.kind == Projection::Kind::Part ||
                                step.kind == Projection::Kind::Element ||
                                step.kind == Projection::Kind::ConstantElement;
                       });
  }
  [[nodiscard]] Resolved receiverPlace(const MirInstruction &call) {
    Resolved place = resolve(call.receiver->place);
    while (place.typed.type.kind == Kind::Reference)
      stepThrough(place);
    return place;
  }

  // Eligibility comes from the defining instruction, not generation order:
  // the call can be visited before its input's block. MIR has already saved
  // index values in the selected place. Only named local/reference bindings
  // and `this` permit delaying the borrow of a stable by-value path.
  std::optional<Resolved> deferredReceiver(MirValueId value) {
    const MirInstruction *input = definitionOf(value);
    if (!input || input->kind != MirInstructionKind::CallInput ||
        !borrows(input->callInputKind) || input->operands.size() != 1 ||
        value >= valueUses.size() || valueUses[value] != 1 ||
        !receiverCalls.contains(value))
      return std::nullopt;
    const MirOperand &operand = input->operands.front();
    if (input->callInputRole == MirCallInputRole::Receiver &&
        !input->destination && usesPlace(operand) && operand.place != 0) {
      Resolved place = resolve(operand.place);
      while (place.typed.type.kind == Kind::Reference)
        stepThrough(place);
      if (keepsItsPlace(place))
        return place;
    }
    return std::nullopt;
  }

  // The calls whose receiver is borrowed before each instruction, and what
  // keeps each of these borrows until its call.
  std::unordered_map<MirInstructionId, std::vector<const MirInstruction *>>
      earlyReceivers;
  std::unordered_map<MirInstructionId, std::vector<std::uint32_t>>
      heldReceivers;

  void findEarlyReceivers() {
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &call : block.instructions)
        if (!call.tombstone && call.receiver && usesPlace(*call.receiver) &&
            call.receiver->place != 0 && !call.operands.empty() &&
            !keepsItsPlace(receiverPlace(call)))
          borrowBeforeOperands(call);
  }

  void borrowBeforeOperands(const MirInstruction &call) {
    const HirValue *value = source ? source->findValue(call.hirValue) : nullptr;
    if (!value)
      return unsupported("a call that the source does not have");
    std::unordered_set<HirValueId> made;
    std::vector<HirValueId> pending;
    const auto inputs = [&](const HirValue &of) {
      for (const auto *list :
           {&of.operands, &of.defaultArguments, &of.sequencedInputs})
        pending.insert(pending.end(), list->begin(), list->end());
      if (of.callPlan)
        for (const HirCallArgument &argument : of.callPlan->arguments)
          pending.push_back(argument.value);
    };
    inputs(*value);
    // Without a receiver of its own, the first operand is the receiver.
    const std::optional<HirValueId> receiver =
        value->receiver           ? value->receiver
        : value->operands.empty() ? std::nullopt
                                  : std::optional(value->operands.front());
    if (receiver)
      std::erase(pending, *receiver);
    while (!pending.empty()) {
      const HirValue *next = source->findValue(pending.back());
      pending.pop_back();
      if (!next || !made.insert(next->id).second)
        continue;
      inputs(*next);
      if (next->receiver)
        pending.push_back(*next->receiver);
      if (next->callPlan && next->callPlan->receiver)
        pending.push_back(next->callPlan->receiver->value);
    }
    // An operand with a choice has several blocks. Each of them borrows the
    // receiver again, so it does not matter which ones run.
    for (const MirBlock &block : body.blocks) {
      bool found = false;
      for (const MirInstruction &instruction : block.instructions) {
        if (&instruction == &call)
          break;
        if (found || instruction.tombstone ||
            !made.contains(instruction.hirValue))
          continue;
        found = true;
        earlyReceivers[instruction.id].push_back(&call);
      }
    }
  }

  void borrowEarlyReceivers(const MirInstruction &next) {
    if (const auto held = heldReceivers.find(next.id);
        held != heldReceivers.end()) {
      const Point until = nextPoint();
      for (const std::uint32_t storage : held->second)
        use(storage, until);
    }
    const auto found = earlyReceivers.find(next.id);
    if (found == earlyReceivers.end())
      return;
    for (const MirInstruction *call : found->second) {
      current = call->id;
      const Point at = nextPoint();
      const Typed value =
          borrow(at, receiverPlace(*call), AccessMode::ReadOnly);
      const std::uint32_t storage =
          addStorage(Root::Scratch, storages.size(), value.type, false);
      relate(at, value, storages[storage].typed, "a value");
      define(storage, at);
      heldReceivers[call->id].push_back(storage);
    }
  }

  // Which operand each loan and access is for; 0 is none.
  std::size_t evaluation = 0;
  std::size_t evaluations = 0;
  std::vector<std::size_t> loanOperands;
  std::vector<std::size_t> accessOperands;
  std::size_t firstLoan = 0;
  std::size_t firstAccess = 0;
  // A loan has no effect on what else happens at the point where it is made.
  // So two operands must not be made at one point if one could forbid the
  // other.
  void checkOperands() {
    loanOperands.resize(output.problem.loans.size());
    accessOperands.resize(output.problem.accesses.size());
    for (std::size_t i = firstLoan; i < output.problem.loans.size(); ++i)
      for (std::size_t j = firstAccess; j < output.problem.accesses.size(); ++j)
        if (const Loan &loan = output.problem.loans[i];
            loanOperands[i] != 0 && accessOperands[j] != 0 &&
            loanOperands[i] != accessOperands[j] &&
            loan.issued == output.problem.accesses[j].at &&
            conflicts(loan, output.problem.accesses[j]))
          return unsupported("operands of one step that conflict");
  }

  bool allRelated(const Typed &value) const {
    return std::all_of(
        value.regions.begin(), value.regions.end(), [&](Region region) {
          return region == staticRegion || region == boundRegion ||
                 (region < related.size() && related[region] == operation);
        });
  }
  void settle(std::string_view what) {
    checkOperands();
    if (reported)
      return;
    for (const Region region : owed)
      if (region != staticRegion && region != boundRegion &&
          (region >= related.size() || related[region] != operation))
        return unsupported(std::string(what) +
                           " that leaves a borrow without a relation");
  }
  void settle(const MirInstruction &instruction) {
    const std::string_view what =
        instruction.intrinsic != IntrinsicKind::None
            ? name(instruction.intrinsic)
        : instruction.kind == MirInstructionKind::Compute
            ? name(instruction.operation)
            : name(instruction.kind);
    if (evaluated <
            instruction.operands.size() +
                static_cast<std::size_t>(instruction.receiver.has_value()) &&
        !whole)
      unsupported(std::string(what) + " with an operand that is not followed");
    if (instruction.result &&
        types.slots(valueType(*instruction.result).first) != 0)
      owe(storages[valueStorage(*instruction.result)].typed);
    if (instruction.destination && !whole)
      owe(resolve(*instruction.destination).typed);
    settle(what);
  }
  void settle(const MirTerminator &terminator) {
    std::size_t operands =
        static_cast<std::size_t>(terminator.value.has_value()) +
        terminator.targetArguments.size() + terminator.elseArguments.size();
    for (const MirSwitchTarget &target : terminator.switchTargets)
      operands += target.arguments.size();
    if (evaluated < operands)
      unsupported("a block end with an operand that is not followed");
    settle("a block end");
  }

  void flow(Point at, Region longer, Region shorter, std::string_view what,
            FlowRole role = FlowRole::Ordinary) {
    relates(longer);
    relates(shorter);
    if (isCallable(longer) || isCallable(shorter)) {
      if (role == FlowRole::ContextualStore)
        return unsupported("a contextual store with undecided positions");
      joinCallables(at, longer, shorter, SlotKind::Callable, what);
      return;
    }
    // `static` holds no loan, and a region always outlives itself.
    if (longer == shorter || longer == staticRegion)
      return;
    output.problem.flows.push_back({at, longer, shorter});
    output.flows.emplace_back(current, what, role);
  }

  // ---- Callables ----

  // Slots in the signature of a callable whose type the source does not write.
  // Such a callable is for any lifetime if all that it can be are; the choice
  // is made last, and then checked.
  std::vector<bool> undecided;
  std::vector<CallableFlow> callableFlows;

  [[nodiscard]] bool isUndecided(Region region) const {
    return region < undecided.size() && undecided[region];
  }
  [[nodiscard]] bool isCallable(Region region) const {
    return region == boundRegion || isUndecided(region);
  }
  void leaveUndecided(Region region) {
    if (undecided.size() <= region)
      undecided.resize(region + 1);
    undecided[region] = true;
  }
  void joinCallables(Point at, Region from, Region to, SlotKind kind,
                     std::string_view what) {
    relates(from);
    relates(to);
    if (from != to)
      callableFlows.push_back({at, from, to, kind, current, what});
  }
  bool replayRequests(CallableReplay &plan) const {
    for (const auto &[id, state] : rankStates) {
      RankCallRequest expected{state.callee, state.signature.pattern,
                               std::vector<bool>{}};
      if (state.sources.size() != expected.used.size())
        return false;
      for (auto source : state.sources) {
        if (!source) {
          expected.actual.reset();
          break;
        }
        if (*source != boundRegion && *source >= output.problem.regions.size())
          return false;
        expected.actual->push_back(
            *source == boundRegion ||
            (*source < plan.bound.size() && plan.bound[*source]));
      }
      plan.requests.emplace(id, std::move(expected));
    }
    return true;
  }

  void resolveCallables() {
    if (!rankCalls || !rankCalls->verifyDecisions)
      return decideCallables();
    auto expected = replayCallables(output, undecided, callableFlows);
    if (expected && !replayRequests(*expected))
      expected.reset();
    decideCallables();
    output.decisionsVerified = expected && expected->matches(output, undecided);
    if (output.unsupported.empty() && !output.decisionsVerified)
      unsupported("unverified deferred callable decisions");
  }

  void decideCallables() {
    std::vector<bool> outside(undecided.size());
    const auto named = [&](Region region) {
      return region != boundRegion && (!isUndecided(region) || outside[region]);
    };
    for (bool changed = true; changed;) {
      changed = false;
      const auto spread = [&](Region from, Region to) {
        if (named(from) && !named(to) && to != boundRegion) {
          outside[to] = true;
          changed = true;
        }
      };
      for (const CallableFlow &flow : callableFlows) {
        // Only says which one is longer.
        if (flow.kind == SlotKind::Value)
          continue;
        spread(flow.from, flow.to);
        if (flow.kind == SlotKind::FixedCallable)
          spread(flow.to, flow.from);
      }
    }
    for (Region region = 0; region < undecided.size(); ++region)
      if (outside[region])
        undecided[region] = false;
    for (const auto &[instruction, state] : rankStates) {
      RankCallRequest request{state.callee, state.signature.pattern,
                              std::vector<bool>{}};
      for (const auto source : state.sources) {
        if (!source) {
          request.actual.reset();
          break;
        }
        request.actual->push_back(isCallable(*source));
      }
      output.rankCalls.emplace(instruction, std::move(request));
    }
    const auto decided = [&](Region region) {
      return isUndecided(region) ? boundRegion : region;
    };
    const MirInstructionId last = current;
    for (const CallableFlow &one : callableFlows) {
      current = one.instruction;
      if (one.kind == SlotKind::Value) {
        // What a signature binds, the callable outlives.
        if (decided(one.from) == boundRegion)
          continue;
        if (decided(one.to) != boundRegion)
          flow(one.at, one.from, one.to, one.what);
        else
          unsupported("a callable for one lifetime where each call chooses");
        continue;
      }
      if (!TypeTable::joinCallables(
              decided(one.from), decided(one.to), one.kind,
              [&](Region longer, Region shorter) {
                if (longer == staticRegion)
                  return;
                output.problem.flows.push_back({one.at, longer, shorter});
                output.flows.push_back({current, one.what});
              }))
        unsupported("a callable for one lifetime where each call chooses");
    }
    current = last;
  }

  std::uint32_t addStorage(Root root, std::size_t id, SemanticType type,
                           bool implicit) {
    const auto index = static_cast<std::uint32_t>(storages.size());
    Storage storage{.root = root, .id = id, .implicit = implicit};
    const TypeLayout layout = types.layout(type);
    // LC-3: a slot whose lifetime the source writes is that lifetime.
    std::vector<Region> written;
    if (root == Root::Binding && !writes.locals.empty())
      written = writtenSlots(id, type);
    const auto inferredWritten = openWrittenCallables(type, written);
    if (layout.count != 0 && root == Root::Symbol) {
      // Only unwritten signatures get here.
      for (const SlotKind kind : layout.kinds)
        storage.typed.regions.push_back(kind == SlotKind::Value ? staticRegion
                                                                : boundRegion);
    } else if (layout.count != 0) {
      storage.variable =
          static_cast<VariableIndex>(output.problem.variables.size());
      Variable variable;
      const std::vector<bool> &observed = types.observed(type);
      std::unordered_map<Region, Region> repeated;
      for (std::size_t i = 0; i < layout.count; ++i) {
        const auto region = static_cast<Region>(output.problem.regions.size());
        if (i < written.size()) {
          if (written[i] == boundRegion || written[i] <= positions.size()) {
            storage.typed.regions.push_back(callerPosition(written[i]));
            continue;
          }
          // An alias can make two slots one.
          if (const auto [first, added] = repeated.emplace(written[i], region);
              !added) {
            storage.typed.regions.push_back(first->second);
            continue;
          }
        }
        storage.typed.regions.push_back(region);
        if (layout.kinds[i] != SlotKind::Value &&
            (i >= written.size() || inferredWritten.contains(written[i])))
          leaveUndecided(region);
        output.problem.regions.push_back(
            {.variable = storage.variable,
             .writable = layout.variance[i] != RegionVariance::Covariant});
        variable.regions.push_back(region);
        if (observed[i])
          variable.observed.push_back(region);
      }
      output.problem.variables.push_back(std::move(variable));
    }
    storage.typed.type = std::move(type);
    storages.push_back(std::move(storage));
    storageIndex.emplace(std::pair{root, id}, index);
    if ((root == Root::Temporary || root == Root::Value) && current != 0)
      temporaries.emplace_back(current, index);
    return index;
  }

  // ---- Lifetimes that the source writes (LC-3) ----

  Region callerPosition(Region number) const {
    return number == staticRegion || number == boundRegion
               ? number
               : positions[number - 1];
  }

  std::unordered_set<HirBindingId> writtenLocals;
  std::unordered_set<const Expr *> writtenExpressions;
  std::unordered_map<Region, Region> openRegions;

  // Those in the type of a local, for its slots.
  std::vector<Region> writtenSlots(HirBindingId id, const SemanticType &type) {
    const auto binding =
        std::ranges::find(source->bindings, id, &HirBinding::id);
    if (binding == source->bindings.end())
      return {};
    const auto local = writes.locals.find(binding->variable);
    if (local == writes.locals.end() || !output.signature)
      return {};
    const std::optional<Typed> written =
        types.written(*output.signature, local->second);
    if (!written)
      return {};
    if (!sameShape(written->type, type) ||
        written->regions.size() != types.slots(type)) {
      unsupported("a local of another type than its declaration writes");
      return {};
    }
    writtenLocals.insert(id);
    return written->regions;
  }

  // Recording one named/static slot must not turn a different anonymous
  // signature-only slot into an outside lifetime. Material occurrences, scope
  // lifetimes and actual quantified binders keep their original meaning.
  std::unordered_set<Region>
  openWrittenCallables(const SemanticType &type,
                       const std::vector<Region> &regions) {
    std::unordered_set<Region> result;
    const auto &kinds = types.layout(type).kinds;
    for (std::size_t i = 0; i < std::min(kinds.size(), regions.size()); ++i)
      if (kinds[i] != SlotKind::Value && regions[i] != boundRegion &&
          regions[i] > positions.size() &&
          writes.anonymous.contains(regions[i]))
        result.insert(regions[i]);
    for (std::size_t i = 0; i < std::min(kinds.size(), regions.size()); ++i)
      if (kinds[i] == SlotKind::Value)
        result.erase(regions[i]);
    return result;
  }

  // The lifetimes of this body that written ones stand for.
  std::vector<Region>
  ownRegions(const std::vector<Region> &written,
             const std::unordered_set<Region> &callables = {}) {
    std::vector<Region> result;
    for (const Region region : written) {
      Region own;
      if (region == boundRegion || region <= positions.size())
        own = callerPosition(region);
      else if (const auto known = openRegions.find(region);
               known != openRegions.end())
        own = known->second;
      else {
        own = openRegions.emplace(region, temporaryRegion()).first->second;
        if (callables.contains(region))
          leaveUndecided(own);
      }
      result.push_back(own);
    }
    return result;
  }

  void relateBoth(Point at, const std::vector<Region> &made,
                  const std::vector<Region> &own) {
    for (std::size_t i = 0; i < made.size(); ++i) {
      flow(at, made[i], own[i], "a written lifetime");
      flow(at, own[i], made[i], "a written lifetime");
    }
  }

  void equate(Point at, const std::vector<Region> &made,
              const std::vector<Region> &written) {
    relateBoth(at, made, ownRegions(written));
  }

  // Whether a static call that writes nothing gets its lifetimes from no base:
  // it goes through a class without bases, or its callee is a member of the
  // class that this body belongs to.
  bool namesOwner(const MirInstruction &instruction) const {
    const HirValue *value =
        source ? source->findValue(instruction.hirValue) : nullptr;
    const auto *call = value ? exprAs<Call>(value->source) : nullptr;
    if (!call || writes.unknown.contains(call))
      return false;
    if (exprAs<QualifiedName>(call->callee().get()))
      return true;
    const auto declaration = [&](HirClassInstanceId owner) -> ClassId {
      const auto *type = program.findClassInstance(owner);
      return type ? type->declaration : 0;
    };
    ClassId inside = 0;
    if (address.kind == MirBodyKind::Function) {
      if (const auto &owner =
              program.findFunctionInstance(address.owner)->owner)
        inside = declaration(*owner);
    } else if (address.kind == MirBodyKind::Constructor) {
      inside =
          declaration(program.findConstructorInstance(address.owner)->owner);
    } else if (address.kind == MirBodyKind::Destructor) {
      inside =
          declaration(program.findDestructorInstance(address.owner)->owner);
    }
    const auto *callee =
        program.findFunctionInstance(*instruction.functionTarget);
    return exprAs<lang::Variable>(call->callee().get()) && inside != 0 &&
           callee->owner && inside == declaration(*callee->owner);
  }

  // What the expression of an instruction writes, and the expression.
  const std::pair<const Expr *const, WrittenRegions> *
  writtenBy(const MirInstruction &instruction) const {
    if (writes.expressions.empty() || instruction.hirValue == 0 ||
        !output.signature)
      return nullptr;
    const HirValue *value = source->findValue(instruction.hirValue);
    if (!value || value->functionTarget != instruction.functionTarget)
      return nullptr;
    const auto found = writes.expressions.find(value->source);
    return found == writes.expressions.end() ? nullptr : &*found;
  }

  // The type of a value: what it constructs, casts to or is a case of.
  // Whether the program shows them.
  bool writeType(const MirInstruction &instruction, Point at,
                 const Typed &made) {
    const auto *written =
        instruction.functionTarget ? nullptr : writtenBy(instruction);
    if (!written || !written->second.type || !written->second.arguments.empty())
      return false;
    const std::optional<Typed> type =
        types.written(*output.signature, *written->second.type);
    if (!type || !sameShape(type->type, made.type) ||
        type->regions.size() != made.regions.size())
      return false;
    relateBoth(at, made.regions,
               ownRegions(type->regions,
                          openWrittenCallables(type->type, type->regions)));
    writtenExpressions.insert(written->first);
    return true;
  }

  // A `requires` clause about a type argument holds for the argument that the
  // call names, also if no value has that type.
  void showNeeds(const SignatureShape &signature,
                 const std::unordered_set<Region> &shown) {
    if (std::ranges::any_of(signature.hidden, [&](Region region) {
          return !shown.contains(region);
        }))
      unsupported("a requirement on a type argument that the call does not "
                  "show");
  }

  // The type and lifetime arguments of a call, and the class it goes through.
  // The slots of the callee that they give their lifetimes.
  std::unordered_set<Region> writeCall(const MirInstruction &instruction,
                                       const SignatureShape &signature,
                                       const std::vector<Region> &fresh,
                                       Point at) {
    std::unordered_set<Region> shown;
    const auto *written = writtenBy(instruction);
    if (!written) {
      if (signature.owner && !signature.owner->empty() &&
          !namesOwner(instruction))
        unsupported("a static call that does not show its class");
      return shown;
    }
    const auto own = [&](const std::vector<Region> &numbers) {
      std::vector<Region> regions;
      for (const Region number : numbers)
        regions.push_back(number == staticRegion || number == boundRegion
                              ? number
                              : fresh[number - 1]);
      return regions;
    };
    const WrittenRegions &all = written->second;
    // A method with a receiver has the lifetimes of the receiver.
    if (all.type && (signature.owner || !all.inherits)) {
      std::optional<Typed> type = types.written(*output.signature, *all.type);
      if (!type || !signature.owner)
        return shown;
      const auto *callee =
          program.findFunctionInstance(*instruction.functionTarget);
      type->regions = ownRegions(type->regions);
      type = asBase(at, *type, program.findClassInstance(*callee->owner)->type,
                    staticRegion, "a written lifetime");
      if (!type || signature.owner->size() != type->regions.size())
        return shown;
      relateBoth(at, own(*signature.owner), type->regions);
      shown.insert(signature.owner->begin(), signature.owner->end());
    }
    std::vector<std::vector<Region>> given(signature.arguments.size());
    std::vector<bool> said(signature.arguments.size());
    std::size_t next = 0;
    for (const RegionType &argument : all.arguments) {
      const std::optional<Typed> type =
          types.written(*output.signature, argument);
      if (!type || next >= given.size())
        return shown;
      said[next] = true;
      given[next].insert(given[next].end(), type->regions.begin(),
                         type->regions.end());
      if (!signature.arguments[next].pack)
        ++next;
    }
    for (std::size_t i = 0; i < given.size(); ++i)
      if (said[i]) {
        if (given[i].size() != signature.arguments[i].regions.size())
          return shown;
        equate(at, own(signature.arguments[i].regions), given[i]);
        shown.insert(signature.arguments[i].regions.begin(),
                     signature.arguments[i].regions.end());
      }
    if (!all.lifetimes.empty()) {
      if (all.lifetimes.size() != signature.lifetimes.size())
        return shown;
      std::vector<Region> lifetimes;
      for (const SchemeRegion region : all.lifetimes) {
        const auto known = output.signature->substitution.regions.find(region);
        lifetimes.push_back(known ==
                                    output.signature->substitution.regions.end()
                                ? region
                                : known->second);
      }
      equate(at, own(signature.lifetimes), lifetimes);
    }
    writtenExpressions.insert(written->first);
    return shown;
  }

  // The value of a static member such as `Buffer<static>::count`, which keeps
  // nothing of the class that it is named through.
  bool readsConstant(const Expr *expression) const {
    return exprAs<QualifiedName>(expression) &&
           std::ranges::all_of(source->values, [&](const HirValue &value) {
             return value.source != expression ||
                    (types.slots(value.info.type) == 0 &&
                     value.info.type.kind != Kind::Function &&
                     value.info.type.kind != Kind::FunctionItem);
           });
  }

  // LC-10: MIR can do without a variable, a conversion or a call.
  void checkWrites() {
    if (!source)
      return;
    for (const HirBinding &binding : source->bindings)
      if (binding.variable && writes.locals.contains(binding.variable) &&
          !writtenLocals.contains(binding.id))
        return unsupported("a lifetime written for a local without storage");
    for (const auto &[expression, written] : writes.expressions)
      if (!written.inherits && !writtenExpressions.contains(expression) &&
          !readsConstant(expression))
        return unsupported("a lifetime written where no operation shows it");
  }

  void use(std::uint32_t storage, Point at) {
    if (storages[storage].variable != noVariable)
      output.problem.variables[storages[storage].variable].uses.push_back(at);
  }

  // Values and types MIR leaves implicit.

  static bool borrows(HirCallInputKind kind) {
    switch (kind) {
    case HirCallInputKind::ReadBorrow:
    case HirCallInputKind::MutableBorrow:
    case HirCallInputKind::ReadTemporaryBorrow:
    case HirCallInputKind::MutableTemporaryBorrow:
      return true;
    case HirCallInputKind::Value:
    case HirCallInputKind::CopyValue:
    case HirCallInputKind::MoveValue:
    case HirCallInputKind::MoveBorrowedTemporary:
    case HirCallInputKind::RetainedReceiver:
      return false;
    }
    return false;
  }
  static bool mutates(HirCallInputKind kind) {
    return kind == HirCallInputKind::MutableBorrow ||
           kind == HirCallInputKind::MutableTemporaryBorrow;
  }

  // What an intrinsic does that neither its types nor its flow say.
  struct IntrinsicEffect {
    // Its result is a reference, although MIR types it as the object.
    std::optional<AccessMode> reference;
    // It destroys or fills the object in the storage its first input names.
    bool replaces = false;
  };
  static IntrinsicEffect effectOf(IntrinsicKind kind) {
    // No default: a new intrinsic must say which it is.
    switch (kind) {
    case IntrinsicKind::UniqueOwnerBorrow:
    case IntrinsicKind::SharedOwnerBorrow:
    case IntrinsicKind::OptionalStorageRead:
    case IntrinsicKind::PolymorphicStorageRead:
    case IntrinsicKind::MutexGuardRead:
    case IntrinsicKind::RawBorrow:
    case IntrinsicKind::MetaFieldGet:
    case IntrinsicKind::ObjectBorrowOwned:
    case IntrinsicKind::RestoreReference:
      return {.reference = AccessMode::ReadOnly};
    case IntrinsicKind::UniqueOwnerBorrowMut:
    case IntrinsicKind::OptionalStorageReadMut:
    case IntrinsicKind::PolymorphicStorageReadMut:
    case IntrinsicKind::MutexGuardReadMut:
    case IntrinsicKind::RawBorrowMut:
    case IntrinsicKind::MetaFieldGetMut:
    case IntrinsicKind::ObjectBorrowOwnedMut:
    case IntrinsicKind::RestoreReferenceMut:
      return {.reference = AccessMode::Mutable};
    case IntrinsicKind::OptionalStorageReset:
    case IntrinsicKind::PolymorphicStorageReset:
    case IntrinsicKind::OptionalStorageConstruct:
    case IntrinsicKind::PolymorphicStorageConstruct:
      return {.replaces = true};
    case IntrinsicKind::None:
    case IntrinsicKind::SyntaxSize:
    case IntrinsicKind::SyntaxText:
    case IntrinsicKind::SyntaxKind:
    case IntrinsicKind::SyntaxAdjacent:
    case IntrinsicKind::SyntaxRawText:
    case IntrinsicKind::SyntaxInterpolations:
    case IntrinsicKind::SyntaxLex:
    case IntrinsicKind::SyntaxRawSpan:
    case IntrinsicKind::SyntaxSlice:
    case IntrinsicKind::SyntaxGroup:
    case IntrinsicKind::SyntaxSpan:
    case IntrinsicKind::SyntaxLiteral:
    case IntrinsicKind::SyntaxStringLiteral:
    case IntrinsicKind::SyntaxPunctuation:
    case IntrinsicKind::SyntaxIdentifier:
    case IntrinsicKind::SyntaxKeyword:
    case IntrinsicKind::SyntaxFresh:
    case IntrinsicKind::SyntaxReference:
    case IntrinsicKind::SyntaxJoin:
    case IntrinsicKind::SyntaxParse:
    case IntrinsicKind::SyntaxSplice:
    case IntrinsicKind::SyntaxFail:
    case IntrinsicKind::SyntaxFailRelated:
    case IntrinsicKind::SyntaxReadStringLiteral:
    case IntrinsicKind::SyntaxStringValue:
    case IntrinsicKind::SyntaxSourceSpan:
    case IntrinsicKind::MacroCaller:
    case IntrinsicKind::MacroDefinition:
    case IntrinsicKind::MacroPackageName:
    case IntrinsicKind::MacroHasDependency:
    case IntrinsicKind::MacroDependency:
    case IntrinsicKind::MacroRead:
    case IntrinsicKind::MacroFileFound:
    case IntrinsicKind::MacroFileContents:
    case IntrinsicKind::MacroFilePath:
    case IntrinsicKind::MacroFileSpan:
    case IntrinsicKind::NumericTypeParameterConversion:
    case IntrinsicKind::NumericAliasConversion:
    case IntrinsicKind::DefaultTypeParameterConstruction:
    case IntrinsicKind::Move:
    case IntrinsicKind::AllocateUniqueOwner:
    case IntrinsicKind::UniqueOwnerIsNull:
    case IntrinsicKind::UniqueOwnerSwap:
    case IntrinsicKind::UniqueOwnerUpcast:
    case IntrinsicKind::IntegerWrappingAdd:
    case IntrinsicKind::IntegerWrappingSubtract:
    case IntrinsicKind::IntegerWrappingMultiply:
    case IntrinsicKind::IntegerSaturatingAdd:
    case IntrinsicKind::IntegerSaturatingSubtract:
    case IntrinsicKind::IntegerSaturatingMultiply:
    case IntrinsicKind::IntegerAddOverflows:
    case IntrinsicKind::IntegerSubtractOverflows:
    case IntrinsicKind::IntegerMultiplyOverflows:
    case IntrinsicKind::StorageBoundsCheck:
    case IntrinsicKind::OptionalStorageHasValue:
    case IntrinsicKind::PolymorphicStorageHasValue:
    case IntrinsicKind::EraseReference:
    case IntrinsicKind::EraseReferenceMut:
    case IntrinsicKind::FunctionPointerFromItem:
    case IntrinsicKind::FunctionPointerInvoke:
    case IntrinsicKind::StringViewSize:
    case IntrinsicKind::StringViewEmpty:
    case IntrinsicKind::ArrayRangeBegin:
    case IntrinsicKind::ArraySize:
    case IntrinsicKind::ThreadHandleEmpty:
    case IntrinsicKind::ThreadSpawn:
    case IntrinsicKind::ThreadJoinable:
    case IntrinsicKind::ThreadJoin:
    case IntrinsicKind::ThreadResultTake:
    case IntrinsicKind::ThreadAutoJoin:
    case IntrinsicKind::AtomicLoad:
    case IntrinsicKind::AtomicStore:
    case IntrinsicKind::AtomicExchange:
    case IntrinsicKind::AtomicCompareExchange:
    case IntrinsicKind::AtomicWait:
    case IntrinsicKind::AtomicNotifyOne:
    case IntrinsicKind::AtomicNotifyAll:
    case IntrinsicKind::MutexLock:
    case IntrinsicKind::MutexUnlock:
    case IntrinsicKind::MutexGuardActive:
    case IntrinsicKind::MutexLockFailure:
    case IntrinsicKind::ExactTypeParameterConstruction:
    case IntrinsicKind::RequireKey:
    case IntrinsicKind::RequireContainerArgument:
    case IntrinsicKind::Panic:
    case IntrinsicKind::FailEmptyOwner:
    case IntrinsicKind::FailInactiveValue:
    case IntrinsicKind::FailInactiveError:
    case IntrinsicKind::SharedOwnerEmpty:
    case IntrinsicKind::SharedOwnerFromUnique:
    case IntrinsicKind::SharedOwnerClone:
    case IntrinsicKind::SharedOwnerIsNull:
    case IntrinsicKind::SharedOwnerUseCount:
    case IntrinsicKind::SharedOwnerSwap:
    case IntrinsicKind::SharedOwnerUpcast:
    case IntrinsicKind::SourceFileName:
    case IntrinsicKind::SourceFunctionName:
    case IntrinsicKind::SourceLine:
    case IntrinsicKind::SourceColumn:
    case IntrinsicKind::SourceExpressionText:
    case IntrinsicKind::MetaFieldCount:
    case IntrinsicKind::MetaFieldName:
    case IntrinsicKind::MetaFieldIsPublic:
    case IntrinsicKind::MetaFieldHasDefault:
    case IntrinsicKind::MetaTypeName:
    case IntrinsicKind::MetaTypeIdentity:
    case IntrinsicKind::MetaTypeKind:
    case IntrinsicKind::MetaFieldAttributeCount:
    case IntrinsicKind::MetaFieldHasAttribute:
    case IntrinsicKind::MetaTypeAttributeCount:
    case IntrinsicKind::MetaTypeHasAttribute:
    case IntrinsicKind::MetaTypeTrait:
    case IntrinsicKind::MetaTypeRelation:
    case IntrinsicKind::MetaEnumeratorCount:
    case IntrinsicKind::MetaEnumeratorName:
    case IntrinsicKind::MetaEnumeratorValue:
    case IntrinsicKind::MetaPayloadCount:
    case IntrinsicKind::MetaPayloadName:
    case IntrinsicKind::MetaBaseCount:
    case IntrinsicKind::MetaArgumentCount:
    case IntrinsicKind::MetaMethodCount:
    case IntrinsicKind::MetaMethodName:
    case IntrinsicKind::MetaMethodTrait:
    case IntrinsicKind::MetaMethodParameterCount:
    case IntrinsicKind::MetaParameterName:
    case IntrinsicKind::MetaConstructorCount:
    case IntrinsicKind::MetaConstructorParameterCount:
    case IntrinsicKind::MetaConstructorParameterName:
    case IntrinsicKind::MetaDeclarationLine:
    case IntrinsicKind::MetaDeclarationFile:
    case IntrinsicKind::MetaTypePrimaryName:
    case IntrinsicKind::MetaFieldAttribute:
    case IntrinsicKind::MetaTypeAttribute:
    case IntrinsicKind::MetaFieldDefault:
    case IntrinsicKind::MetaConstruct:
    case IntrinsicKind::SimdAdd:
    case IntrinsicKind::SimdSubtract:
    case IntrinsicKind::SimdMultiply:
    case IntrinsicKind::SimdDivide:
    case IntrinsicKind::SimdEqual:
    case IntrinsicKind::SimdLess:
    case IntrinsicKind::RestoringExchange:
    case IntrinsicKind::RestoringSwap:
    case IntrinsicKind::RestoringIndexedSwap:
    case IntrinsicKind::EnumUnderlyingValue:
    case IntrinsicKind::RawPointerConversion:
    case IntrinsicKind::ObjectSize:
    case IntrinsicKind::ObjectAlignment:
    case IntrinsicKind::ObjectDestroy:
    case IntrinsicKind::ObjectConstruct:
    case IntrinsicKind::ObjectRelocate:
    case IntrinsicKind::ObjectRelocateRange:
    case IntrinsicKind::ObjectTake:
    case IntrinsicKind::RequireVacantStorage:
    case IntrinsicKind::RequireLiveStorage:
    case IntrinsicKind::RequireRelocationCapacity:
    case IntrinsicKind::RequireRelocationSource:
    case IntrinsicKind::RequireRelocationDestination:
    case IntrinsicKind::TextViewFromAddress:
    case IntrinsicKind::CStringFromAddress:
    case IntrinsicKind::RequireAllocation:
    case IntrinsicKind::ThreadScope:
    case IntrinsicKind::AtomicFetchAddWrapping:
    case IntrinsicKind::AtomicFetchSubWrapping:
    case IntrinsicKind::ObjectInitializeOwned:
    case IntrinsicKind::ObjectRelocateOwned:
    case IntrinsicKind::ObjectConstructOwned:
    case IntrinsicKind::ConstantEvaluation:
    case IntrinsicKind::ConstantAllocate:
    case IntrinsicKind::ConstantRelease:
    case IntrinsicKind::TextViewNarrow:
    case IntrinsicKind::AsyncTaskReady:
    case IntrinsicKind::AsyncTaskFrame:
    case IntrinsicKind::AsyncTaskTake:
    case IntrinsicKind::AsyncTaskRelease:
    case IntrinsicKind::AsyncTaskAdopt:
    case IntrinsicKind::AsyncGroupMake:
    case IntrinsicKind::AsyncGroupSlot:
    case IntrinsicKind::AsyncGroupRelease:
    case IntrinsicKind::AsyncWakerNone:
    case IntrinsicKind::AsyncWakerIsNone:
    case IntrinsicKind::AsyncWakerDone:
    case IntrinsicKind::AsyncWakerNext:
    case IntrinsicKind::AsyncWakerSetNext:
    case IntrinsicKind::AsyncWakerWaiter:
    case IntrinsicKind::AsyncWakerSetWaiter:
    case IntrinsicKind::AsyncWakerWait:
    case IntrinsicKind::AsyncWakerSetWait:
    case IntrinsicKind::AsyncWakerSibling:
    case IntrinsicKind::AsyncWakerSetSibling:
    case IntrinsicKind::AsyncWakerFlags:
    case IntrinsicKind::AsyncWakerSetFlags:
    case IntrinsicKind::AsyncWakerPark:
    case IntrinsicKind::AsyncWakerSetPark:
    case IntrinsicKind::AsyncWakerWaitToken:
    case IntrinsicKind::AsyncWakerSetWaitToken:
    case IntrinsicKind::AsyncWakerGroup:
    case IntrinsicKind::AsyncWakerSetGroup:
    case IntrinsicKind::AsyncWakerResume:
    case IntrinsicKind::AsyncReportBegin:
    case IntrinsicKind::AsyncWakerReport:
    case IntrinsicKind::AsyncFailureCleanupActive:
    case IntrinsicKind::ConstantConstructText:
    case IntrinsicKind::ConstantDestroyChars:
    case IntrinsicKind::Count:
      return {};
    }
    return {};
  }

  // The type a value has in the check, and whether MIR hid its reference.
  std::pair<SemanticType, bool> valueType(MirValueId id) const {
    const MirValue *value = body.findValue(id);
    if (!value)
      return {SemanticType::Unknown, false};
    const SemanticType &plain = value->info.type;
    const MirInstruction *definition =
        id < definitions.size() ? definitions[id] : nullptr;
    if (!definition || plain.kind == Kind::Reference)
      return {plain, false};
    const auto reference = [&](AccessMode access) {
      return std::pair{SemanticType::referenceTo(plain, access), true};
    };
    if (definition->kind == MirInstructionKind::CallInput &&
        borrows(definition->callInputKind))
      return reference(mutates(definition->callInputKind)
                           ? AccessMode::Mutable
                           : AccessMode::ReadOnly);
    if (definition->kind == MirInstructionKind::Call) {
      if (definition->intrinsic != IntrinsicKind::None) {
        // The pointer's signature says it, as a function's own does.
        if (definition->intrinsic == IntrinsicKind::FunctionPointerInvoke &&
            !definition->operands.empty()) {
          const SemanticType *pointer = &definition->operands.front().type;
          for (int depth = 0; depth < 3 && !pointer->arguments.empty(); ++depth)
            pointer = &pointer->arguments.front();
          if (pointer->kind == Kind::Reference)
            return {*pointer, true};
          return {plain, false};
        }
        if (const auto access = effectOf(definition->intrinsic).reference)
          return reference(*access);
        return {plain, false};
      }
      if (const auto *callee =
              definition->functionTarget
                  ? program.findFunctionInstance(*definition->functionTarget)
                  : nullptr;
          callee && callee->returnType.kind == Kind::Reference)
        return {callee->returnType, true};
      if (const auto *lambda =
              definition->lambdaTarget
                  ? program.findLambda(*definition->lambdaTarget)
                  : nullptr;
          lambda && lambda->returnType.kind == Kind::Reference)
        return {lambda->returnType, true};
    }
    if (definition->operation == MirOperation::PayloadExtract &&
        definition->payloadExtractionKind) {
      const PayloadExtractionKind kind = *definition->payloadExtractionKind;
      if (kind == PayloadExtractionKind::BorrowValue ||
          isStoredReferenceExtraction(kind))
        return reference(value->info.access);
    }
    return {plain, false};
  }

  std::uint32_t valueStorage(MirValueId id) {
    const auto found = storageIndex.find({Root::Value, id});
    if (found != storageIndex.end())
      return found->second;
    if (!body.findValue(id))
      unsupported("a value that the body does not list");
    auto [type, implicit] = valueType(id);
    // A use can be listed before its definition; the definition's
    // instruction decides when the temporary ends.
    const MirInstructionId now = current;
    if (id < definitions.size() && definitions[id])
      current = definitions[id]->id;
    const std::uint32_t made =
        addStorage(Root::Value, id, std::move(type), implicit);
    current = now;
    return made;
  }

  // Once a reference variable keeps a loan's reference, MIR may go on naming
  // the loan where the source names the variable.
  std::unordered_map<MirLoanId, std::uint32_t> keptLoans;
  std::unordered_map<MirLoanId, std::vector<MirPlaceId>> loanPlaces;
  // Loans used without a place of their own.
  std::unordered_set<MirLoanId> unplacedLoans;
  void keepLoan(const MirInstruction &store) {
    const MirOperand &operand = store.operands.front();
    const MirPlace *target = body.findPlace(*store.destination);
    const MirLoan *loan = operand.kind == MirOperandKind::Loan
                              ? body.findLoan(operand.loan)
                              : nullptr;
    if (!loan || loan->entry || !target || !target->projections.empty() ||
        target->root != MirPlaceRootKind::Binding ||
        target->type.kind != Kind::Reference)
      return;
    keptLoans.insert_or_assign(loan->id, rootStorage(*target));
    if (const auto rooted = loanPlaces.find(loan->id);
        rooted != loanPlaces.end())
      for (const MirPlaceId place : rooted->second)
        places.erase(place);
  }

  // A Borrow of a loan whose holder is a class or view, not a reference,
  // makes no reference: it only passes today's loan record on.
  std::optional<std::uint32_t> carrierStorage(const MirInstruction &borrow) {
    if (borrow.kind != MirInstructionKind::Borrow ||
        borrow.operands.size() != 1 ||
        borrow.operands.front().kind != MirOperandKind::Loan ||
        borrow.operands.front().place != 0)
      return std::nullopt;
    const MirOperand &operand = borrow.operands.front();
    if (const MirLoan *loan = body.findLoan(operand.loan);
        operand.value == 0 && loan && loan->entry)
      if (const MirPlace *source = body.findPlace(loan->source);
          source && isCaptured(*source) &&
          resolve(loan->source).typed.type.kind == Kind::Reference)
        return std::nullopt;
    const std::uint32_t storage = operand.value != 0
                                      ? valueStorage(operand.value)
                                      : loanStorage(operand.loan);
    if (storages[storage].typed.type.kind == Kind::Reference)
      return std::nullopt;
    return storage;
  }

  // An operation's result that is destroyed at the end of its full expression.
  // MIR borrows from the value, and past a `?:` it destroys the temporary.
  std::unordered_map<MirTemporaryId, MirValueId> heldResults;
  void holdResult(const MirInstruction &instruction) {
    if (!instruction.result || !instruction.successResultDrop)
      return;
    const auto drop =
        std::find_if(body.dropObligations.begin(), body.dropObligations.end(),
                     [&](const MirDropObligation &one) {
                       return one.id == *instruction.successResultDrop;
                     });
    const MirPlace *place = drop != body.dropObligations.end()
                                ? body.findPlace(drop->place)
                                : nullptr;
    if (!place || place->root != MirPlaceRootKind::Temporary ||
        !place->projections.empty())
      return;
    const auto [found, added] =
        heldResults.emplace(place->temporary, *instruction.result);
    if (!added && found->second != *instruction.result)
      unsupported("a temporary that keeps two results");
  }

  // Whether an operand that names both a place and a loan means the reference
  // that an earlier `borrow` made. The place may have ended since: a return
  // names it after the drops. An instruction that makes a loan of its own
  // names the parent, and borrows the place there.
  bool handedOn(const MirOperand &operand) const {
    const auto found = placedLoans.find(operand.loan);
    return operand.kind == MirOperandKind::Loan && operand.place != 0 &&
           !makesLoan && found != placedLoans.end() &&
           found->second == operand.place && !keptLoans.contains(operand.loan);
  }
  // The place that every user of a borrow names, 0 if they differ. The borrow
  // itself may name only the object it goes through.
  std::unordered_map<MirLoanId, MirPlaceId> placedLoans;
  std::optional<MirPlaceId> placeOf(MirLoanId loan) const {
    const auto found = placedLoans.find(loan);
    return found != placedLoans.end() && found->second != 0
               ? std::optional(found->second)
               : std::nullopt;
  }
  void placeLoan(const MirOperand &operand) {
    const MirInstruction *producer =
        operand.loan < producers.size() ? producers[operand.loan] : nullptr;
    if (!producer || producer->kind != MirInstructionKind::Borrow ||
        producer->result)
      return;
    const auto [found, added] =
        placedLoans.emplace(operand.loan, operand.place);
    if (added || found->second == operand.place)
      namedLoans.insert(operand.loan);
    else
      found->second = 0;
  }
  bool makesLoan = false;
  bool returns = false;

  // The storage that keeps the reference a loan stands for.
  std::uint32_t loanStorage(MirLoanId id) {
    if (const auto kept = keptLoans.find(id); kept != keptLoans.end())
      return kept->second;
    const MirInstruction *producer =
        id < producers.size() ? producers[id] : nullptr;
    if (producer && producer->kind != MirInstructionKind::Borrow &&
        producer->result)
      return valueStorage(*producer->result);
    const auto found = storageIndex.find({Root::Loan, id});
    if (found != storageIndex.end())
      return found->second;
    const MirLoan *loan = body.findLoan(id);
    if (loan && loan->entry)
      // The reference is the parameter itself.
      if (const MirPlace *source = body.findPlace(loan->source);
          source && source->projections.empty())
        return rootStorage(*source);
    if (!producer || !loan) {
      unsupported("a loan without the instruction that makes it");
      return addStorage(Root::Loan, id, SemanticType::Unknown, false);
    }
    if (const auto carrier = carrierStorage(*producer); carrier && !placeOf(id))
      return *carrier;
    SemanticType type = producer->info.type;
    if (const auto place = placeOf(id)) {
      // What the place holds may allow more than the loan does.
      type = resolve(*place).typed.type;
      while (type.kind == Kind::Reference)
        type = SemanticType(type.arguments.front());
    }
    if (type.kind != Kind::Reference)
      type = SemanticType::referenceTo(std::move(type), loan->access);
    return addStorage(Root::Loan, id, std::move(type), true);
  }

  std::uint32_t receiverStorage(const MirPlace &place) {
    const auto found = storageIndex.find({Root::This, 0});
    if (found != storageIndex.end())
      return found->second;
    unsupported("a receiver its scheme does not describe");
    return addStorage(Root::This, 0, place.type, false);
  }

  // Such a place is found through the closure, and never by itself.
  static bool isCaptured(const MirPlace &place) { return place.capture != 0; }

  std::uint32_t rootStorage(const MirPlace &place) {
    if (place.capture != 0) {
      unsupported("a captured variable apart from its closure");
      return receiverStorage(place);
    }
    const auto existing = [&](Root root, std::size_t id,
                              const auto &type) -> std::uint32_t {
      const auto found = storageIndex.find({root, id});
      return found != storageIndex.end() ? found->second
                                         : addStorage(root, id, type(), false);
    };
    switch (place.root) {
    case MirPlaceRootKind::Binding:
      return existing(Root::Binding, place.binding, [&] {
        const auto type = bindingTypes.find(place.binding);
        if (type != bindingTypes.end())
          return type->second;
        unsupported("a variable without a type");
        return SemanticType(Kind::Unknown);
      });
    case MirPlaceRootKind::Temporary:
      if (const auto result = heldResults.find(place.temporary);
          result != heldResults.end())
        return valueStorage(result->second);
      return existing(Root::Temporary, place.temporary, [&] {
        const auto type = temporaryTypes.find(place.temporary);
        if (type != temporaryTypes.end())
          return type->second;
        unsupported("a temporary without a type");
        return SemanticType(Kind::Unknown);
      });
    case MirPlaceRootKind::Symbol:
      return existing(Root::Symbol, place.symbol, [&] {
        // A captured variable is a part of the closure instead.
        const RegionScheme *scheme =
            types.scheme(SchemeOwner::Kind::Variable, place.symbol);
        if (scheme && scheme->variable)
          types.checkSignatures(*scheme->variable);
        for (const MirPlace &other : body.places)
          if (other.root == MirPlaceRootKind::Symbol &&
              other.symbol == place.symbol && other.projections.empty())
            return other.type;
        if (scheme && scheme->variable)
          return scheme->variable->erased;
        unsupported("a global without a type");
        return SemanticType(Kind::Unknown);
      });
    case MirPlaceRootKind::This:
      // A closure's receiver is the closure, not a captured `this`.
      if (body.kind == MirBodyKind::Lambda)
        unsupported("an object that the closure does not capture");
      return receiverStorage(place);
    case MirPlaceRootKind::Value:
      return valueStorage(place.value);
    case MirPlaceRootKind::Loan:
      return loanStorage(place.loan);
    }
    unsupported("a place with an unknown root");
    return receiverStorage(place);
  }

  // ---- Places ----

  void stepThrough(Resolved &at) {
    Projection::Kind kind = Projection::Kind::Raw;
    switch (at.typed.type.kind) {
    case Kind::Reference:
      kind = at.typed.type.referenceAccess == AccessMode::Mutable
                 ? Projection::Kind::MutableReference
                 : Projection::Kind::SharedReference;
      if (!at.typed.regions.empty())
        at.references.emplace_back(at.place.projections.size(),
                                   at.typed.regions.front());
      break;
    case Kind::UniqueOwner:
      kind = Projection::Kind::Owner;
      break;
    case Kind::SharedPointer:
      kind = Projection::Kind::SharedReference;
      break;
    case Kind::RawPointer:
      break;
    default:
      unsupported(std::string("a dereference of a ") +
                  kindName(at.typed.type.kind));
      at.typed = {};
      return;
    }
    at.place.projections.push_back({.kind = kind});
    at.typed = types.referent(at.typed);
  }

  // A captured variable is a part of the closure, which the body reaches
  // through its receiver.
  void enterCapture(Resolved &at, std::size_t index) {
    if (at.typed.type.kind == Kind::Reference)
      stepThrough(at);
    if (at.typed.type.kind != Kind::Lambda ||
        index >= types.captures(at.typed.type)) {
      unsupported("a captured variable that its closure does not list");
      at.typed = {};
      return;
    }
    at.typed = types.capture(at.typed, index);
    at.place.projections.push_back(capturePart(index));
  }

  const Resolved &resolve(MirPlaceId id) {
    const auto known = places.find(id);
    if (known != places.end())
      return known->second;
    Resolved at;
    const MirPlace *found = body.findPlace(id);
    if (!found) {
      unsupported("an operand without a place");
      return places.emplace(id, std::move(at)).first->second;
    }
    const MirPlace &place = *found;
    at.storage =
        place.capture != 0 ? receiverStorage(place) : rootStorage(place);
    at.place.root = at.storage;
    at.typed = storages[at.storage].typed;
    if (place.capture != 0)
      enterCapture(at, place.capture - 1);
    else if (storages[at.storage].implicit ||
             place.root == MirPlaceRootKind::Loan ||
             (place.root == MirPlaceRootKind::This &&
              at.typed.type.kind == Kind::Reference))
      if (at.typed.type.kind == Kind::Reference)
        stepThrough(at);
    at.named = at.place.projections.size() +
               static_cast<std::size_t>(at.typed.type.kind == Kind::Reference);
    for (const MirPlaceProjection &step : place.projections) {
      if (step.kind != MirProjectionKind::Dereference)
        while (at.typed.type.kind == Kind::Reference)
          stepThrough(at);
      switch (step.kind) {
      case MirProjectionKind::Dereference:
      case MirProjectionKind::RawDereference:
        stepThrough(at);
        break;
      case MirProjectionKind::Field: {
        const auto payload = at.typed.type.kind == Kind::Enum
                                 ? types.payloadOf(step.field)
                                 : std::nullopt;
        if (const auto owner = program.findClassByType(at.typed.type);
            payload || (owner != program.classInstances().end() &&
                        owner->unionLayout.has_value()))
          at.alternative = true;
        const bool any = !at.typed.regions.empty();
        Typed inner = types.field(at.typed, step.field);
        if (any && inner.type.kind == Kind::Unknown)
          unsupported("a field its class's scheme does not list");
        at.typed = std::move(inner);
        at.place.projections.push_back(
            payload ? payloadPart(payload->first, payload->second)
                    : fieldPart(step.field));
        break;
      }
      case MirProjectionKind::Base: {
        const auto owner = program.findClassByType(at.typed.type);
        std::size_t position = 0;
        if (owner != program.classInstances().end())
          while (position < owner->bases.size() &&
                 owner->bases[position].instance != step.selection)
            ++position;
        if (owner == program.classInstances().end() ||
            position == owner->bases.size()) {
          unsupported("a base its class does not list");
          at.typed = {};
          break;
        }
        at.typed = types.base(at.typed, position);
        at.place.projections.push_back(basePart(position));
        break;
      }
      case MirProjectionKind::Index:
      case MirProjectionKind::RawIndex: {
        if (at.typed.type.kind == Kind::StringView ||
            at.typed.type.kind == Kind::CString)
          at.typed = {.type = SemanticType::Char};
        else if (at.typed.type.kind == Kind::RawPointer)
          stepThrough(at);
        else if (at.typed.type.kind == Kind::Array)
          at.typed = types.argument(at.typed, 0);
        else {
          unsupported(std::string("an index into a ") +
                      kindName(at.typed.type.kind));
          at.typed = {};
        }
        at.place.projections.push_back(
            step.constantIndex
                ? Projection{Projection::Kind::ConstantElement,
                             *step.constantIndex}
                : Projection{Projection::Kind::Element, step.index});
        break;
      }
      case MirProjectionKind::PackElement: {
        const std::size_t element =
            step.constantIndex ? static_cast<std::size_t>(*step.constantIndex)
                               : 0;
        if (!step.constantIndex)
          unsupported("a pack element without its position");
        at.typed = types.argument(at.typed, element);
        at.place.projections.push_back(
            {Projection::Kind::Part, element * 4 + 3});
        break;
      }
      }
    }
    if (place.type.kind != Kind::Reference)
      while (at.typed.type.kind == Kind::Reference)
        stepThrough(at);
    if (!sameShape(at.typed.type, place.type)) {
      if (!at.typed.regions.empty() || types.slots(place.type) != 0)
        unsupported("a place whose type differs from its declaration");
      at.typed = {.type = place.type,
                  .regions = std::vector<Region>(types.slots(place.type),
                                                 staticRegion)};
    }
    at.typed.type = place.type;
    return places.emplace(id, std::move(at)).first->second;
  }

  // Whether the place lies behind a reference or pointer. A write there does
  // not replace what the root holds: it needs the reference or pointer, whose
  // slots carry what is stored back to the object it came from.
  static bool leavesObject(const Resolved &place) {
    return std::any_of(
        place.place.projections.begin(), place.place.projections.end(),
        [](const Projection &step) {
          return step.kind == Projection::Kind::SharedReference ||
                 step.kind == Projection::Kind::MutableReference ||
                 step.kind == Projection::Kind::Raw;
        });
  }

  void access(Point at, const Resolved &place, AccessKind kind,
              std::string_view what,
              std::optional<LoanIndex> through = std::nullopt) {
    const bool replaces = !leavesObject(place) && (kind == AccessKind::Write ||
                                                   kind == AccessKind::End);
    if (!replaces)
      use(place.storage, at);
    // Nothing in this body borrows a global without being reported.
    if (storages[place.storage].root == Root::Symbol)
      return;
    if (!through && kind == AccessKind::Read)
      if (const auto range = rangeReads.find(current);
          range != rangeReads.end())
        if (const auto loan = exclusiveLoans.find(range->second);
            loan != exclusiveLoans.end())
          through = loan->second;
    accessOperands.resize(output.problem.accesses.size());
    accessOperands.push_back(evaluation);
    output.problem.accesses.push_back({at, place.place, kind, through});
    output.accesses.push_back({current, what});
  }

  LoanIndex addLoan(Point at, const Resolved &place, Region region,
                    bool exclusive) {
    if (place.references.empty())
      storages[place.storage].borrowed = true;
    const Root root = storages[place.storage].root;
    loanOperands.push_back(evaluation);
    output.problem.loans.push_back(
        {.region = region,
         .issued = at,
         .place = place.place,
         .exclusive = exclusive,
         .local = root != Root::This && root != Root::Symbol});
    output.loans.push_back(current);
    if (exclusive)
      exclusiveLoans[current] =
          static_cast<LoanIndex>(output.problem.loans.size() - 1);
    return static_cast<LoanIndex>(output.problem.loans.size() - 1);
  }

  // A new reference to `place`. The slots behind it are the place's own.
  Typed borrow(Point at, const Resolved &place, AccessMode mode,
               std::optional<Reservation> *reserve = nullptr) {
    const bool exclusive = mode == AccessMode::Mutable;
    access(at, place,
           exclusive && !reserve ? AccessKind::Exclusive : AccessKind::Read,
           exclusive ? "a mutable borrow" : "a borrow");
    const Region own = temporaryRegion();
    Typed result{.type = SemanticType::referenceTo(place.typed.type, mode)};
    result.regions.push_back(own);
    result.regions.insert(result.regions.end(), place.typed.regions.begin(),
                          place.typed.regions.end());
    // What was borrowed through a reference stays borrowed for as long as
    // the new one is needed, up to the first read-only reference.
    bool loaned = true;
    const Storage &storage = storages[place.storage];
    std::size_t next = place.references.size();
    for (std::size_t i = place.place.projections.size(); i-- > 0;) {
      const Projection::Kind kind = place.place.projections[i].kind;
      if (kind == Projection::Kind::Raw) {
        // Unsafe code vouches for references made from a pointer.
        loaned = false;
        break;
      }
      const bool shared = kind == Projection::Kind::SharedReference;
      if (next != 0 && place.references[next - 1].first == i) {
        if (i == 0 && storage.root == Root::This && outlivesObject(place))
          break;
        if (i == 0 && storage.root == Root::This &&
            next != place.references.size())
          throughObject.insert(output.problem.flows.size());
        flow(at, place.references[--next].second, own, "a borrow through it");
        if (shared) {
          loaned = false;
          break;
        }
      } else if (shared) {
        loaned = false;
        break;
      }
    }
    if (storage.root == Root::Symbol) {
      const MirPlace *mutablePlace = nullptr;
      for (const MirPlace &other : body.places)
        if (other.root == MirPlaceRootKind::Symbol &&
            other.symbol == storage.id && other.access == AccessMode::Mutable)
          mutablePlace = &other;
      if (loaned && mutablePlace)
        unsupported("a borrow of a mutable global");
      // It ends with its thread, which nothing `static` may outlive.
      const auto &threads = hir.threadLocalStorage();
      const auto owner = std::ranges::find(threads, storage.id,
                                           &HirThreadLocalStorage::symbol);
      if (loaned && owner != threads.end()) {
        const LoanIndex loan = addLoan(at, place, own, exclusive);
        output.problem.loans[loan].local = true;
        output.threadLocals.emplace(
            loan, owner->source ? owner->source->name().lexeme : "");
      }
      return result;
    }
    // Each step of a loop over an array lends another element, for as long as
    // the array is borrowed.
    const bool walked =
        exclusive && !reserve && next != place.references.size() &&
        storage.root == Root::Binding && walkedArrays.contains(storage.id);
    if (loaned && !walked) {
      const LoanIndex loan = addLoan(at, place, own, exclusive && !reserve);
      if (reserve)
        *reserve = Reservation{place, loan, own};
    }
    return result;
  }

  // Whether a borrow in a consuming method goes through a `mut` reference that
  // is a part of the object. It does not need the object any more: whoever
  // consumes that answers for its destructors (consume). One that is known
  // only by its signature is not looked into.
  bool outlivesObject(const Resolved &place) const {
    if (!consuming || place.alternative || place.references.size() < 2)
      return false;
    const auto last = place.place.projections.begin() +
                      static_cast<std::ptrdiff_t>(place.references[1].first);
    return std::all_of(place.place.projections.begin() + 1, last,
                       [](const Projection &step) {
                         return step.kind == Projection::Kind::Part;
                       });
  }
  bool consuming = false;

  // The flows that tie a borrow to the receiver's own reference although it
  // goes through a `mut` reference that the object keeps.
  std::unordered_set<std::size_t> throughObject;

  // What LC-5 says of `operator*() mut` depends on its body: whether every
  // element that it returns is made from what its object refers to, and never
  // from the object itself. An overridable one is known only by its signature.
  void findElementSource() {
    const SignatureShape *shape = output.signature;
    if (!shape || !shape->receiver || !hasResult ||
        address.kind != MirBodyKind::Function ||
        shape->receiver->type.kind != Kind::Reference ||
        shape->receiver->type.referenceAccess != AccessMode::Mutable ||
        declaredResult.type.kind != Kind::Reference ||
        declaredResult.type.referenceAccess != AccessMode::Mutable ||
        shape->receiver->regions.front() == staticRegion ||
        shape->result->regions.front() == staticRegion ||
        !elementOperator(*program.findFunctionInstance(address.owner)))
      return;
    const Region position = shape->receiver->regions.front();
    const auto object =
        std::ranges::find_if(output.positionOf, [&](const auto &entry) {
          return entry.second + 1 == position;
        });
    const Region element = declaredResult.regions.front();
    if (object == output.positionOf.end())
      return;
    const auto &flows = output.problem.flows;
    std::vector<Region> pending;
    for (std::size_t i = 0; i < flows.size(); ++i)
      if (output.flows[i].what == "a return" && flows[i].shorter == element)
        pending.push_back(flows[i].longer);
    output.lends = !pending.empty();
    std::unordered_set<Region> seen(pending.begin(), pending.end());
    while (output.lends && !pending.empty()) {
      const Region next = pending.back();
      pending.pop_back();
      output.lends = next != object->first;
      for (std::size_t i = 0; i < flows.size(); ++i)
        if (flows[i].shorter == next && !throughObject.contains(i) &&
            seen.insert(flows[i].longer).second)
          pending.push_back(flows[i].longer);
    }
    // The attribute excuses only what is returned: `element` is the result's
    // own region. What the body keeps under the same name has another.
    if (output.lends && element != object->first &&
        disjoint(*program.findFunctionInstance(address.owner)))
      output.excused = {object->first, element};
  }

  // An `operator*` whose body every call of it runs.
  [[nodiscard]] static bool
  elementOperator(const MirFunctionInstance &function) {
    return function.overloadedOperator == OverloadedOperator::Dereference &&
           !function.virtualMethod && !function.overrideMethod;
  }

  // Whether its class is an `[[unsafe_disjoint]]` cursor.
  [[nodiscard]] bool disjoint(const MirFunctionInstance &function) {
    if (!function.owner)
      return false;
    const auto &classes = hir.classInstances();
    const auto owner =
        std::ranges::find(classes, *function.owner, &HirClassInstance::id);
    return owner != classes.end() && owner->source &&
           std::ranges::any_of(owner->source->attributes(),
                               [](const ClassAttribute &one) {
                                 return one.name.lexeme == "unsafe_disjoint";
                               });
  }

  std::unordered_set<LoanIndex> activated;
  void activate(Point at, const Reservation &reservation, Region region) {
    activated.insert(reservation.loan);
    access(at, reservation.source, AccessKind::Exclusive,
           "the first use of a mutable borrow", reservation.loan);
    // The loan that was reserved forbids the same, from an earlier point on.
    evaluation = 0;
    addLoan(at, reservation.source, region, true);
  }

  // ---- Flows ----

  void relate(Point at, const Typed &from, const Typed &to,
              std::string_view what) {
    // Observe the semantic source after borrowing/reading and base conversion,
    // before variance changes the direction of a constraint.
    if (passingRank && from.regions.size() == to.regions.size())
      for (std::size_t i = 0;
           i < passingRank->signature.shape.rankInputs.size(); ++i) {
        const auto &input = passingRank->signature.shape.rankInputs[i];
        if (input.input == passingInput && input.slot < from.regions.size())
          passingRank->sources[i] = from.regions[input.slot];
      }
    if (!types.flows(
            from, to,
            [&](Region longer, Region shorter) {
              flow(at, longer, shorter, what);
            },
            [&](Region given, Region place, SlotKind kind) {
              joinCallables(at, given, place, kind, what);
            }))
      unsupported("a flow between types with different slots");
  }

  // A class value seen as one of its bases. The slots that disappear from
  // the type must outlive `hidden`.
  std::optional<Typed> asBase(Point at, const Typed &object,
                              const SemanticType &target, Region hidden,
                              std::string_view what) {
    return projectBase(object, target, hidden,
                       [&](Region longer, Region shorter) {
                         flow(at, longer, shorter, what);
                       });
  }

  template <class Hide>
  std::optional<Typed> projectBase(const Typed &object,
                                   const SemanticType &target, Region hidden,
                                   const Hide &hide) {
    if (sameShape(object.type, target))
      return Typed{.type = target, .regions = object.regions};
    if (object.type.kind != Kind::Class)
      return std::nullopt;
    const auto owner = program.findClassByType(object.type);
    if (owner == program.classInstances().end())
      return std::nullopt;
    for (std::size_t i = 0; i < owner->bases.size(); ++i) {
      const std::vector<std::pair<SchemeMember, Typed>> members =
          types.members(object);
      for (const auto &[member, inner] : members)
        if (member.kind == SchemeMember::Kind::Base && member.selection == i)
          if (auto found = projectBase(inner, target, hidden, hide)) {
            for (const Region region : object.regions)
              if (std::find(found->regions.begin(), found->regions.end(),
                            region) == found->regions.end())
                hide(region, hidden);
            return found;
          }
    }
    return std::nullopt;
  }

  // Whether `to` allows changes through a reference that `from` only reads.
  static bool strengthens(const SemanticType &from, const SemanticType &to) {
    if (from.kind != to.kind || from.kind == Kind::FunctionSignature ||
        from.kind == Kind::Lambda || from.kind == Kind::Function)
      return false;
    if (from.kind == Kind::Reference &&
        from.referenceAccess == AccessMode::ReadOnly &&
        to.referenceAccess == AccessMode::Mutable)
      return true;
    for (std::size_t i = 0;
         i < std::min(from.arguments.size(), to.arguments.size()); ++i)
      if (strengthens(from.arguments[i], to.arguments[i]))
        return true;
    return false;
  }

  void assign(Point at, const Typed &to, Typed from, std::string_view what) {
    owe(from);
    owe(to);
    convertAssignment<true>(
        to, std::move(from),
        [&](const Typed &source) { relate(at, source, to, what); },
        [&](Region longer, Region shorter) { flow(at, longer, shorter, what); },
        [&](const Typed &untyped) {
          regained.insert(regained.end(), to.regions.begin(), to.regions.end());
          leave(untyped, Unrelated::Untyped);
          leave(to, Unrelated::Untyped);
        });
  }

  // Normalize reads, base projections and erased pointers in one place.
  // Replay uses the same type rules without issuing loans or marking slots.
  template <bool Emit, class Transfer, class Hide, class Untyped>
  bool convertAssignment(const Typed &to, Typed from, const Transfer &transfer,
                         const Hide &hide, const Untyped &untyped) {
    if (from.type.kind == Kind::NullPtr) {
      if constexpr (Emit)
        leave(to, Unrelated::Null);
      return true;
    }
    if (from.type.kind == Kind::Reference && to.type.kind != Kind::Reference) {
      // The value behind the reference is read.
      if constexpr (Emit) {
        if (!from.regions.empty())
          relates(from.regions.front());
      }
      from = types.referent(from);
    }
    // The loan behind such a flow would allow other reads.
    if (strengthens(from.type, to.type)) {
      if constexpr (Emit)
        unsupported("a read-only reference that becomes a `mut` one");
      else
        return false;
    }
    // Only a type that names no lifetime on either side is done here: an
    // interface can hide what its object borrows.
    if (from.regions.empty() && to.regions.empty() &&
        to.type.kind != Kind::Reference)
      return true;
    if (sameShape(from.type, to.type)) {
      transfer(from);
      return true;
    }
    const auto text = [](Kind kind) {
      return kind == Kind::StringView || kind == Kind::CString;
    };
    if (text(from.type.kind) && text(to.type.kind)) {
      transfer({to.type, from.regions});
      return true;
    }
    if (to.type.kind == from.type.kind && !to.type.arguments.empty() &&
        !from.type.arguments.empty()) {
      const Kind kind = to.type.kind;
      const SemanticType &target = to.type.arguments.front();
      if (kind == Kind::Reference && !from.regions.empty() &&
          !to.regions.empty()) {
        if (auto base = projectBase(types.referent(from), target,
                                    to.regions.front(), hide)) {
          Typed seen{.type = to.type, .regions = {from.regions.front()}};
          seen.regions.insert(seen.regions.end(), base->regions.begin(),
                              base->regions.end());
          transfer(seen);
          return true;
        }
      } else if (kind == Kind::UniqueOwner || kind == Kind::SharedPointer) {
        if (auto base = projectBase(types.argument(from, 0), target,
                                    staticRegion, hide)) {
          transfer({to.type, std::move(base->regions)});
          return true;
        }
      } else if (kind == Kind::RawPointer) {
        if (auto base = projectBase(types.argument(from, 0), target,
                                    staticRegion, hide)) {
          transfer({to.type, std::move(base->regions)});
          return true;
        }
        // A pointer to bytes names no slots, and one that gets a type again
        // has to show where its object's come from (checkRegained).
        if (from.regions.empty() || to.regions.empty()) {
          untyped(from);
          return true;
        }
      }
    }
    if (auto base = projectBase(from, to.type, staticRegion, hide)) {
      transfer(*base);
      return true;
    }
    if constexpr (Emit)
      unsupported(std::string("a conversion from a ") +
                  kindName(from.type.kind) + " to a " + kindName(to.type.kind));
    return false;
  }

  // A value that borrows nothing from the body. A slot that allows changes
  // must stay open to later stores.
  Typed constant(const SemanticType &type) {
    Typed value{.type = type};
    const TypeLayout layout = types.layout(type);
    for (std::size_t i = 0; i < layout.count; ++i)
      value.regions.push_back(layout.kinds[i] == SlotKind::Value &&
                                      layout.variance[i] ==
                                          RegionVariance::Covariant
                                  ? staticRegion
                                  : slotRegion(layout.kinds[i]));
    return value;
  }
  Region slotRegion(SlotKind kind) {
    const Region region = temporaryRegion();
    if (kind != SlotKind::Value)
      leaveUndecided(region);
    return region;
  }

  // `slot` is the type of what the value goes into, where that is known.
  Typed evaluate(const MirOperand &operand, Point at,
                 std::optional<Reservation> *reserve = nullptr,
                 const SemanticType *slot = nullptr) {
    ++evaluated;
    evaluation = ++evaluations;
    const bool staged = stagedAt < stagedEnd && needsOperandPoint(operand) &&
                        &operand != receiverOperand;
    const auto evaluatedAt = staged ? stagedAt : at;
    if (observingCall)
      observingCall->inputs.emplace_back(operand.value, evaluatedAt);
    Typed value = evaluateFor(operand, evaluatedAt, reserve, slot);
    evaluation = 0;
    owe(value);
    if (staged) {
      value = park(std::move(value), stagedAt++, at, &operand);
      owe(value);
    }
    return value;
  }
  Typed evaluate(const MirOperand &operand, Point at,
                 const SemanticType &slot) {
    return evaluate(operand, at, nullptr, &slot);
  }

  Typed evaluateFor(const MirOperand &operand, Point at,
                    std::optional<Reservation> *reserve,
                    const SemanticType *slot) {
    // What a new reference allows is what the slot that keeps it allows. MIR
    // may name the operation after a weaker use.
    const auto allowed = [&](AccessMode mode) {
      return slot && slot->kind == Kind::Reference ? slot->referenceAccess
                                                   : mode;
    };
    switch (operand.kind) {
    case MirOperandKind::Value: {
      const std::uint32_t storage = valueStorage(operand.value);
      if (const auto deferred = deferredReceiver(operand.value)) {
        const AccessMode mode = storages[storage].typed.type.referenceAccess;
        assign(at, storages[storage].typed, borrow(at, *deferred, mode),
               "a receiver after its arguments");
      }
      use(storage, at);
      const Typed &value = storages[storage].typed;
      // A reserved mutable borrow starts with its first use, whatever uses it.
      if (const auto pending = reservations.find(operand.value);
          pending != reservations.end())
        activate(at, pending->second, value.regions.front());
      return value;
    }
    case MirOperandKind::Constant:
      return constant(operand.type);
    case MirOperandKind::Address: {
      const Resolved &place = resolve(operand.place);
      use(place.storage, at);
      Typed result{.type = operand.type, .regions = place.typed.regions};
      if (operand.type.kind != Kind::RawPointer)
        result.type = SemanticType::rawPointerTo(place.typed.type);
      return result;
    }
    case MirOperandKind::Copy: {
      const Resolved place = resolve(operand.place);
      if (place.typed.type.kind == Kind::Reference &&
          place.typed.type.referenceAccess == AccessMode::Mutable) {
        // A copy of a `mut` reference borrows through it.
        Resolved inner = place;
        stepThrough(inner);
        relates(place.typed.regions.front());
        return borrow(at, inner, AccessMode::Mutable);
      }
      access(at, place, AccessKind::Read, "a read");
      return place.typed;
    }
    case MirOperandKind::Move: {
      const Resolved &place = resolve(operand.place);
      access(at, place, AccessKind::Exclusive, "a move");
      const Storage &storage = storages[place.storage];
      if (place.place.projections.empty() && storage.variable != noVariable)
        output.problem.variables[storage.variable].moves.push_back(at);
      return place.typed;
    }
    case MirOperandKind::BorrowRead:
    case MirOperandKind::BorrowWrite: {
      Resolved place = resolve(operand.place);
      while (place.typed.type.kind == Kind::Reference)
        stepThrough(place);
      const AccessMode mode = allowed(
          operand.kind == MirOperandKind::BorrowWrite ? AccessMode::Mutable
                                                      : AccessMode::ReadOnly);
      return borrow(at, place, mode,
                    mode == AccessMode::Mutable ? reserve : nullptr);
    }
    case MirOperandKind::Loan: {
      if (handedOn(operand)) {
        const std::uint32_t storage = loanStorage(operand.loan);
        use(storage, at);
        return storages[storage].typed;
      }
      const MirLoan *loan = body.findLoan(operand.loan);
      AccessMode mode = loan ? loan->access : AccessMode::ReadOnly;
      if (operand.type.kind == Kind::Reference)
        mode = operand.type.referenceAccess;
      mode = allowed(mode);
      if (mode != AccessMode::Mutable)
        reserve = nullptr;
      if (operand.place != 0) {
        Resolved place = resolve(operand.place);
        while (place.typed.type.kind == Kind::Reference)
          stepThrough(place);
        return borrow(at, place, mode, reserve);
      }
      if (loan && loan->entry)
        if (const MirPlace *source = body.findPlace(loan->source);
            source && (!source->projections.empty() || isCaptured(*source))) {
          // A reference inside a parameter, such as an element of a pack, or
          // one that a closure captured.
          Resolved place = resolve(loan->source);
          if (place.typed.type.kind != Kind::Reference) {
            use(place.storage, at);
            return place.typed;
          }
          stepThrough(place);
          return borrow(at, place, mode, reserve);
        }
      const std::uint32_t storage = loanStorage(operand.loan);
      if (storages[storage].root == Root::Loan ||
          (returns && storages[storage].typed.type.kind == Kind::Reference)) {
        // The reference is handed on, not borrowed from again. The variable
        // that a return names has ended.
        use(storage, at);
        return storages[storage].typed;
      }
      Resolved place{.storage = storage,
                     .place = {.root = storage},
                     .typed = storages[storage].typed};
      if (place.typed.type.kind != Kind::Reference) {
        // The holder itself is handed on.
        use(storage, at);
        return place.typed;
      }
      stepThrough(place);
      return borrow(at, place, mode, reserve);
    }
    }
    unsupported("an operand of an unknown kind");
    return {};
  }

  // Keeps an operand from one point to the next.
  Typed park(Typed value, Point at, Point until,
             const MirOperand *operand = nullptr) {
    if (value.regions.empty())
      return value;
    const std::uint32_t storage =
        addStorage(Root::Scratch, storages.size(), value.type, false);
    const auto first = output.problem.flows.size();
    const auto firstCallable = callableFlows.size();
    relate(at, value, storages[storage].typed, "a value");
    if (trackingInputs && operand && operand->kind == MirOperandKind::Value) {
      auto [record, fresh] = parkedInputs.emplace(
          operand->value,
          ParkedInput{storage, first, output.problem.flows.size(),
                      firstCallable, callableFlows.size()});
      if (!fresh)
        record->second.unique = false;
    }
    define(storage, at);
    use(storage, until);
    return storages[storage].typed;
  }

  void define(std::uint32_t storage, Point at) {
    storages[storage].filled = true;
    begun.emplace_back(storage, at);
    if (storages[storage].variable != noVariable)
      output.problem.variables[storages[storage].variable]
          .definitions.push_back(at);
  }
  std::vector<std::pair<std::uint32_t, Point>> begun;
  // Where each value is made, also if it borrows nothing.
  std::vector<std::pair<MirValueId, Point>> results;

  // A place whose object was dropped, or whose storage ended, is not there
  // any more. What the source evaluates before that must not be read or
  // borrowed after it: no destructor would conflict with such a borrow.
  std::vector<std::uint32_t> dropped;
  void checkEnded() {
    enum class Event : std::uint8_t { Begins, Touched, Ends };
    std::map<std::uint32_t, std::map<Point, Event>> events;
    const auto note = [&](std::uint32_t storage, Point at, Event event) {
      const auto [found, added] = events[storage].emplace(at, event);
      if (!added)
        found->second = std::min(found->second, event);
    };
    std::set<std::uint32_t> ending;
    std::set<std::pair<std::uint32_t, Point>> ends;
    for (const Access &one : output.problem.accesses)
      if (one.kind == AccessKind::End && one.place.projections.empty()) {
        ending.insert(one.place.root);
        ends.emplace(one.place.root, one.at);
      }
    for (const auto &[storage, at] : begun)
      if (ending.contains(storage))
        note(storage, at, Event::Begins);
    for (const auto &[value, at] : results)
      if (const auto storage = storageIndex.find({Root::Value, value});
          storage != storageIndex.end() && ending.contains(storage->second))
        note(storage->second, at, Event::Begins);
    for (const Access &one : output.problem.accesses)
      if (one.kind != AccessKind::EndBody && ending.contains(one.place.root) &&
          !ends.contains({one.place.root, one.at}))
        note(one.place.root, one.at,
             one.kind == AccessKind::Write ? Event::Begins
             : one.kind == AccessKind::End ? Event::Ends
                                           : Event::Touched);
    const std::vector<Block> &blocks = output.problem.blocks;
    for (const auto &[storage, at] : ends) {
      const auto found = events.find(storage);
      if (found == events.end())
        continue;
      // Whether the first event from `from` on in the block is a touch, or
      // there is none and the walk goes on.
      const auto first = [&](Point from, Point last) -> std::optional<Event> {
        const auto next = found->second.lower_bound(from);
        return next == found->second.end() || next->first > last
                   ? std::nullopt
                   : std::optional(next->second);
      };
      const auto start = std::upper_bound(blocks.begin(), blocks.end(), at,
                                          [](Point point, const Block &block) {
                                            return point < block.first;
                                          }) -
                         1;
      std::optional<Event> met = first(at + 1, start->last);
      std::vector<std::uint32_t> work;
      if (!met)
        work = start->successors;
      std::set<std::uint32_t> seen(work.begin(), work.end());
      while (!work.empty() && met != Event::Touched) {
        const Block &block = blocks[work.back()];
        work.pop_back();
        met = first(block.first, block.last);
        if (!met)
          for (const std::uint32_t after : block.successors)
            if (seen.insert(after).second)
              work.push_back(after);
      }
      if (met == Event::Touched)
        return unsupported("a place that is used after its end");
    }
  }

  void defineResult(const MirInstruction &instruction, Point at, Typed value,
                    std::string_view what) {
    if (instruction.result) {
      const std::uint32_t storage = valueStorage(*instruction.result);
      define(storage, at);
      assign(at, storages[storage].typed, value, what);
    }
  }

  void store(MirPlaceId destination, Typed value, Point at, bool replaces,
             std::string_view what) {
    const Resolved target = resolve(destination);
    storages[target.storage].filled = true;
    if (replaces) {
      access(at, target, AccessKind::Write, "an assignment");
      if (types.destroys(target.typed.type)) {
        destroyPart(target, at);
        if (target.place.projections.empty()) {
          // The old value is destroyed first, and its borrows end there.
          const Point after = nextPoint();
          value = park(std::move(value), at, after);
          at = after;
        }
      }
    } else if (leavesObject(target)) {
      use(target.storage, at);
    }
    if (target.place.projections.empty())
      define(target.storage, at);
    assign(at, target.typed, std::move(value), what);
  }

  // A loan made through a reference names what the variable referred to then.
  // Once the variable is overwritten as a whole, the same place is another
  // object. Whoever still uses the loan also holds the lifetime of the old
  // reference, which protects the old object.
  void retireLoans() {
    for (LoanIndex loan = 0; loan < output.problem.loans.size(); ++loan) {
      const Place &place = output.problem.loans[loan].place;
      if (std::ranges::none_of(place.projections, [](const Projection &step) {
            return step.kind == Projection::Kind::MutableReference;
          }))
        continue;
      if (const auto &variable = storages[place.root].variable;
          variable != noVariable)
        for (const Point at : output.problem.variables[variable].definitions)
          output.problem.retired.emplace_back(loan, at);
    }
  }

  // The accesses and needs of destroying what `place` holds (LC-8).
  void destroyPart(const Resolved &place, Point at) {
    if (place.place.projections.empty()) {
      const Storage &storage = storages[place.storage];
      if (storage.variable != noVariable)
        output.problem.variables[storage.variable].drops.push_back(at);
    } else {
      use(place.storage, at);
    }
    for (const std::vector<Projection> &path :
         types.writingParts(place.typed.type)) {
      Place part = place.place;
      part.projections.insert(part.projections.end(), path.begin(), path.end());
      if (storages[place.storage].root == Root::Symbol)
        return;
      output.problem.accesses.push_back(
          {at, std::move(part), AccessKind::Exclusive, std::nullopt});
      output.accesses.push_back({current, "a destructor"});
    }
  }

  // ---- The signature ----

  static bool ownLoan(const MirInstruction &instruction) {
    return instruction.loan &&
           (instruction.operands.empty() ||
            instruction.operands.front().kind != MirOperandKind::Loan ||
            instruction.operands.front().loan != *instruction.loan);
  }

  void index() {
    definitions.assign(body.values.size() + 1, nullptr);
    valueUses.assign(body.values.size() + 1, 0);
    producers.assign(body.loans.size() + 1, nullptr);
    std::vector<const MirOperand *> placed;
    std::vector<const MirOperand *> keepers;
    const auto named = [&](const MirOperand &operand) {
      if (operand.kind == MirOperandKind::Value &&
          operand.value < valueUses.size())
        ++valueUses[operand.value];
      if (operand.kind != MirOperandKind::Loan)
        return;
      if (operand.place == 0) {
        namedLoans.insert(operand.loan);
        unplacedLoans.insert(operand.loan);
      } else if (!makesLoan) {
        placed.push_back(&operand);
      }
    };
    for (const MirBlock &block : body.blocks) {
      std::unordered_set<MirLoanId> waiting;
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if (instruction.result && *instruction.result < definitions.size())
          definitions[*instruction.result] = &instruction;
        holdResult(instruction);
        if (instruction.loan && *instruction.loan < producers.size() &&
            (instruction.kind == MirInstructionKind::Borrow ||
             instruction.result)) {
          const MirInstruction *&producer = producers[*instruction.loan];
          if (instruction.kind != MirInstructionKind::ActivateBorrow &&
              instruction.kind != MirInstructionKind::EndBorrow && !producer)
            producer = &instruction;
        }
        makesLoan = ownLoan(instruction);
        if (instruction.receiver) {
          named(*instruction.receiver);
          if (instruction.kind == MirInstructionKind::Call &&
              instruction.receiver->kind == MirOperandKind::Value)
            receiverCalls.insert(instruction.receiver->value);
        }
        if (instruction.kind == MirInstructionKind::Borrow &&
            instruction.loan && !instruction.result)
          waiting.insert(*instruction.loan);
        // The first store behind a borrow names the borrowed place. Later ones
        // may name it through the variable that this one fills, and borrow
        // again from there.
        if (instruction.kind == MirInstructionKind::Initialize &&
            instruction.operands.size() == 1 && instruction.destination &&
            instruction.operands.front().kind == MirOperandKind::Loan &&
            instruction.operands.front().place != 0)
          if (const MirPlace *target = body.findPlace(*instruction.destination);
              target && target->root == MirPlaceRootKind::Binding &&
              target->projections.empty() &&
              target->type.kind == Kind::Reference &&
              waiting.erase(instruction.operands.front().loan) != 0)
            keepers.push_back(&instruction.operands.front());
        for (const MirOperand &operand : instruction.operands)
          named(operand);
      }
      makesLoan = false;
      if (block.terminator.value)
        named(*block.terminator.value);
      for (const auto *list :
           {&block.terminator.targetArguments, &block.terminator.elseArguments})
        for (const MirOperand &operand : *list)
          named(operand);
      for (const MirSwitchTarget &target : block.terminator.switchTargets)
        for (const MirOperand &operand : target.arguments)
          named(operand);
    }
    for (const MirOperand *operand : keepers)
      placeLoan(*operand);
    std::erase_if(placed, [&](const MirOperand *operand) {
      return placedLoans.contains(operand->loan);
    });
    for (const MirOperand *operand : placed)
      placeLoan(*operand);
    for (const MirPlace &place : body.places) {
      if (place.root == MirPlaceRootKind::Loan) {
        namedLoans.insert(place.loan);
        loanPlaces[place.loan].push_back(place.id);
      }
      if (!place.projections.empty())
        continue;
      if (place.root == MirPlaceRootKind::Binding)
        bindingTypes.try_emplace(place.binding, place.type);
      if (place.root == MirPlaceRootKind::Temporary)
        temporaryTypes.try_emplace(place.temporary, place.type);
    }
    findDormantLoans();
    findRangeReads();
    findLoopElements();
    if (!body.scopeEnds.recorded) {
      if (!bindingTypes.empty())
        unsupported("a body without its variables' scopes");
      return;
    }
    // A variable without a place holds nothing and nothing borrows it.
    std::map<std::pair<MirBlockId, MirInstructionId>, std::set<HirBindingId>>
        scopes;
    for (const MirScopeEnd &end : body.scopeEnds.ends)
      if (bindingTypes.contains(end.binding))
        scopes[{end.point.block, end.point.instruction}].insert(end.binding);
    std::unordered_set<HirBindingId> dropped;
    for (const MirDropObligation &drop : body.dropObligations)
      if (drop.binding != 0)
        dropped.insert(drop.binding);
    for (const auto &[after, bindings] : scopes)
      placeEnds(after.first, after.second, {bindings.begin(), bindings.end()},
                dropped);
  }

  // `grid[0][1] = value` evaluates `grid[0]` for a reference that is only used
  // to make the assigned one. Both wait for the assignment: until then
  // nothing goes through them, and reading what they borrow is harmless.
  std::map<MirLoanId, MirLoanId> dormantLoans;
  void findDormantLoans() {
    for (const MirLoan &assigned : body.loans) {
      if (!assigned.twoPhase)
        continue;
      const MirInstruction *made =
          assigned.id < producers.size() ? producers[assigned.id] : nullptr;
      while (made && made->kind == MirInstructionKind::Call && made->receiver) {
        const MirOperand *receiver = &*made->receiver;
        if (receiver->kind == MirOperandKind::Value) {
          const MirInstruction *input = definitionOf(receiver->value);
          if (!input || input->kind != MirInstructionKind::CallInput ||
              input->operands.size() != 1)
            break;
          receiver = &input->operands.front();
        }
        const MirPlace *place = body.findPlace(receiver->place);
        if (!place || place->root != MirPlaceRootKind::Loan ||
            loanPlaces[place->loan].size() != 1 ||
            unplacedLoans.contains(place->loan) ||
            !body.findLoan(place->loan) ||
            body.findLoan(place->loan)->access != AccessMode::Mutable)
          break;
        dormantLoans.emplace(place->loan, assigned.id);
        made =
            place->loan < producers.size() ? producers[place->loan] : nullptr;
      }
    }
  }

  // A range loop asks for its end right after its iterator, which may borrow
  // the range mutably but has not been used yet. The question may look at
  // the range if its answer keeps nothing of it.
  std::unordered_map<MirInstructionId, MirInstructionId> rangeReads;
  std::unordered_map<MirInstructionId, LoanIndex> exclusiveLoans;
  void findRangeReads() {
    if (body.rangeIterations.empty())
      return;
    std::unordered_map<MirPlaceId, const MirInstruction *> stored;
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions)
        if (!instruction.tombstone && instruction.destination &&
            instruction.kind == MirInstructionKind::Initialize &&
            instruction.operands.size() == 1 &&
            instruction.operands.front().kind == MirOperandKind::Value)
          stored.emplace(*instruction.destination,
                         definitionOf(instruction.operands.front().value));
    for (const MirRangeIteration &range : body.rangeIterations) {
      const auto begin = stored.find(range.iterator);
      const auto end = stored.find(range.sentinel);
      if (begin == stored.end() || end == stored.end() || !begin->second ||
          !end->second || types.slots(range.sentinelType) != 0 ||
          end->second->kind != MirInstructionKind::Call ||
          !end->second->receiver)
        continue;
      MirInstructionId reads = end->second->id;
      if (end->second->receiver->kind == MirOperandKind::Value)
        if (const MirInstruction *input =
                definitionOf(end->second->receiver->value))
          reads = input->id;
      rangeReads.emplace(reads, begin->second->id);
      // A stable staged receiver takes its borrow at the call itself.
      rangeReads.emplace(end->second->id, begin->second->id);
    }
  }

  // LC-5: the calls of `*` that range loops make for the elements of an
  // `[[unsafe_disjoint]]` cursor. No other call can name a loop's cursor.
  std::unordered_set<MirInstructionId> loopElements;
  // The references through which loops walk fixed arrays.
  std::unordered_set<HirBindingId> walkedArrays;
  void findLoopElements() {
    for (const MirRangeIteration &range : body.rangeIterations) {
      if (range.disjointElements &&
          range.strategy == RangeIterationStrategy::FixedArray)
        if (const MirPlace *carrier = body.findPlace(range.rangeCarrier);
            carrier && carrier->root == MirPlaceRootKind::Binding &&
            carrier->projections.empty())
          walkedArrays.insert(carrier->binding);
      if (!range.disjointElements ||
          range.strategy != RangeIterationStrategy::Structural)
        continue;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions) {
          if (instruction.tombstone || !instruction.receiver ||
              !instruction.functionTarget ||
              instruction.kind != MirInstructionKind::Call)
            continue;
          const MirFunctionInstance *callee =
              program.findFunctionInstance(*instruction.functionTarget);
          const MirOperand *receiver = &*instruction.receiver;
          if (receiver->kind == MirOperandKind::Value) {
            const MirInstruction *input = definitionOf(receiver->value);
            if (!input || input->kind != MirInstructionKind::CallInput ||
                input->operands.size() != 1)
              continue;
            receiver = &input->operands.front();
          }
          if (callee && callee->declaration == range.dereferenceFunction &&
              receiver->kind != MirOperandKind::Value &&
              receiver->place == range.iterator)
            loopElements.insert(instruction.id);
        }
    }
  }

  // Whether an object keeps a `mut` reference, itself or in a part of it.
  bool keepsMutable(const Typed &object, std::size_t depth = 0) {
    if (object.regions.empty() || depth == 16)
      return false;
    if (object.type.kind == Kind::Reference)
      return object.type.referenceAccess == AccessMode::Mutable;
    if (object.type.kind != Kind::Class)
      return false;
    return std::ranges::any_of(types.members(object), [&](const auto &member) {
      return keepsMutable(member.second, depth + 1);
    });
  }

  // LC-5: what a range loop's element borrows instead of the cursor: all that
  // the cursor holds the range for. Outside a loop the attribute grants
  // nothing. An element whose written lifetime the body had to be excused for
  // then borrows the cursor as well.
  std::optional<Region> elementOf(const MirInstruction &instruction,
                                  std::pair<MirBodyKind, std::size_t> callee,
                                  const SignatureShape &signature,
                                  const Typed &result, const Typed &receiver,
                                  Point at) {
    if (!signature.receiver || result.type.kind != Kind::Reference ||
        signature.receiver->type.kind != Kind::Reference)
      return std::nullopt;
    if (signature.result->regions.front() !=
        signature.receiver->regions.front()) {
      const MirFunctionInstance *function =
          callee.first == MirBodyKind::Function
              ? program.findFunctionInstance(callee.second)
              : nullptr;
      if (loopElements.contains(instruction.id) || lends(callee) || !function ||
          !elementOperator(*function) || !disjoint(*function))
        return std::nullopt;
      const Region element = temporaryRegion();
      flow(at, result.regions.front(), element, "an element of a cursor");
      flow(at, receiver.regions.front(), element, "an element of a cursor");
      return element;
    }
    if (!loopElements.contains(instruction.id) || !lends(callee) ||
        std::count(signature.result->regions.begin(),
                   signature.result->regions.end(),
                   signature.result->regions.front()) != 1)
      return std::nullopt;
    const Typed cursor = types.referent(receiver);
    if (!keepsMutable(cursor))
      return std::nullopt;
    const Region element = temporaryRegion();
    for (const Region held : cursor.regions)
      flow(at, held, element, "an element of a loop");
    return element;
  }

  // The debug tables end a scope's variables together, before its drops run.
  // In the language they end one by one, the last declared first, so a
  // variable ends after the drops of those declared after it (LC-8).
  std::set<std::tuple<MirBlockId, MirInstructionId, HirBindingId>> placedEnds;
  // Paths that enter a block with the same variables left go on alike.
  std::set<std::pair<MirBlockId, std::vector<HirBindingId>>> placedPaths;
  void placeEnds(MirBlockId block, MirInstructionId after,
                 std::vector<HirBindingId> pending,
                 const std::unordered_set<HirBindingId> &dropped) {
    struct Path {
      MirBlockId block;
      MirInstructionId after;
      std::vector<HirBindingId> pending;
    };
    std::vector<Path> paths{{block, after, std::move(pending)}};
    while (!paths.empty()) {
      Path path = std::move(paths.back());
      paths.pop_back();
      const auto end = [&](std::size_t from) {
        std::vector<HirBindingId> &ends = endsAfter[{path.block, path.after}];
        // Paths that share their drops share these ends.
        for (std::size_t i = from; i < path.pending.size(); ++i)
          if (placedEnds.emplace(path.block, path.after, path.pending[i])
                  .second)
            ends.push_back(path.pending[i]);
        path.pending.resize(from);
      };
      auto waiting = std::count_if(
          path.pending.begin(), path.pending.end(),
          [&](HirBindingId binding) { return dropped.contains(binding); });
      const MirBlock *at = body.findBlock(path.block);
      if (!at) {
        unsupported("a scope that ends in no block");
        continue;
      }
      auto next = at->instructions.begin();
      if (path.after != 0) {
        next = std::find_if(next, at->instructions.end(),
                            [&](const MirInstruction &instruction) {
                              return instruction.id == path.after;
                            });
        if (next != at->instructions.end())
          ++next;
      }
      for (; next != at->instructions.end() && waiting != 0; ++next) {
        if (next->tombstone)
          continue;
        if (next->kind == MirInstructionKind::Drop && next->destination) {
          const MirPlace *place = body.findPlace(*next->destination);
          const auto found = place && place->projections.empty() &&
                                     place->root == MirPlaceRootKind::Binding
                                 ? std::find(path.pending.begin(),
                                             path.pending.end(), place->binding)
                                 : path.pending.end();
          if (found != path.pending.end()) {
            waiting -= std::count_if(found, path.pending.end(),
                                     [&](HirBindingId binding) {
                                       return dropped.contains(binding);
                                     });
            end(static_cast<std::size_t>(found - path.pending.begin()) + 1);
            path.after = next->id;
            end(path.pending.size() - 1);
          }
          path.after = next->id;
          continue;
        }
        if (next->kind != MirInstructionKind::EndBorrow &&
            next->kind != MirInstructionKind::Lifecycle)
          break;
        path.after = next->id;
      }
      if (next != at->instructions.end() || waiting == 0) {
        end(0);
        continue;
      }
      // At an exit every variable ends in any case.
      for (const MirBlockId target : successors(at->terminator))
        if (target != 0 && placedPaths.emplace(target, path.pending).second)
          paths.push_back({target, 0, path.pending});
    }
  }

  std::vector<Region> positions;

  void enterSignature() {
    SchemeOwner scheme;
    const SemanticType *owner = nullptr;
    const std::vector<SemanticType> *parameters = nullptr;
    const std::vector<HirBindingId> *bindings = nullptr;
    const SemanticType *result = nullptr;
    const MirLambdaInstance *closure = nullptr;
    static const std::vector<SemanticType> noTypes;
    const std::vector<SemanticType> *typeArguments = &noTypes;
    static const std::vector<HirBindingId> noBindings;
    const auto ownerType = [&](HirClassInstanceId id) -> const SemanticType * {
      const MirClassInstance *instance = program.findClassInstance(id);
      return instance ? &instance->type : nullptr;
    };
    switch (address.kind) {
    case MirBodyKind::Function: {
      const MirFunctionInstance *function =
          program.findFunctionInstance(address.owner);
      if (!function)
        return unsupported("a body without its instance");
      scheme = {SchemeOwner::Kind::Function, function->declaration};
      if (function->owner)
        owner = ownerType(*function->owner);
      typeArguments = &function->typeArguments;
      parameters = &function->parameterTypes;
      bindings = &function->parameterBindings;
      result = &function->returnType;
      break;
    }
    case MirBodyKind::Constructor: {
      const MirConstructorInstance *constructor =
          program.findConstructorInstance(address.owner);
      const HirConstructorInstance *declared =
          hir.findConstructorInstance(address.owner);
      if (!constructor || !declared)
        return unsupported("a body without its instance");
      owner = ownerType(constructor->owner);
      if (declared->declaration == 0) {
        enterObject(owner);
        return;
      }
      scheme = {SchemeOwner::Kind::Constructor, declared->declaration};
      typeArguments = &constructor->typeArguments;
      parameters = &constructor->parameterTypes;
      bindings = &constructor->parameterBindings;
      break;
    }
    case MirBodyKind::Destructor: {
      const MirDestructorInstance *destructor =
          program.findDestructorInstance(address.owner);
      if (!destructor)
        return unsupported("a body without its instance");
      owner = ownerType(destructor->owner);
      if (const MirClassInstance *instance =
              program.findClassInstance(destructor->owner))
        scheme = {SchemeOwner::Kind::Destructor, instance->declaration};
      break;
    }
    case MirBodyKind::FieldInitializers:
      enterObject(ownerType(address.owner));
      return;
    case MirBodyKind::StaticFieldInitializers:
    case MirBodyKind::Module:
    case MirBodyKind::ThreadLocalInitializer:
    case MirBodyKind::HostedStartup:
      return;
    case MirBodyKind::Lambda: {
      closure = program.findLambda(address.owner);
      if (!closure)
        return unsupported("a body without its instance");
      bindings = &closure->parameterBindings;
      break;
    }
    }
    const SignatureShape *shape =
        closure ? types.signature(*closure)
                : types.signature(scheme, address.kind, address.owner, owner,
                                  *typeArguments,
                                  parameters ? *parameters : noTypes, result);
    if (!shape)
      return;
    if (context) {
      if (context->address.kind != address.kind ||
          context->address.owner != address.owner || !ordinaryNeeds ||
          context->ordinaryBindsCallables !=
              types.bindsCallables(address.kind, address.owner) ||
          context->shape.rankInputs != shape->rankInputs ||
          context->ordinaryPositions.size() != shape->unwritten.size())
        return unsupported(
            "a rank context without its stable ordinary signature");
      shape = &context->shape;
    }
    output.signature = shape;
    for (std::size_t i = 0; i < shape->unwritten.size(); ++i) {
      positions.push_back(callerRegion());
      output.positionOf.emplace(positions.back(), i);
    }
    const auto region = [&](Region number) {
      return number == staticRegion || number == boundRegion
                 ? number
                 : positions[number - 1];
    };
    for (const auto &[longer, shorter] : shape->declared)
      output.problem.known.emplace_back(region(longer), region(shorter));

    if (context)
      for (const auto &[longer, shorter] : *ordinaryNeeds) {
        if (longer >= context->ordinaryPositions.size() ||
            (shorter != staticSlotPosition &&
             shorter >= context->ordinaryPositions.size()))
          return unsupported("a rank context without all ordinary needs");
        const Region from = context->ordinaryPositions[longer];
        const Region to = shorter == staticSlotPosition
                              ? staticRegion
                              : context->ordinaryPositions[shorter];
        if (from == staticRegion || from == boundRegion ||
            from > positions.size() || to == boundRegion ||
            to > positions.size())
          return unsupported("a rank context that cannot map an ordinary need");
        output.problem.known.emplace_back(region(from), region(to));
      }

    if (shape->receiver) {
      if (const MirFunctionInstance *function =
              address.kind == MirBodyKind::Function
                  ? program.findFunctionInstance(address.owner)
                  : nullptr)
        consuming = shape->receiver->type.kind != Kind::Reference &&
                    !function->virtualMethod && !function->overrideMethod;
      auto receiver = renamed(*shape->receiver, positions);
      if (context && context->independentReceiver) {
        for (std::size_t i = 1; i < receiver.regions.size(); ++i)
          if (receiver.regions[i] != staticRegion &&
              receiver.regions[i] != boundRegion)
            receiver.regions[i] = callerRegion();
      } else if (context) {
        for (const auto &input : shape->invocationInputs) {
          if (input.slot >= receiver.regions.size() ||
              receiver.regions[input.slot] != boundRegion ||
              input.identity >= shape->sourcePositions.size())
            return unsupported("an unverified invocation receiver position");
          const auto lane =
              parameterLane(*shape, shape->sourcePositions[input.identity]);
          const auto rigid = callerRegion();
          if (!lane || !invocationStorage.emplace(*lane, rigid).second)
            return unsupported("an ambiguous invocation receiver position");
          receiver.regions[input.slot] = rigid;
        }
      }
      if (!invocationStorage.empty())
        invocationOwner = types.referent(receiver);
      enterReceiver(receiver);
    }
    std::size_t next = 0;
    bool packed = false;
    for (std::size_t i = 0; bindings && i < bindings->size(); ++i) {
      Typed declared;
      if (!packed && shape->pack && shape->pack->first == next) {
        packed = true;
        // One variable holds every element of a pack.
        std::vector<SemanticType> elements;
        for (std::size_t j = 0; j < shape->pack->second; ++j) {
          const Typed element = renamed(shape->parameters[next++], positions);
          elements.push_back(element.type);
          declared.regions.insert(declared.regions.end(),
                                  element.regions.begin(),
                                  element.regions.end());
        }
        const auto known = bindingTypes.find((*bindings)[i]);
        if (known == bindingTypes.end())
          continue;
        declared.type = known->second;
        if (types.slots(declared.type) != declared.regions.size()) {
          unsupported("a pack parameter that differs from its elements");
          continue;
        }
      } else if (next < shape->parameters.size()) {
        declared = renamed(shape->parameters[next++], positions);
      } else {
        unsupported("a parameter its scheme does not describe");
        break;
      }
      if ((*bindings)[i] == 0)
        continue;
      bindingTypes[(*bindings)[i]] = declared.type;
      entries.emplace_back(
          addStorage(Root::Binding, (*bindings)[i], declared.type, false),
          declared);
    }
    if (shape->result) {
      // The result has its own copy of each lifetime, so a missing relation
      // that only `return` needs is told apart from one a store needs.
      declaredResult = renamed(*shape->result, positions);
      hasResult = true;
      // The callers of a closure provide what its result needs, too.
      if (closure)
        return;
      const TypeLayout layout = types.layout(declaredResult.type);
      for (std::size_t i = 0; i < declaredResult.regions.size(); ++i) {
        Region &region = declaredResult.regions[i];
        // A slot of a type argument is the caller's choice wherever it
        // occurs, so its relations are inferred.
        if (region == boundRegion ||
            (region != staticRegion &&
             output.positionOf.at(region) >= shape->names.size()))
          continue;
        const Region copy = callerRegion();
        output.resultSlots.emplace(copy, i);
        if (region == staticRegion)
          output.staticResults.insert(copy);
        if (layout.variance[i] != RegionVariance::Contravariant)
          output.problem.known.emplace_back(region, copy);
        if (layout.variance[i] != RegionVariance::Covariant)
          output.problem.known.emplace_back(copy, region);
        region = copy;
      }
    }
  }
  // Storage that starts with a caller's value.
  std::vector<std::pair<std::uint32_t, Typed>> entries;

  void enterReceiver(const Typed &declared) {
    Typed receiver = declared;
    if (receiver.type.kind != Kind::Reference) {
      // The object is the caller's storage in every kind of member.
      receiver.type =
          SemanticType::referenceTo(declared.type, AccessMode::Mutable);
      receiver.regions.insert(receiver.regions.begin(), callerRegion());
    }
    entries.emplace_back(addStorage(Root::This, 0, receiver.type, true),
                         receiver);
  }

  void enterObject(const SemanticType *type) {
    if (!type)
      return unsupported("a body without its instance");
    Typed object{.type = *type};
    for (std::size_t i = types.slots(*type); i > 0; --i)
      object.regions.push_back(callerRegion());
    enterReceiver(object);
  }

  void enterBody(Point at) {
    for (const auto &[storage, value] : entries) {
      define(storage, at);
      relate(at, value, storages[storage].typed, "a parameter");
    }
    if (body.kind != MirBodyKind::Constructor)
      return;
    // A field that keeps a parameter's own reference has no store: the
    // parameter's loan names the field, and at most a read whose result is
    // unused marks where the initializer runs.
    std::unordered_set<MirInstructionId> taken;
    for (const MirLoan &loan : body.loans) {
      const MirPlace *source = body.findPlace(loan.source);
      if (!loan.entry || loan.storedField == 0 || !source ||
          source->type.kind != Kind::Reference)
        continue;
      const MirInstruction *mark = nullptr;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions) {
          if (mark || instruction.tombstone ||
              instruction.kind != MirInstructionKind::Load ||
              instruction.operands.size() != 1 ||
              instruction.operands.front().kind != MirOperandKind::Copy ||
              taken.contains(instruction.id))
            continue;
          const MirPlace *read =
              body.findPlace(instruction.operands.front().place);
          if (read && read->root == source->root &&
              read->binding == source->binding &&
              read->projections.size() == 1 &&
              read->projections.front().kind == MirProjectionKind::Dereference)
            mark = &instruction;
        }
      if (mark) {
        taken.insert(mark->id);
        storedAfter[mark->id] = loan.id;
      } else {
        storeParameter(loan, nextPoint());
      }
    }
  }
  std::unordered_map<MirInstructionId, MirLoanId> storedAfter;

  static constexpr std::string_view fieldWithoutObject =
      "a field initializer without its object";
  void storeParameter(const MirLoan &loan, Point at) {
    const auto receiver = storageIndex.find({Root::This, 0});
    if (receiver == storageIndex.end())
      return unsupported(std::string(fieldWithoutObject));
    const Typed field = types.field(
        types.referent(storages[receiver->second].typed), loan.storedField);
    if (field.type.kind != Kind::Reference)
      return unsupported("a borrow kept in a field that holds none");
    Resolved place = resolve(loan.source);
    if (place.typed.type.kind == Kind::Reference)
      stepThrough(place);
    initializedFields.insert(loan.storedField);
    use(receiver->second, at);
    assign(at, field, borrow(at, place, field.type.referenceAccess),
           "a field initializer");
  }

  // ---- Ends of storage ----

  void endStorage(std::uint32_t storage, Point at) {
    output.problem.accesses.push_back(
        {at, {.root = storage}, AccessKind::End, std::nullopt});
    output.accesses.push_back({current, "the end of its storage"});
  }

  // The variables whose scope ends right after an instruction, or at the
  // start of a block for instruction 0.
  void endBindings(MirBlockId block, MirInstructionId after) {
    const auto found = endsAfter.find({block, after});
    if (found == endsAfter.end())
      return;
    const Point at = nextPoint();
    for (const HirBindingId binding : found->second)
      if (const auto storage = storageIndex.find({Root::Binding, binding});
          storage != storageIndex.end())
        endStorage(storage->second, at);
      else
        lateEnds.emplace_back(binding, at);
  }
  std::vector<std::pair<HirBindingId, Point>> lateEnds;

  void finish() {
    current = 0;
    for (const auto &[binding, at] : lateEnds)
      if (const auto storage = storageIndex.find({Root::Binding, binding});
          storage != storageIndex.end())
        endStorage(storage->second, at);
    // A temporary ends wherever the full expression that made it does: also
    // where a `?` leaves it early, and not with one that a macro runs inside
    // it. The initializers of fields and globals have no full expression in
    // MIR, so a temporary there has no known end yet.
    for (const auto &[made, storage] : temporaries) {
      if (!storages[storage].borrowed)
        continue;
      const auto known = madeIn.find(made);
      const HirFullExpressionId expression =
          known == madeIn.end() ? 0 : known->second;
      if (expression == 0 ||
          std::ranges::find(fullEnds, expression, &FullEnd::expression) ==
              fullEnds.end()) {
        unsupported("a temporary whose end is not known");
        continue;
      }
      for (const FullEnd &end : fullEnds)
        if (end.expression == expression) {
          current = end.instruction;
          endStorage(storage, end.at);
        }
    }
    current = 0;
    for (const Point at : exits) {
      output.problem.accesses.push_back(
          {at, {}, AccessKind::EndBody, std::nullopt});
      output.accesses.push_back({current, "the end of its storage"});
    }
    if (body.kind == MirBodyKind::Constructor)
      checkInitializers();
    resolveCallables();
    checkRegained();
    checkEnded();
    retireLoans();
    findElementSource();
    // Until it is activated, a reserved borrow counts as a read-only one.
    const auto waits = [&](const Reservation &reserved, std::uint32_t holder) {
      const VariableIndex variable = storages[holder].variable;
      return !activated.contains(reserved.loan) && variable != noVariable &&
             !output.problem.variables[variable].uses.empty();
    };
    bool waiting = false;
    for (const auto &[value, reserved] : reservations)
      waiting = waiting || waits(reserved, valueStorage(value));
    for (const auto &[loan, reserved] : loanReservations)
      waiting = waiting || waits(reserved, loanStorage(loan));
    if (waiting)
      unsupported("a mutable borrow that is used and never starts");
    // Every operation above either relates a borrowed value or reports that it
    // cannot. A value that is used and that none of them made was missed.
    for (const Storage &storage : storages)
      if (storage.variable != noVariable && !storage.filled &&
          !output.problem.variables[storage.variable].uses.empty())
        unsupported("a borrowed value that nothing makes");
    // The same for one that is only destroyed: MIR may have made it under
    // another name.
    for (const std::uint32_t storage : dropped)
      if (!storages[storage].filled &&
          !storages[storage].typed.regions.empty()) {
        unsupported("the end of a borrowed value that nothing makes");
        break;
      }
  }

  // MIR leaves some initializers out: it has the record, and no instruction
  // that runs the base's constructor or fills the field. An assignment in the
  // constructor's body does not stand for it.
  void checkInitializers() {
    const MirConstructorInstance *constructor =
        program.findConstructorInstance(address.owner);
    for (std::size_t i = 0; i < constructor->initializers.size(); ++i) {
      const MirConstructorInitializer &initializer =
          constructor->initializers[i];
      if (!needsInstruction(initializer) || stagedInitializers.contains(i + 1))
        continue;
      if (initializer.kind == ConstructorInitializerTargetKind::Base)
        unsupported("a base initializer without its instruction");
      else if (!initializedFields.contains(initializer.field))
        unsupported("a field initializer without its instruction");
    }
  }

  // ---- Instructions ----

  // An operation this check does not know may keep whatever enters it, so it
  // may take and give nothing borrowed.
  bool borrowsNothing(const std::vector<Typed> &arguments,
                      const MirInstruction &instruction) {
    if (instruction.result &&
        types.slots(valueType(*instruction.result).first) != 0)
      return false;
    return std::all_of(
        arguments.begin(), arguments.end(),
        [](const Typed &argument) { return argument.regions.empty(); });
  }

  std::vector<Typed>
  arguments(const MirInstruction &instruction, Point at,
            std::optional<Reservation> *reserve,
            const std::vector<SemanticType> *parameters = nullptr) {
    std::vector<Typed> result;
    const auto add = [&](const MirOperand &operand,
                         std::optional<Reservation> *reserved,
                         const SemanticType *slot) {
      result.push_back(evaluate(operand, at, reserved, slot));
    };
    if (instruction.receiver)
      add(*instruction.receiver, reserve, nullptr);
    for (std::size_t i = 0; i < instruction.operands.size(); ++i)
      add(instruction.operands[i], nullptr,
          parameters && i < parameters->size() ? &(*parameters)[i] : nullptr);
    return result;
  }

  // LC-10: even a signature with no lifetimes needs evidence that the
  // omitted GTI body was checked. A foreign declaration stands for itself.
  void needBody(bool source, const MirBody &callee, const SignatureShape &shape,
                std::pair<MirBodyKind, std::size_t> key) {
    if (source && !callee.blocks.empty())
      return;
    const RegionRelations *const row =
        program.regionRelations({.kind = key.first, .owner = key.second});
    if (row && row->determined)
      if (auto needs = regionRelationsForCall(row, numbering(shape),
                                              shape.unwritten.size())) {
        recorded.insert_or_assign(key, std::move(*needs));
        if (row->lends)
          recordedLending.insert(key);
        return;
      }
    unsupported(std::string(missingCalleeBody));
    output.missingNeeds.insert_or_assign(key, shape.everyNeed());
  }

  // What an earlier build recorded about callees without a body here.
  InferredTable recorded;
  std::set<CalleeKey> recordedLending;
  [[nodiscard]] const InferredRelations *needsOf(const CalleeKey &callee) {
    if (const auto known = recorded.find(callee); known != recorded.end())
      return &known->second;
    if (const auto found = inferred.find(callee); found != inferred.end())
      return &found->second;
    output.withoutNeeds.insert(callee);
    return nullptr;
  }
  [[nodiscard]] bool lends(const CalleeKey &callee) const {
    return lending.contains(callee) || recordedLending.contains(callee);
  }

  // Fresh lifetimes for one call, with what the callee requires of them.
  std::vector<Region> applySignature(const SignatureShape &shape,
                                     std::pair<MirBodyKind, std::size_t> callee,
                                     Point at,
                                     const RankSignature *rank = nullptr) {
    const auto firstFormal = output.problem.regions.size();
    std::vector<Region> positions;
    for (std::size_t i = 0; i < shape.unwritten.size(); ++i) {
      positions.push_back(temporaryRegion());
      output.callPositions.emplace(positions.back(), i);
    }
    if (rank && rankCalls &&
        rankCalls->needs.contains({callee, rank->pattern})) {
      if (formalRange)
        unsupported("multiple contextual signatures for one instruction");
      formalRange.emplace(firstFormal, output.problem.regions.size());
    }
    const InferredRelations *const needs = needsOf(callee);
    for (const Region number : rank ? std::vector<Region>{} : shape.generic)
      if (!isNeeded(needs, number))
        leaveUndecided(positions[number - 1]);
    const auto region = [&](Region number) {
      return number == staticRegion || number == boundRegion
                 ? number
                 : positions[number - 1];
    };
    for (const auto &[longer, shorter] : shape.declared)
      if (isCallable(region(longer)) || isCallable(region(shorter)))
        joinCallables(at, region(longer), region(shorter), SlotKind::Value,
                      "a relation the callee declares");
      else
        flow(at, region(longer), region(shorter),
             "a relation the callee declares");
    if (needs)
      for (const auto &[longer, shorter] : *needs) {
        if (rank) {
          if (longer >= rank->ordinaryPositions.size() ||
              (shorter != staticSlotPosition &&
               shorter >= rank->ordinaryPositions.size())) {
            unsupported("a contextual call without all ordinary needs");
            continue;
          }
          flow(at, region(rank->ordinaryPositions[longer]),
               shorter == staticSlotPosition
                   ? staticRegion
                   : region(rank->ordinaryPositions[shorter]),
               "a store in the callee");
        } else
          flow(at, positions[longer],
               shorter == staticSlotPosition ? staticRegion
                                             : positions[shorter],
               "a store in the callee");
      }
    if (rank && rankCalls && !rankCalls->needs.empty()) {
      const auto found = rankCalls->needs.find({callee, rank->pattern});
      if (found != rankCalls->needs.end()) {
        const auto first = output.problem.flows.size();
        for (const auto &[longer, shorter] : found->second) {
          if (longer >= positions.size() ||
              (shorter != staticSlotPosition && shorter >= positions.size())) {
            unsupported("a contextual requirement without a call position");
            continue;
          }
          flow(at, positions[longer],
               shorter == staticSlotPosition ? staticRegion
                                             : positions[shorter],
               "a store in the contextual callee", FlowRole::ContextualStore);
        }
        if (!output.stores
                 .emplace(current, StoreSite{at, positions, first,
                                             output.problem.flows.size()})
                 .second)
          unsupported("duplicate contextual store site");
      }
    }
    return positions;
  }

  // LC-7: whoever calls through the callable sees only its signature, so what
  // the target needs beyond the types would be lost. This has to be decided
  // where the callable is made: no borrow passes there, and its calls can be
  // out of sight.
  // `callable` is the signature it gets.
  // The slots of the signature that the callable gets, unless it could not be
  // made.
  std::optional<std::vector<Region>>
  convert(const SignatureShape *signature,
          std::pair<MirBodyKind, std::size_t> key, const SemanticType &callable,
          Point at) {
    if (!signature)
      return std::nullopt;
    const InferredRelations *const needs = needsOf(key);
    showNeeds(*signature, {});
    const SignatureShape *const promised = types.callable(callable);
    if (!promised) {
      unsupported("a conversion to a callable without its signature");
      return std::nullopt;
    }
    const OverrideResult found =
        compareCallable(types, *signature, needs, *promised);
    for (const std::string &reason : found.unsupported)
      unsupported(reason);
    if (found.verification)
      unsupported(std::string(internalErrorReason) + *found.verification);
    if (!found.unsupported.empty() || found.verification)
      return std::nullopt;
    // Where the function needs more than the signature says, the callable is
    // for the lifetimes that provide it.
    std::vector<Region> chosen(promised->unwritten.size(), boundRegion);
    const auto choose = [&](Region number) {
      if (number == staticRegion)
        return staticRegion;
      Region &region = chosen[number - 1];
      if (region == boundRegion)
        region = temporaryRegion();
      return region;
    };
    for (const auto &[longer, shorter] : found.needs)
      flow(at, choose(longer), choose(shorter), "what the function needs");
    std::vector<Region> slots;
    const auto add = [&](const Typed &value) {
      for (const Region number : value.regions)
        slots.push_back(number == staticRegion || number == boundRegion
                            ? number
                            : chosen[number - 1]);
    };
    if (promised->result)
      add(*promised->result);
    for (const Typed &parameter : promised->parameters)
      add(parameter);
    return slots;
  }

  std::optional<std::vector<Region>>
  convertFunction(const MirFunctionInstance *target,
                  const SemanticType &callable, Point at) {
    if (!target) {
      unsupported("a conversion without its function");
      return std::nullopt;
    }
    const MirClassInstance *owner =
        target->owner ? program.findClassInstance(*target->owner) : nullptr;
    const SignatureShape *signature = types.signature(
        {SchemeOwner::Kind::Function, target->declaration},
        MirBodyKind::Function, target->id, owner ? &owner->type : nullptr,
        target->typeArguments, target->parameterTypes, &target->returnType);
    // The declaration of an `extern` function is all there is.
    if (signature && target->linkage == LanguageLinkage::Gti)
      needBody(target->definitionKind == MirDefinitionKind::Source,
               target->body, *signature, {MirBodyKind::Function, target->id});
    return convert(signature, {MirBodyKind::Function, target->id}, callable,
                   at);
  }

  std::optional<std::vector<Region>>
  convertClosure(const MirLambdaInstance *target, const SemanticType &callable,
                 Point at) {
    if (!target) {
      unsupported("a conversion without its closure");
      return std::nullopt;
    }
    const SignatureShape *signature = types.signature(*target);
    if (signature)
      needBody(true, target->body, *signature,
               {MirBodyKind::Lambda, target->id});
    return convert(signature, {MirBodyKind::Lambda, target->id}, callable, at);
  }

  // A mutable CallInput can be parked between its own point and the call.
  // Index that scratch storage by the original MIR value, independently
  // of the order in which arguments are selected for the formals.
  struct ParkedInput {
    std::uint32_t storage;
    std::size_t first, end;
    std::size_t firstCallable, endCallable;
    bool unique = true;
  };
  std::map<MirValueId, ParkedInput> parkedInputs;
  bool trackingInputs = false;

  void call(const MirInstruction &instruction, Point at) {
    parkedInputs.clear();
    trackingInputs = rankCalls && !rankCalls->needs.empty();
    const MirLoan *made =
        instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
    std::optional<Reservation> reservation;
    const bool twoPhase =
        made && (made->twoPhase || dormantLoans.contains(made->id));
    const MirFunctionInstance *callee =
        instruction.functionTarget
            ? program.findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    std::vector<Typed> values =
        arguments(instruction, at, twoPhase ? &reservation : nullptr,
                  callee ? &callee->parameterTypes : nullptr);
    observingCall = nullptr;
    trackingInputs = false;
    if (instruction.intrinsic != IntrinsicKind::None) {
      intrinsic(instruction, values, at);
      return;
    }
    if (!callee && instruction.lambdaTarget) {
      callClosure(instruction, values, at);
      return;
    }
    if (!callee) {
      if (!borrowsNothing(values, instruction))
        unsupported("a call through a callable");
      return;
    }
    if (callee->async) {
      unsupported("a call of an async function");
      return;
    }
    const MirClassInstance *owner =
        callee->owner ? program.findClassInstance(*callee->owner) : nullptr;
    const SignatureShape *signature = types.signature(
        {SchemeOwner::Kind::Function, callee->declaration},
        MirBodyKind::Function, callee->id, owner ? &owner->type : nullptr,
        callee->typeArguments, callee->parameterTypes, &callee->returnType);
    if (!signature)
      return;
    // An interface method takes the lifetimes of a callable's signature, and
    // no body says what it needs of them.
    if (signature->callable &&
        (callee->virtualMethod || callee->overrideMethod)) {
      unsupported("a call through a callable");
      return;
    }
    // Callers of a virtual method have its signature, and each override is
    // compared with that. An `extern` function's declaration is all there is.
    if (!callee->virtualMethod && !callee->overrideMethod &&
        callee->linkage == LanguageLinkage::Gti)
      needBody(callee->definitionKind == MirDefinitionKind::Source,
               callee->body, *signature, {MirBodyKind::Function, callee->id});
    if (instruction.receiver && !signature->receiver &&
        !values[0].regions.empty() && !callee->staticMember)
      unsupported("a receiver its scheme does not describe");
    const RankSignature *rank = nullptr;
    const CalleeKey key{MirBodyKind::Function, callee->id};
    if (rankCalls && rankCalls->eligible &&
        rankCalls->eligible->contains(key) &&
        (!signature->rankInputs.empty() ||
         (rankCalls->forwarders && rankCalls->forwarders->contains(key))) &&
        !callee->virtualMethod && !callee->overrideMethod &&
        !callee->pureVirtual && callee->linkage == LanguageLinkage::Gti &&
        callee->definitionKind == MirDefinitionKind::Source &&
        !callee->body.blocks.empty()) {
      const auto selected = rankCalls->patterns.find(current);
      if (selected == rankCalls->patterns.end() || selected->second) {
        const std::vector<bool> pattern =
            selected == rankCalls->patterns.end()
                ? std::vector<bool>(signature->rankInputs.size(), true)
                : *selected->second;
        auto shape = types.signatureInContext(
            {SchemeOwner::Kind::Function, callee->declaration},
            MirBodyKind::Function, callee->id, owner ? &owner->type : nullptr,
            callee->typeArguments, callee->parameterTypes, &callee->returnType,
            pattern);
        if (shape) {
          auto &state =
              rankStates
                  .emplace(current,
                           RankCallState{key, std::move(*shape),
                                         std::vector<std::optional<Region>>(
                                             pattern.size())})
                  .first->second;
          rank = &state.signature;
          signature = &rank->shape;
        }
      }
    }
    if (applyCall(instruction, values, *signature, key, callee->returnType, at,
                  rank))
      if (twoPhase && reservation && instruction.result)
        loanReservations.insert_or_assign(*instruction.loan, *reservation);
  }

  // A call of a closure names the function it runs, so it is a call of that
  // function with the closure as its receiver.
  void callClosure(const MirInstruction &instruction,
                   const std::vector<Typed> &values, Point at) {
    const MirLambdaInstance *callee =
        program.findLambda(*instruction.lambdaTarget);
    if (!callee || !instruction.receiver)
      return unsupported("a call of a closure without its definition");
    if (callee->async)
      return unsupported("a call of an async function");
    const SignatureShape *signature = types.signature(*callee);
    if (!signature)
      return;
    needBody(true, callee->body, *signature, {MirBodyKind::Lambda, callee->id});
    (void)applyCall(instruction, values, *signature,
                    {MirBodyKind::Lambda, callee->id}, callee->returnType, at);
  }

  // A consuming method may return what its object borrows through a `mut`
  // reference. The caller destroys the object afterwards, as the type that it
  // has there, so such a reference is still in use if a destructor may use it.
  void consume(const MirOperand &receiver, const Typed &declared, Point at) {
    std::optional<Resolved> object = holderPlace(receiver);
    if (!object)
      return unsupported("a consumed object without a place");
    if (!types.destroys(object->typed.type))
      return;
    if (!stepToBase(*object, declared.type))
      return unsupported("a consumed object of another type");
    const std::size_t before = output.problem.loans.size();
    keepBorrowed(*object, declared, at);
    if (output.problem.loans.size() != before &&
        storages[object->storage].root != Root::This &&
        !destroyed(object->storage))
      unsupported("a consumed object whose end is not known");
  }
  bool stepToBase(Resolved &object, const SemanticType &target) {
    if (sameShape(object.typed.type, target))
      return true;
    for (const auto &[member, inner] : types.members(object.typed)) {
      if (member.kind != SchemeMember::Kind::Base)
        continue;
      Resolved base = object;
      base.typed = inner;
      base.place.projections.push_back(basePart(member.selection));
      if (stepToBase(base, target)) {
        object = std::move(base);
        return true;
      }
    }
    return false;
  }
  // Borrows what each `mut` reference in the object refers to, for as long as
  // something with that reference's lifetime is needed.
  void keepBorrowed(const Resolved &object, const Typed &declared, Point at) {
    if (declared.regions.empty())
      return;
    if (declared.type.kind == Kind::Reference) {
      if (declared.type.referenceAccess != AccessMode::Mutable)
        return;
      Resolved target = object;
      stepThrough(target);
      const Region own = temporaryRegion();
      addLoan(at, target, own, true);
      flow(at, own, declared.regions.front(), "a borrow through it");
      return;
    }
    if (declared.type.kind == Kind::TypePack)
      return unsupported("a consumed object with a pack");
    if (declared.type.kind != Kind::Class)
      return;
    for (const auto &[member, inner] : types.members(declared)) {
      Resolved part = object;
      part.typed = inner;
      part.place.projections.push_back(member.kind == SchemeMember::Kind::Base
                                           ? basePart(member.selection)
                                           : fieldPart(member.selection));
      keepBorrowed(part, inner, at);
    }
  }
  std::optional<std::unordered_set<std::uint32_t>> destroyedStorages;
  bool destroyed(std::uint32_t storage) {
    if (!destroyedStorages) {
      destroyedStorages.emplace();
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &instruction : block.instructions)
          if (!instruction.tombstone &&
              instruction.kind == MirInstructionKind::Drop &&
              instruction.destination)
            destroyedStorages->insert(
                resolve(*instruction.destination).storage);
    }
    return destroyedStorages->contains(storage);
  }

  // Invocation lifetimes are fresh. The storage behind the receiver
  // remains universally quantified even inside the forwarding method.
  using ParameterLane = std::pair<std::size_t, std::size_t>;
  std::map<ParameterLane, Region> invocationStorage;

  std::optional<Typed> invocationOwner;

  // Every return path must trace back to a checked borrow of the same
  // ordered receiver lanes. Multiple physical stores may implement them.
  std::optional<Typed> readStorage(const MirBody &scope,
                                   const MirInstruction &call,
                                   const Typed &owner, MirPlaceId source,
                                   const SemanticType &base,
                                   std::set<HirFunctionInstanceId> chain) {
    if (call.kind != MirInstructionKind::Call || !call.result || !call.loan ||
        call.info.type != base)
      return std::nullopt;
    const auto *loan = scope.findLoan(*call.loan);
    if (!loan || loan->source != source || loan->parent ||
        loan->storedDependency || !loan->additionalDependencies.empty() ||
        loan->referenceSelection || !loan->conditions.empty() ||
        !loan->designatedFields.empty())
      return std::nullopt;
    const auto definition =
        [&](const MirOperand &arg) -> const MirInstruction * {
      if (arg.kind != MirOperandKind::Value)
        return nullptr;
      for (auto &b : scope.blocks)
        for (auto &op : b.instructions)
          if (!op.tombstone && op.result == arg.value)
            return &op;
      return nullptr;
    };
    const auto direct = [&](const MirOperand &arg) {
      return usesPlace(arg) && arg.place == source;
    };
    if (call.intrinsic != IntrinsicKind::None) {
      if (call.receiver || call.operands.size() != 1)
        return std::nullopt;
      const auto *load = definition(call.operands.front());
      if (!load || load->kind != MirInstructionKind::Load ||
          load->operands.size() != 1 || !direct(load->operands.front()))
        return std::nullopt;
      switch (call.intrinsic) {
      case IntrinsicKind::PolymorphicStorageRead:
      case IntrinsicKind::PolymorphicStorageReadMut:
      case IntrinsicKind::UniqueOwnerBorrow:
      case IntrinsicKind::UniqueOwnerBorrowMut:
        if (owner.type.arguments.empty() ||
            owner.type.arguments.front() != base)
          return std::nullopt;
        return types.argument(owner, 0);
      default:
        return std::nullopt;
      }
    }
    if (!call.functionTarget || !chain.insert(*call.functionTarget).second ||
        !call.receiver || !call.operands.empty())
      return std::nullopt;
    if (!direct(*call.receiver)) {
      const auto *stage = definition(*call.receiver);
      if (!stage || stage->callSite != call.hirValue ||
          stage->kind != MirInstructionKind::CallInput ||
          stage->callInputRole != MirCallInputRole::Receiver ||
          stage->operands.size() != 1 || !direct(stage->operands.front()))
        return std::nullopt;
    }
    const auto *f = program.findFunctionInstance(*call.functionTarget);
    const auto *object =
        f && f->owner ? program.findClassInstance(*f->owner) : nullptr;
    if (!object || object->type != owner.type || f->virtualMethod ||
        f->overrideMethod || f->staticMember || f->async ||
        !f->parameterTypes.empty() || !f->declaredStores.empty() ||
        f->returnType.kind != Kind::Reference ||
        f->returnType.arguments.size() != 1 ||
        f->returnType.arguments.front() != base)
      return std::nullopt;
    const auto producer = [&](MirLoanId id) -> const MirInstruction * {
      for (auto &b : f->body.blocks)
        for (auto &op : b.instructions)
          if (!op.tombstone && op.loan == id &&
              (op.result || op.kind == MirInstructionKind::Borrow))
            return &op;
      return nullptr;
    };
    std::optional<Typed> result;
    for (const auto &b : f->body.blocks) {
      if (b.terminator.kind != MirTerminatorKind::Return)
        continue;
      if (!b.terminator.returnLoan)
        return std::nullopt;
      const auto *borrow = producer(*b.terminator.returnLoan);
      if (!borrow || borrow->kind != MirInstructionKind::Borrow ||
          borrow->operands.size() != 1 ||
          borrow->operands.front().kind != MirOperandKind::Loan)
        return std::nullopt;
      const auto id = borrow->operands.front().loan;
      const auto *read = producer(id);
      const auto *inner = f->body.findLoan(id);
      const auto *place = inner ? f->body.findPlace(inner->source) : nullptr;
      if (!read || !place || place->root != MirPlaceRootKind::This)
        return std::nullopt;
      Typed field = owner;
      for (const auto &step : place->projections) {
        if (step.kind != MirProjectionKind::Field ||
            field.type.kind != Kind::Class)
          return std::nullopt;
        field = types.field(field, step.field);
      }
      if (field.type != place->type)
        return std::nullopt;
      auto arm = readStorage(f->body, *read, field, place->id, base, chain);
      if (!arm || (result && result->regions != arm->regions))
        return std::nullopt;
      result = std::move(arm);
    }
    return result;
  }

  // Follow the checked receiver loan to the exact field of this object.
  // Match its type argument by identity, never just by slot count.
  std::optional<Typed> dispatchOwner(const MirOperand &operand, HirValueId site,
                                     const SemanticType &base) {
    if (!invocationOwner || operand.kind != MirOperandKind::Value)
      return std::nullopt;
    const auto *input = definitionOf(operand.value);
    if (!input || input->callSite != site ||
        input->kind != MirInstructionKind::CallInput ||
        input->callInputRole != MirCallInputRole::Receiver ||
        input->operands.size() != 1 || !usesPlace(input->operands.front()))
      return std::nullopt;
    const auto *place = body.findPlace(input->operands.front().place);
    if (!place || place->root != MirPlaceRootKind::Loan ||
        !place->projections.empty() || place->type != base)
      return std::nullopt;
    const auto *loan = body.findLoan(place->loan);
    if (!loan || loan->parent || loan->storedDependency ||
        !loan->additionalDependencies.empty() || loan->referenceSelection ||
        !loan->conditions.empty() || !loan->designatedFields.empty())
      return std::nullopt;
    const auto *source = body.findPlace(loan->source);
    if (!source || source->root != MirPlaceRootKind::This)
      return std::nullopt;
    Typed projected = *invocationOwner;
    for (const auto &step : source->projections) {
      if (step.kind != MirProjectionKind::Field ||
          projected.type.kind != Kind::Class)
        return std::nullopt;
      projected = types.field(projected, step.field);
    }
    if (projected.type != source->type)
      return std::nullopt;
    const auto *producer =
        loan->id < producers.size() ? producers[loan->id] : nullptr;
    if (!producer)
      return std::nullopt;
    return readStorage(body, *producer, projected, source->id, base, {});
  }

  static std::optional<ParameterLane> parameterLane(const SignatureShape &shape,
                                                    Region position) {
    if (position == staticRegion || position == boundRegion)
      return std::nullopt;
    std::optional<ParameterLane> found;
    for (std::size_t i = 0; i < shape.parameters.size(); ++i) {
      const auto &regions = shape.parameters[i].regions;
      for (std::size_t j = 0; j < regions.size(); ++j)
        if (regions[j] == position) {
          if (found)
            return std::nullopt;
          found = ParameterLane{i, j};
        }
    }
    return found;
  }

  // Replay the type table's transport against both streams of constraints
  // before callable decisions are made. No transfer can borrow a sibling's
  // edges, or rely on a scratch value whose lifetime ends before this call.
  bool verifiesPark(const ParkedInput &record, const Typed &original, Point at,
                    Point until) {
    if (!record.unique || record.storage >= storages.size())
      return false;
    const Storage &scratch = storages[record.storage];
    if (scratch.root != Root::Scratch || original.type != scratch.typed.type ||
        scratch.variable >= output.problem.variables.size())
      return false;
    const auto &live = output.problem.variables[scratch.variable];
    if (live.regions != scratch.typed.regions)
      return false;
    for (const auto region : live.regions)
      if (region >= output.problem.regions.size() ||
          output.problem.regions[region].universal ||
          output.problem.regions[region].variable != scratch.variable)
        return false;
    if (live.definitions.size() != 1 || live.definitions.front() != at ||
        live.uses.size() != 1 || live.uses.front() != until ||
        !live.moves.empty() || !live.drops.empty())
      return false;
    return verifiesTransfers(
        at, record.first, record.end, record.firstCallable, record.endCallable,
        [&](const auto &check, const auto &join) {
          return types.flows(original, scratch.typed, check, join);
        });
  }

  template <class Replay>
  bool verifiesTransfers(Point at, std::size_t material, std::size_t end,
                         std::size_t deferred, std::size_t endCallable,
                         const Replay &replay) {
    if (material > end || end > output.problem.flows.size() ||
        end > output.flows.size() || deferred > endCallable ||
        endCallable > callableFlows.size())
      return false;
    bool valid = true;
    const auto join = [&](Region from, Region to, SlotKind kind) {
      if (from == to)
        return;
      if (deferred == endCallable) {
        valid = false;
        return;
      }
      const auto &edge = callableFlows[deferred++];
      valid &= edge.at == at && edge.from == from && edge.to == to &&
               edge.kind == kind && edge.instruction == current;
    };
    const auto check = [&](Region longer, Region shorter) {
      if (isCallable(longer) || isCallable(shorter))
        return join(longer, shorter, SlotKind::Callable);
      if (longer == shorter || longer == staticRegion)
        return;
      if (material == end) {
        valid = false;
        return;
      }
      const auto &origin = output.flows[material];
      const auto &edge = output.problem.flows[material++];
      valid &= edge.at == at && edge.longer == longer &&
               edge.shorter == shorter && origin.instruction == current &&
               origin.role == FlowRole::Ordinary;
    };
    return replay(check, join) && valid && material == end &&
           deferred == endCallable;
  }

  struct PassStart {
    std::size_t material, deferred, regions, loans, accesses, pointers;
  };

  PassStart beforeArgument() const {
    return {output.problem.flows.size(),    callableFlows.size(),
            output.problem.regions.size(),  output.problem.loans.size(),
            output.problem.accesses.size(), regained.size()};
  }

  // Input identity and formal slots have been checked separately. Reconstruct
  // a temporary borrow from the MIR value's storage, not from the edges
  // emitted by pass(). Each input must account for exactly its own effects.
  bool verifiesPass(const PassStart &start, Point at, std::size_t input,
                    const Typed &parameter, Typed source,
                    const MirOperand &operand) {
    const auto &problem = output.problem;
    const bool borrowed = parameter.type.kind == Kind::Reference &&
                          source.type.kind != Kind::Reference &&
                          source.type.kind != Kind::NullPtr;
    if (problem.regions.size() != start.regions + borrowed ||
        problem.loans.size() != start.loans + borrowed ||
        problem.accesses.size() != start.accesses + borrowed ||
        output.loans.size() != problem.loans.size() ||
        output.accesses.size() != problem.accesses.size())
      return false;
    if (borrowed) {
      const auto actual = storageIndex.find({Root::Value, operand.value});
      if (actual == storageIndex.end())
        return false;
      const Place place{.root = actual->second};
      const auto &loan = problem.loans[start.loans];
      const auto &access = problem.accesses[start.accesses];
      const auto mode = parameter.type.referenceAccess;
      const bool exclusive = mode == AccessMode::Mutable;
      if (loan.region != start.regions || loan.issued != at || !loan.local ||
          loan.exclusive != exclusive || loan.place != place ||
          problem.regions[start.regions].universal ||
          problem.regions[start.regions].variable != noVariable ||
          output.loans[start.loans] != current ||
          output.accesses[start.accesses].instruction != current ||
          access.place != place || access.at != at || access.through ||
          access.kind != (exclusive ? AccessKind::Exclusive : AccessKind::Read))
        return false;
      source = storages[actual->second].typed;
      source.type = SemanticType::referenceTo(source.type, mode);
      source.regions.insert(source.regions.begin(), loan.region);
    }
    return verifiesTransfers(
        at, start.material, problem.flows.size(), start.deferred,
        callableFlows.size(), [&](const auto &check, const auto &join) {
          bool valid = true;
          auto pointer = start.pointers;
          const bool converted = convertAssignment<false>(
              parameter, std::move(source),
              [&](const Typed &normalized) {
                const auto &state = rankStates.at(current);
                const auto &inputs = state.signature.shape.rankInputs;
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                  const auto &lane = inputs[i];
                  if (lane.input == input &&
                      (lane.slot >= normalized.regions.size() ||
                       i >= state.sources.size() ||
                       state.sources[i] != normalized.regions[lane.slot]))
                    valid = false;
                }
                valid &= types.flows(normalized, parameter, check, join);
              },
              check,
              [&](const Typed &) {
                for (const auto region : parameter.regions)
                  if (pointer >= regained.size() ||
                      regained[pointer++] != region)
                    valid = false;
              });
          return converted && valid && pointer == regained.size();
        });
  }

  // Check the argument at the boundary before pass() borrows a temporary,
  // reads a referent or projects a base. Equal types need not share storage.
  bool matchesArgument(const MirInstruction &call, std::size_t input,
                       const MirOperand &operand, const Typed &argument,
                       Point &cursor, Point at) {
    if (input == 0) {
      if (!call.receiver || &operand != &*call.receiver)
        return false;
    } else if (input > call.operands.size() ||
               &operand != &call.operands[input - 1]) {
      return false;
    }
    if (operand.kind != MirOperandKind::Value)
      return false;
    const auto original = storageIndex.find({Root::Value, operand.value});
    if (original == storageIndex.end())
      return false;
    auto storage = original->second;
    const bool staged =
        input != 0 && hasMultipleInputs(call) && needsOperandPoint(operand);
    const auto point = cursor;
    if (staged) {
      if (cursor >= at)
        return false;
      ++cursor;
    }
    const auto parked = parkedInputs.find(operand.value);
    if (staged && !storages[storage].typed.regions.empty()) {
      if (parked == parkedInputs.end() ||
          !verifiesPark(parked->second, storages[storage].typed, point, at))
        return false;
      storage = parked->second.storage;
    } else if (parked != parkedInputs.end()) {
      return false;
    }
    const auto &source = storages[storage].typed;
    return source.type == argument.type && source.regions == argument.regions;
  }

  // Passes the values and takes the result. False if there is none.
  bool applyCall(const MirInstruction &instruction,
                 const std::vector<Typed> &values,
                 const SignatureShape &signature,
                 std::pair<MirBodyKind, std::size_t> callee,
                 const SemanticType &returned, Point at,
                 const RankSignature *rank = nullptr) {
    const auto base = output.problem.regions.size();
    const std::vector<Region> positions =
        applySignature(signature, callee, at, rank);
    const bool needsStore =
        rank && rankCalls && rankCalls->needs.contains({callee, rank->pattern});
    if (needsStore) {
      if (!output.storeInputs
               .emplace(instruction.id, StoreInputs{stagedEnd, base,
                                                    signature.unwritten.size()})
               .second)
        unsupported("duplicate contextual call inputs");
    }
    const auto steps = needsStore ? stagedOperands(instruction) : 0;
    if (steps > at) {
      unsupported("a contextual call before its argument stages");
      return false;
    }
    Point cursor = at - steps;
    std::size_t nextFormal = signature.receiver ? 0 : 1;
    const auto passInput = [&](std::size_t input, const Typed &parameter,
                               const Typed &argument,
                               const MirOperand &operand) {
      if (needsStore) {
        if (input != nextFormal++ ||
            !matchesArgument(instruction, input, operand, argument, cursor, at))
          return unsupported("a contextual input without its own MIR storage");
        const Typed *formal =
            input == 0 ? (signature.receiver ? &*signature.receiver : nullptr)
                       : &signature.parameters.at(input - 1);
        if (!formal || formal->type != parameter.type ||
            formal->regions.size() != parameter.regions.size())
          return unsupported("a contextual input without its formal slots");
        for (std::size_t i = 0; i < formal->regions.size(); ++i) {
          const auto slot = formal->regions[i];
          if (slot == staticRegion || slot == boundRegion) {
            if (parameter.regions[i] != slot)
              return unsupported("a contextual input with a changed binder");
          } else if (slot > signature.unwritten.size() ||
                     parameter.regions[i] != base + slot - 1)
            return unsupported(
                "a contextual input without its own call position");
        }
      }
      passingRank = rank ? &rankStates.at(current) : nullptr;
      passingInput = input;
      const auto start = needsStore ? beforeArgument() : PassStart{};
      pass(at, parameter, argument, operand);
      passingRank = nullptr;
      if (needsStore && !reported &&
          !verifiesPass(start, at, input, parameter, argument, operand))
        unsupported("a contextual argument without its own transfer");
    };
    showNeeds(signature, callee.first == MirBodyKind::Function
                             ? writeCall(instruction, signature, positions, at)
                             : std::unordered_set<Region>{});
    std::size_t next = 0;
    if (instruction.receiver) {
      if (signature.receiver) {
        auto target = renamed(*signature.receiver, positions);
        if (context && callee.first == MirBodyKind::Function &&
            context->independentTargets.contains(callee.second)) {
          if (target.type.kind != Kind::Reference || target.regions.empty() ||
              (signature.result && !signature.result->regions.empty())) {
            unsupported("an invocation with unresolved output storage");
            return false;
          }
          const auto projected =
              dispatchOwner(*instruction.receiver, instruction.hirValue,
                            types.referent(target).type);
          if (!projected ||
              projected->regions.size() + 1 != target.regions.size()) {
            unsupported("an invocation without a unique receiver projection");
            return false;
          }
          std::set<ParameterLane> seen;
          for (std::size_t i = 1; i < target.regions.size(); ++i) {
            const auto lane =
                parameterLane(signature, signature.receiver->regions[i]);
            if (!lane || !invocationStorage.contains(*lane) ||
                !seen.insert(*lane).second ||
                projected->regions[i - 1] != invocationStorage.at(*lane) ||
                lane->first >= context->shape.parameters.size() ||
                signature.parameters[lane->first].type !=
                    context->shape.parameters[lane->first].type ||
                lane->second >=
                    types.layout(signature.parameters[lane->first].type)
                        .kinds.size() ||
                types.layout(signature.parameters[lane->first].type)
                        .kinds[lane->second] != SlotKind::Value) {
              unsupported("a dispatch without an exact invocation storage map");
              return false;
            }
            target.regions[i] = invocationStorage.at(*lane);
          }
          if (seen.size() != invocationStorage.size()) {
            unsupported("a dispatch omitting invocation storage");
            return false;
          }
          if (!output.forwardedInvocations
                   .emplace(instruction.id, callee.second)
                   .second)
            unsupported("a duplicate terminal invocation");
        }
        passInput(0, target, values[0], *instruction.receiver);
      }
      if (signature.receiver &&
          signature.receiver->type.kind != Kind::Reference)
        consume(*instruction.receiver, renamed(*signature.receiver, positions),
                at);
      next = 1;
    }
    if (values.size() - next != signature.parameters.size()) {
      unsupported("a call with a different number of arguments");
      return false;
    }
    for (std::size_t i = 0; i < signature.parameters.size(); ++i)
      passInput(i + 1, renamed(signature.parameters[i], positions),
                values[next + i], instruction.operands[i]);
    if (needsStore &&
        (nextFormal != signature.parameters.size() + 1 || cursor != at))
      unsupported("a contextual call missing formal inputs");
    if (!signature.result) {
      if (types.slots(returned) != 0)
        unsupported("a call whose result its scheme does not describe");
      return false;
    }
    Typed result = renamed(*signature.result, positions);
    if (instruction.receiver && signature.receiver)
      if (const auto element =
              elementOf(instruction, callee, signature, result,
                        renamed(*signature.receiver, positions), at))
        result.regions.front() = *element;
    std::unordered_set<Region> shown;
    if (signature.receiver)
      for (const Region region : signature.receiver->regions)
        shown.insert(region);
    for (const Typed &parameter : signature.parameters)
      shown.insert(parameter.regions.begin(), parameter.regions.end());
    std::vector<Region> pointed;
    behindPointers(*signature.result, false, pointed);
    for (const Region region : pointed)
      if (region != staticRegion && region != boundRegion &&
          !shown.contains(region))
        regained.push_back(positions[region - 1]);
    finishResult(instruction, result, at);
    return true;
  }

  void behindPointers(const Typed &value, bool behind,
                      std::vector<Region> &found) {
    if (value.regions.empty())
      return;
    switch (value.type.kind) {
    case Kind::RawPointer:
      behind = true;
      break;
    case Kind::Reference:
    case Kind::Array:
    case Kind::Class:
    case Kind::Enum:
      break;
    default:
      if (behind)
        found.insert(found.end(), value.regions.begin(), value.regions.end());
      return;
    }
    if (behind && value.type.kind != Kind::RawPointer) {
      found.insert(found.end(), value.regions.begin(), value.regions.end());
      return;
    }
    for (std::size_t i = 0; i < value.type.arguments.size(); ++i)
      behindPointers(types.argument(value, i), behind, found);
  }

  // An address without a type can come from an object whose own type hides
  // what is kept there. The slots that a pointer regains from one have to be
  // related to a lifetime of the signature, as a container's are to its `T`.
  void checkRegained() {
    if (regained.empty())
      return;
    std::unordered_map<Region, std::vector<Region>> shorter;
    for (const Flow &flow : output.problem.flows)
      shorter[flow.longer].push_back(flow.shorter);
    // Nothing that such a callable could be shows that it is for any lifetime.
    for (const CallableFlow &flow : callableFlows)
      for (const auto &[from, to] :
           {std::pair{flow.from, flow.to}, std::pair{flow.to, flow.from}})
        shorter[from].push_back(to);
    for (const Region region : regained) {
      std::unordered_set<Region> seen{region};
      std::vector<Region> pending{region};
      bool tied = false;
      while (!pending.empty() && !tied) {
        const Region next = pending.back();
        pending.pop_back();
        tied = next == boundRegion || output.problem.regions[next].universal;
        for (const Region reached : shorter[next])
          if (seen.insert(reached).second)
            pending.push_back(reached);
      }
      if (!tied)
        return unsupported(
            "a pointer that hides where its object's borrows are kept");
    }
  }

  void finishResult(const MirInstruction &instruction, const Typed &value,
                    Point at) {
    const auto receive = [&](const Typed &into) {
      if (into.regions.size() == value.regions.size())
        for (std::size_t i = 0; i < into.regions.size(); ++i)
          output.receivedSlots.emplace(
              std::pair(instruction.id, into.regions[i]), i);
    };
    if (instruction.result)
      receive(storages[valueStorage(*instruction.result)].typed);
    if (instruction.destination)
      receive(resolve(*instruction.destination).typed);
    else if (instruction.successResultDestination)
      receive(resolve(*instruction.successResultDestination).typed);
    defineResult(instruction, at, value, "the result of a call");
    if (!instruction.result)
      writeType(instruction, at, value);
    if (instruction.destination)
      store(*instruction.destination, value, at, false, "the result of a call");
    else if (instruction.successResultDestination)
      store(*instruction.successResultDestination, value, at, false,
            "the result of a call");
  }

  // The callee's signature says whether it gets a reference. MIR passes some
  // objects by value where it does, such as a temporary receiver.
  void pass(Point at, const Typed &parameter, const Typed &argument,
            const MirOperand &operand) {
    if (parameter.type.kind == Kind::Reference &&
        argument.type.kind != Kind::Reference &&
        argument.type.kind != Kind::NullPtr) {
      if (operand.kind != MirOperandKind::Value)
        return unsupported("a reference to a value without storage");
      // What the callee sees is the value, not a place it was read from.
      const std::uint32_t storage = valueStorage(operand.value);
      const Resolved object{.storage = storage,
                            .place = {.root = storage},
                            .typed = storages[storage].typed};
      leave(argument, Unrelated::Place);
      assign(at, parameter, borrow(at, object, parameter.type.referenceAccess),
             "an argument");
      return;
    }
    assign(at, parameter, argument, "an argument");
  }

  void construct(const MirInstruction &instruction, Point at) {
    if (const auto made =
            make(instruction, constructorArguments(instruction, at),
                 instruction.operands, instruction.info.type, at))
      finishResult(instruction, *made, at);
  }

  std::vector<Typed> constructorArguments(const MirInstruction &instruction,
                                          Point at) {
    const MirConstructorInstance *callee =
        instruction.constructorTarget
            ? program.findConstructorInstance(*instruction.constructorTarget)
            : nullptr;
    return arguments(instruction, at, nullptr,
                     callee ? &callee->parameterTypes : nullptr);
  }

  // The object an instruction's constructor makes from `values`, which are
  // those of `operands`.
  std::optional<Typed> make(const MirInstruction &instruction,
                            const std::vector<Typed> &values,
                            const std::vector<MirOperand> &operands,
                            const SemanticType &type, Point at) {
    const SignatureShape *signature = nullptr;
    std::optional<Typed> made =
        makeObject(instruction, values, operands, type, at, signature);
    if (!made)
      return made;
    if (!writeType(instruction, at, *made) && signature)
      showNeeds(*signature, {});
    return made;
  }

  std::optional<Typed> makeObject(const MirInstruction &instruction,
                                  const std::vector<Typed> &values,
                                  const std::vector<MirOperand> &operands,
                                  const SemanticType &type, Point at,
                                  const SignatureShape *&signature) {
    const MirConstructorInstance *callee =
        instruction.constructorTarget
            ? program.findConstructorInstance(*instruction.constructorTarget)
            : nullptr;
    const HirConstructorInstance *declared =
        callee ? hir.findConstructorInstance(callee->id) : nullptr;
    if (!declared || declared->declaration == 0) {
      if (values.size() == 1) {
        Typed whole = values.front();
        if (type.kind != Kind::Reference) {
          copyOut(values);
          while (whole.type.kind == Kind::Reference)
            whole = types.referent(whole);
        }
        if (sameShape(whole.type, type))
          return whole;
      }
      if (std::all_of(values.begin(), values.end(),
                      [](const Typed &value) { return value.regions.empty(); }))
        // Nothing borrowed goes in.
        return constant(type);
      unsupported("a construction without a declared constructor");
      return std::nullopt;
    }
    const MirClassInstance *owner = program.findClassInstance(callee->owner);
    if (!owner) {
      unsupported("a constructor without its class");
      return std::nullopt;
    }
    signature =
        types.signature({SchemeOwner::Kind::Constructor, declared->declaration},
                        MirBodyKind::Constructor, callee->id, &owner->type,
                        callee->typeArguments, callee->parameterTypes, nullptr);
    if (!signature)
      return std::nullopt;
    if (values.size() != signature->parameters.size()) {
      unsupported("a call with a different number of arguments");
      return std::nullopt;
    }
    needBody(callee->definitionKind == MirDefinitionKind::Source, callee->body,
             *signature, {MirBodyKind::Constructor, callee->id});
    const std::vector<Region> positions =
        applySignature(*signature, {MirBodyKind::Constructor, callee->id}, at);
    for (std::size_t i = 0; i < values.size(); ++i)
      pass(at, renamed(signature->parameters[i], positions), values[i],
           operands[i]);
    if (!signature->receiver) {
      if (types.slots(owner->type) != 0)
        unsupported("a constructor without its object");
      return constant(owner->type);
    }
    const Typed made = renamed(*signature->receiver, positions);
    return made.type.kind == Kind::Reference ? types.referent(made) : made;
  }

  // The place of an owner or storage class that an intrinsic reads or changes.
  std::optional<Resolved> holderPlace(const MirOperand &operand) {
    if (operand.kind != MirOperandKind::Value)
      return std::nullopt;
    MirValueId id = operand.value;
    for (const MirInstruction *made = definitionOf(id);
         made && made->operands.size() == 1 &&
         (made->kind == MirInstructionKind::Load ||
          made->kind == MirInstructionKind::CallInput);
         made = definitionOf(id)) {
      const MirOperand &from = made->operands.front();
      if (from.kind == MirOperandKind::Value) {
        id = from.value;
        continue;
      }
      if (from.kind != MirOperandKind::Copy &&
          from.kind != MirOperandKind::BorrowRead &&
          from.kind != MirOperandKind::BorrowWrite)
        break;
      Resolved place = resolve(from.place);
      while (place.typed.type.kind == Kind::Reference)
        stepThrough(place);
      return place;
    }
    const std::uint32_t storage = valueStorage(id);
    Resolved place{.storage = storage,
                   .place = {.root = storage},
                   .typed = storages[storage].typed};
    while (place.typed.type.kind == Kind::Reference)
      stepThrough(place);
    return place;
  }
  const MirInstruction *definitionOf(MirValueId id) const {
    return id < definitions.size() ? definitions[id] : nullptr;
  }

  void intrinsic(const MirInstruction &instruction, std::vector<Typed> values,
                 Point at) {
    const IntrinsicKind kind = instruction.intrinsic;
    const IntrinsicEffect effect = effectOf(kind);
    if (kind == IntrinsicKind::FunctionPointerFromItem) {
      const SemanticType pointer = instruction.result
                                       ? valueType(*instruction.result).first
                                       : SemanticType(Kind::Void);
      const SemanticType none(Kind::Unknown);
      const SemanticType &callable =
          pointer.arguments.empty() ? none : pointer.arguments.front();
      const auto slots =
          instruction.functionPointerLambdaTarget
              ? convertClosure(program.findLambda(
                                   *instruction.functionPointerLambdaTarget),
                               callable, at)
              : convertFunction(
                    instruction.functionPointerFunctionTarget
                        ? program.findFunctionInstance(
                              *instruction.functionPointerFunctionTarget)
                        : nullptr,
                    callable, at);
      // The function itself is only named.
      leave(values, Unrelated::Read);
      if (slots && slots->size() == types.slots(pointer))
        finishResult(instruction, {.type = pointer, .regions = *slots}, at);
      else if (slots)
        unsupported("a pointer whose slots are not its signature's");
      return;
    }
    const std::vector<Typed> given = values;
    const auto operandOf = [&](std::size_t value) -> const MirOperand & {
      if (!instruction.receiver)
        return instruction.operands[value];
      return value == 0 ? *instruction.receiver
                        : instruction.operands[value - 1];
    };
    std::vector<SemanticType> parameters;
    for (const Typed &value : values)
      parameters.push_back(value.type);
    const IntrinsicShape &shape = types.intrinsic(
        kind, parameters,
        instruction.result ? valueType(*instruction.result).first
                           : SemanticType(Kind::Void));
    if (kind == IntrinsicKind::FunctionPointerInvoke && shape.signature) {
      if (!borrowsNothing(values, instruction))
        (void)applyCall(instruction, values, *shape.signature,
                        {MirBodyKind::Lambda, staticSlotPosition},
                        shape.result.type, at);
      return;
    }
    // MIR passes some holders by value where a reference is declared. The
    // reference is to the place the holder was read from.
    if (shape.signature)
      for (std::size_t i = 0; i < values.size(); ++i) {
        const Typed &declared = shape.signature->parameters[i];
        if (declared.type.kind != Kind::Reference ||
            values[i].type.kind == Kind::Reference)
          continue;
        const std::size_t operand = i - (instruction.receiver ? 1 : 0);
        const auto holder = operand < instruction.operands.size()
                                ? holderPlace(instruction.operands[operand])
                                : std::nullopt;
        if (!holder) {
          if (!values[i].regions.empty())
            unsupported("an operation on storage without its place");
          continue;
        }
        if (effect.replaces && i == 0) {
          access(at, *holder, AccessKind::Exclusive, "a construction");
          destroyPart(*holder, at);
          values[i].regions.insert(values[i].regions.begin(),
                                   temporaryRegion());
          values[i].type = declared.type;
        } else {
          values[i] = borrow(at, *holder, declared.type.referenceAccess);
        }
      }
    if (borrowsNothing(values, instruction))
      return;
    if (shape.incomplete) {
      unsupported("the intrinsic " + std::string(name(kind)) + ": " +
                  *shape.incomplete);
      return;
    }

    // The regions of this use, by number.
    std::vector<Region> regions;
    for (const Typed &value : values) {
      // A holder that was passed by value has its reference's own as well.
      const std::size_t own =
          shape.parameters[&value - values.data()].regions.size();
      regions.insert(regions.end(),
                     value.regions.end() - static_cast<std::ptrdiff_t>(own),
                     value.regions.end());
    }
    Typed result{.type = shape.result.type};
    if (shape.signature) {
      if (shape.signature->callable) {
        unsupported("a call through a callable");
        return;
      }
      const std::vector<Region> positions =
          applySignature(*shape.signature, {MirBodyKind::Function, 0}, at);
      for (std::size_t i = 0; i < values.size(); ++i)
        pass(at, renamed(shape.signature->parameters[i], positions), values[i],
             operandOf(i));
      if (shape.signature->result)
        result = renamed(*shape.signature->result, positions);
    } else {
      const std::vector<SlotKind> kinds = types.layout(result.type).kinds;
      for (const SlotKind kind : kinds)
        result.regions.push_back(slotRegion(kind));
    }
    regions.insert(regions.end(), result.regions.begin(), result.regions.end());
    const auto region = [&](Region number) {
      return number == staticRegion || number == boundRegion
                 ? number
                 : regions[number - 1];
    };
    for (const auto &[longer, shorter] : shape.relations)
      flow(at, region(longer), region(shorter), "an operation");
    for (const Region number : shape.unverified) {
      regained.push_back(region(number));
      leave({.type = {}, .regions = {region(number)}}, Unrelated::Untyped);
    }
    if (shape.construction) {
      const Typed object = renamed(*shape.construction, regions);
      std::vector<MirOperand> operands;
      for (std::size_t i = shape.firstArgument; i < values.size(); ++i)
        operands.push_back(operandOf(i));
      if (const auto made = make(instruction,
                                 {values.begin() + static_cast<std::ptrdiff_t>(
                                                       shape.firstArgument),
                                  values.end()},
                                 operands, object.type, at))
        assign(at, object, *made, "a construction");
    }
    // The shared description lists every flow of the operation. What it does
    // not name is only read, but a result has to come from somewhere.
    leave(given, Unrelated::Read);
    leave(values, Unrelated::Read);
    if (!shape.signature && !allRelated(result))
      unsupported("the intrinsic " + std::string(name(kind)) +
                  " with a result that nothing describes");
    if (instruction.result)
      finishResult(instruction, result, at);
  }

  void compute(const MirInstruction &instruction, Point at) {
    std::vector<Typed> values;
    const auto evaluateAll = [&] {
      for (const MirOperand &operand : instruction.operands)
        values.push_back(evaluate(operand, at));
    };
    const SemanticType resultType = instruction.result
                                        ? valueType(*instruction.result).first
                                        : SemanticType(Kind::Void);
    const std::size_t resultSlots = types.slots(resultType);
    switch (instruction.operation) {
    case MirOperation::Literal:
    case MirOperation::EnumConstant:
    case MirOperation::FunctionItem:
    case MirOperation::NativeCallback:
      if (instruction.operation == MirOperation::NativeCallback) {
        const MirNativeCallbackAdapter *adapter =
            instruction.nativeCallbackAdapter
                ? program.findNativeCallbackAdapter(
                      *instruction.nativeCallbackAdapter)
                : nullptr;
        // C gives and gets what the signature says, like any other caller.
        const auto parameters =
            instruction.info.type.nativeFunctionParameterTypes();
        const SemanticType *const result =
            instruction.info.type.nativeFunctionReturnType();
        const auto slots = convertFunction(
            adapter ? program.findFunctionInstance(adapter->target) : nullptr,
            SemanticType::functionSignature(
                result ? *result : SemanticType(Kind::Unknown),
                {parameters.begin(), parameters.end()},
                ReceiverMutability::ReadOnly),
            at);
        // C keeps nothing about the lifetimes that a callback names.
        if (slots && std::ranges::any_of(*slots, [](Region region) {
              return region != boundRegion && region != staticRegion;
            }))
          unsupported("a conversion to a callable that cannot say what the "
                      "function needs");
      }
      evaluateAll();
      if (instruction.result)
        defineResult(instruction, at, constant(instruction.info.type),
                     "a constant");
      return;
    case MirOperation::Identity:
    case MirOperation::Convert:
    case MirOperation::PointerAdd:
    case MirOperation::PointerSubtract:
      for (const MirOperand &operand : instruction.operands)
        values.push_back(evaluate(operand, at, resultType));
      if (!values.empty())
        defineResult(instruction, at, values[0], "a conversion");
      return;
    case MirOperation::Comma:
      for (const MirOperand &operand : instruction.operands)
        values.push_back(evaluate(operand, at, resultType));
      if (!values.empty()) {
        defineResult(instruction, at, values.back(), "a value");
        values.pop_back();
        leave(values, Unrelated::Discarded);
      }
      return;
    case MirOperation::Aggregate: {
      if (resultSlots == 0) {
        evaluateAll();
        copyOut(values);
        return;
      }
      const std::uint32_t storage = valueStorage(*instruction.result);
      const Typed whole = storages[storage].typed;
      define(storage, at);
      const bool pack = whole.type.kind == Kind::TypePack;
      if (whole.type.kind == Kind::Array ||
          (pack &&
           instruction.operands.size() == whole.type.arguments.size())) {
        // `{}` makes elements of their own defaults.
        if (instruction.operands.empty())
          leave(whole, Unrelated::Nothing);
        for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
          const Typed element = types.argument(whole, pack ? i : 0);
          assign(at, element,
                 evaluate(instruction.operands[i], at, element.type),
                 "an element");
        }
        return;
      }
      unsupported(std::string("an aggregate ") + kindName(whole.type.kind));
      return;
    }
    case MirOperation::Index:
      evaluateAll();
      // An element that borrows nothing is copied out of what holds it.
      if (resultSlots == 0) {
        leave(values, Unrelated::Read);
        return;
      }
      if (!values.empty() && values[0].type.kind == Kind::Array) {
        defineResult(instruction, at, types.argument(values[0], 0),
                     "an element");
        return;
      }
      unsupported("an index of a value");
      return;
    case MirOperation::Closure: {
      if (resultSlots == 0) {
        evaluateAll();
        copyOut(values);
        return;
      }
      closure(instruction, at);
      return;
    }
    case MirOperation::PayloadConstruct: {
      if (resultSlots == 0) {
        evaluateAll();
        copyOut(values);
        return;
      }
      const std::uint32_t storage = valueStorage(*instruction.result);
      define(storage, at);
      const Typed whole = storages[storage].typed;
      if (!instruction.enumVariant) {
        unsupported("an enum construction without its variant");
        return;
      }
      std::unordered_set<Region> filled;
      for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
        const Typed payload = types.payload(whole, *instruction.enumVariant, i);
        assign(at, payload, evaluate(instruction.operands[i], at, payload.type),
               "a payload");
        filled.insert(payload.regions.begin(), payload.regions.end());
      }
      for (const Region region : whole.regions)
        if (!filled.contains(region))
          leave({.type = {}, .regions = {region}}, Unrelated::Nothing);
      return;
    }
    case MirOperation::PayloadExtract:
      extract(instruction, at);
      return;
    case MirOperation::AddressOf:
      evaluateAll();
      if (!values.empty())
        defineResult(instruction, at, values[0], "an address");
      return;
    case MirOperation::None:
    case MirOperation::PointerDifference:
    case MirOperation::Add:
    case MirOperation::Subtract:
    case MirOperation::Multiply:
    case MirOperation::Divide:
    case MirOperation::Remainder:
    case MirOperation::BitwiseAnd:
    case MirOperation::BitwiseOr:
    case MirOperation::BitwiseXor:
    case MirOperation::ShiftLeft:
    case MirOperation::ShiftRight:
    case MirOperation::Equal:
    case MirOperation::NotEqual:
    case MirOperation::Less:
    case MirOperation::LessEqual:
    case MirOperation::Greater:
    case MirOperation::GreaterEqual:
    case MirOperation::Positive:
    case MirOperation::Negate:
    case MirOperation::LogicalNot:
    case MirOperation::BitwiseNot:
    case MirOperation::Assign:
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
    case MirOperation::PreIncrement:
    case MirOperation::PreDecrement:
    case MirOperation::PostIncrement:
    case MirOperation::PostDecrement:
      evaluateAll();
      leave(values, Unrelated::Read);
      if (resultSlots != 0)
        unsupported("the operation " +
                    std::string(name(instruction.operation)) +
                    " with a borrowed result");
      return;
    case MirOperation::Count:
      break;
    }
    unsupported("an operation the check does not know");
  }

  void closure(const MirInstruction &instruction, Point at) {
    const std::uint32_t storage = valueStorage(*instruction.result);
    define(storage, at);
    const Typed whole = storages[storage].typed;
    if (instruction.operands.size() != types.captures(whole.type)) {
      unsupported("a closure whose captures do not match its operands");
      return;
    }
    for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
      const Typed capture = types.capture(whole, i);
      assign(at, capture, evaluate(instruction.operands[i], at, capture.type),
             "a capture");
    }
  }

  void extract(const MirInstruction &instruction, Point at) {
    if (instruction.operands.empty() || !instruction.enumVariant ||
        !instruction.payloadIndex || !instruction.payloadExtractionKind) {
      unsupported("a payload extraction without its payload");
      return;
    }
    leaveOperands(Unrelated::Place);
    const MirOperand &subject = instruction.operands.front();
    Resolved place;
    if (subject.place != 0) {
      place = resolve(subject.place);
    } else if (subject.kind == MirOperandKind::Value) {
      place.storage = valueStorage(subject.value);
      place.place.root = place.storage;
      place.typed = storages[place.storage].typed;
    } else {
      place.storage = loanStorage(subject.loan);
      place.place.root = place.storage;
      place.typed = storages[place.storage].typed;
    }
    while (place.typed.type.kind == Kind::Reference)
      stepThrough(place);
    place.typed = types.payload(place.typed, *instruction.enumVariant,
                                *instruction.payloadIndex);
    place.place.projections.push_back(
        payloadPart(*instruction.enumVariant, *instruction.payloadIndex));
    switch (*instruction.payloadExtractionKind) {
    case PayloadExtractionKind::CopyValue:
    case PayloadExtractionKind::CopyReference:
      access(at, place, AccessKind::Read, "a read");
      defineResult(instruction, at, place.typed, "a payload");
      return;
    case PayloadExtractionKind::MoveValue:
    case PayloadExtractionKind::TransferReference:
      access(at, place, AccessKind::Exclusive, "a move");
      defineResult(instruction, at, place.typed, "a payload");
      return;
    case PayloadExtractionKind::BorrowValue:
    case PayloadExtractionKind::ReborrowReference: {
      while (place.typed.type.kind == Kind::Reference)
        stepThrough(place);
      const MirValue *value =
          instruction.result ? body.findValue(*instruction.result) : nullptr;
      defineResult(
          instruction, at,
          borrow(at, place, value ? value->info.access : AccessMode::ReadOnly),
          "a payload");
      return;
    }
    }
  }

  void callInput(const MirInstruction &instruction, Point at) {
    if (instruction.operands.size() != 1) {
      unsupported("a call input without its operand");
      return;
    }
    const MirOperand &operand = instruction.operands.front();
    Typed value;
    if (borrows(instruction.callInputKind)) {
      const bool exclusive = mutates(instruction.callInputKind);
      if (instruction.result && deferredReceiver(*instruction.result)) {
        leaveOperands(Unrelated::Place);
        // Only the selected place is saved. Its contents can change while
        // the arguments run, so the later borrow reads their slots.
        const std::uint32_t storage = valueStorage(*instruction.result);
        define(storage, at);
        leave(storages[storage].typed, Unrelated::DeferredReceiver);
        return;
      }
      std::optional<Reservation> reservation;
      if (operand.kind == MirOperandKind::Value) {
        leaveOperands(Unrelated::Place);
        const std::uint32_t storage = valueStorage(operand.value);
        value = storages[storage].typed;
        if (value.type.kind == Kind::Reference) {
          use(storage, at);
        } else {
          value = borrow(
              at,
              {.storage = storage, .place = {.root = storage}, .typed = value},
              exclusive ? AccessMode::Mutable : AccessMode::ReadOnly);
        }
      } else {
        value = evaluate(operand, at, &reservation);
      }
      if (instruction.destination) {
        // The operand moved into a temporary the reference names.
        unsupported("a borrowed call input with a destination");
      }
      if (value.type.kind != Kind::Reference)
        unsupported("a borrowed call input that is not a reference");
      defineResult(instruction, at, value, "an argument");
      if (reservation && instruction.result)
        reservations.insert_or_assign(*instruction.result, *reservation);
      return;
    }
    value = evaluate(operand, at);
    defineResult(instruction, at, value, "an argument");
    if (instruction.destination)
      store(*instruction.destination, value, at, false, "an argument");
  }

  void borrowInstruction(const MirInstruction &instruction, Point at) {
    if (instruction.operands.empty() || !instruction.loan) {
      unsupported("a borrow without its place");
      return;
    }
    // Its users name the borrowed place exactly.
    MirOperand operand = instruction.operands.front();
    if (const auto place = placeOf(*instruction.loan);
        place && !instruction.result)
      operand.place = *place;
    else if (carrierStorage(instruction) && !instruction.result)
      return leaveOperands(Unrelated::Restated);
    const MirLoan *loan = body.findLoan(*instruction.loan);
    const bool constructorField =
        body.kind == MirBodyKind::Constructor && loan && loan->storedField != 0;
    const bool named = namedLoans.contains(*instruction.loan) ||
                       instruction.result.has_value() || constructorField;
    if (!named)
      return leaveOperands(Unrelated::Restated);
    const std::uint32_t kept = instruction.result
                                   ? valueStorage(*instruction.result)
                                   : loanStorage(*instruction.loan);
    const Typed value = evaluate(operand, at, storages[kept].typed.type);
    if (instruction.result)
      defineResult(instruction, at, value, "a borrow");
    if (namedLoans.contains(*instruction.loan) && !instruction.result) {
      const std::uint32_t storage = loanStorage(*instruction.loan);
      define(storage, at);
      assign(at, storages[storage].typed, value, "a borrow");
    }
    if (constructorField) {
      const auto receiver = storageIndex.find({Root::This, 0});
      if (receiver == storageIndex.end())
        return unsupported(std::string(fieldWithoutObject));
      const Typed object = types.referent(storages[receiver->second].typed);
      initializedFields.insert(loan->storedField);
      use(receiver->second, at);
      assign(at, types.field(object, loan->storedField), value,
             "a field initializer");
    }
  }

  void generate(const MirInstruction &instruction, Point at) {
    switch (instruction.kind) {
    case MirInstructionKind::Compute:
      compute(instruction, at);
      break;
    case MirInstructionKind::Load:
      for (const MirOperand &operand : instruction.operands) {
        const Typed value =
            instruction.result
                ? evaluate(operand, at, valueType(*instruction.result).first)
                : evaluate(operand, at);
        if (instruction.result)
          defineResult(instruction, at, value, "a read");
        else
          leave(value, Unrelated::Discarded);
      }
      if (const auto stored = storedAfter.find(instruction.id);
          stored != storedAfter.end())
        storeParameter(*body.findLoan(stored->second), nextPoint());
      break;
    case MirInstructionKind::Move:
      for (const MirOperand &operand : instruction.operands) {
        const Typed value = evaluate(operand, at);
        defineResult(instruction, at, value, "a move");
        if (instruction.destination)
          store(*instruction.destination, value, at, false, "a move");
      }
      break;
    case MirInstructionKind::Initialize:
    case MirInstructionKind::Assign: {
      if (instruction.destination && instruction.operands.empty() &&
          (body.kind == MirBodyKind::FieldInitializers ||
           types.slots(resolve(*instruction.destination).typed.type) == 0)) {
        // A field without a default, or a constant kept outside MIR.
        leaveOperands(Unrelated::Nothing);
        break;
      }
      if (!instruction.destination || instruction.operands.size() != 1) {
        unsupported("a store without its place and value");
        break;
      }
      const MirOperand &operand = instruction.operands.front();
      Typed value =
          evaluate(operand, at, resolve(*instruction.destination).typed.type);
      if (operand.kind == MirOperandKind::Loan &&
          resolve(*instruction.destination).typed.type.kind !=
              Kind::Reference &&
          types.slots(value.type) != 0 &&
          body.findPlace(*instruction.destination)->root ==
              MirPlaceRootKind::Temporary)
        unsupported("a reference kept in a temporary of its object's type");
      Point stored = at;
      if (operand.place != 0 && !value.regions.empty() &&
          resolve(operand.place).storage ==
              resolve(*instruction.destination).storage) {
        stored = nextPoint();
        value = park(std::move(value), at, stored);
      }
      store(*instruction.destination, value, stored,
            instruction.kind == MirInstructionKind::Assign, "a store");
      defineResult(instruction, stored, value, "a store");
      keepLoan(instruction);
      break;
    }
    case MirInstructionKind::Modify: {
      for (const MirOperand &operand : instruction.operands)
        leave(evaluate(operand, at), Unrelated::Read);
      if (!instruction.destination)
        break;
      const Resolved place = resolve(*instruction.destination);
      // An address that moves keeps its slots.
      leave(place.typed, Unrelated::Read);
      access(at, place, AccessKind::Read, "a read");
      access(at, place, AccessKind::Write, "an assignment");
      if (!place.typed.regions.empty() &&
          place.typed.type.kind != Kind::RawPointer)
        unsupported("an update of a borrowed value");
      if (instruction.result)
        defineResult(instruction, at, place.typed, "an update");
      break;
    }
    case MirInstructionKind::Borrow:
      borrowInstruction(instruction, at);
      break;
    case MirInstructionKind::ActivateBorrow:
      if (instruction.loan)
        if (const auto pending = loanReservations.find(*instruction.loan);
            pending != loanReservations.end()) {
          const auto wake = [&](MirLoanId loan, const Reservation &reserved) {
            const Typed kept = storages[loanStorage(loan)].typed;
            if (!kept.regions.empty())
              activate(at, reserved, kept.regions.front());
          };
          wake(*instruction.loan, pending->second);
          for (const auto &[inner, outer] : dormantLoans)
            if (outer == *instruction.loan)
              if (const auto also = loanReservations.find(inner);
                  also != loanReservations.end())
                wake(inner, also->second);
          break;
        }
      unsupported("an activation without its borrow");
      break;
    case MirInstructionKind::CallInput:
      callInput(instruction, at);
      break;
    case MirInstructionKind::Call:
      call(instruction, at);
      break;
    case MirInstructionKind::Construct:
      construct(instruction, at);
      break;
    case MirInstructionKind::InitializeBase:
      if (!instruction.destination) {
        unsupported("a base without its place");
        break;
      }
      {
        const Resolved base = resolve(*instruction.destination);
        use(base.storage, at);
        if (const auto made =
                make(instruction, constructorArguments(instruction, at),
                     instruction.operands, base.typed.type, at))
          assign(at, base.typed, *made, "a base");
      }
      break;
    case MirInstructionKind::Drop:
    case MirInstructionKind::CleanupBeforeAssign:
      if (!instruction.destination) {
        unsupported("a drop without its place");
        break;
      }
      {
        leaveOperands(Unrelated::Ends);
        const Resolved place = resolve(*instruction.destination);
        dropped.push_back(place.storage);
        access(at, place, AccessKind::End, "the end of its value");
        if (types.destroys(place.typed.type))
          destroyPart(place, at);
      }
      break;
    case MirInstructionKind::Lifecycle:
      if (instruction.fullExpressionEnd != 0)
        fullEnds.push_back({instruction.id, at,
                            std::ranges::find(body.fullExpressions,
                                              instruction.fullExpressionEnd,
                                              &MirFullExpression::id)
                                ->hirExpression});
      break;
    // A conclusion of the older analysis.
    case MirInstructionKind::EndBorrow:
      break;
    // Runs initializers that take no borrowed input.
    case MirInstructionKind::CallBody:
      break;
    case MirInstructionKind::AllocateObject:
      // Its place is still empty. If the constructor fails, only the storage is
      // given back.
      leaveOperands(Unrelated::Nothing);
      if (instruction.destination)
        define(resolve(*instruction.destination).storage, at);
      if (instruction.result)
        defineResult(instruction, at, constant(instruction.info.type),
                     "an allocation");
      break;
    case MirInstructionKind::EnsureThreadLocal:
    case MirInstructionKind::DrainThreadLocals:
    case MirInstructionKind::BeginThreadLocals:
      break;
    case MirInstructionKind::ParkRangeCursor:
    case MirInstructionKind::RestoreRangeCursor:
      unsupported("a parked range cursor");
      break;
    case MirInstructionKind::AsyncCurrentWaker:
    case MirInstructionKind::AsyncLoadState:
    case MirInstructionKind::AsyncStoreState:
    case MirInstructionKind::AsyncComplete:
      unsupported("an async instruction");
      break;
    case MirInstructionKind::Count:
      unsupported("an instruction the check does not know");
      break;
    }
    if (body.kind == MirBodyKind::Constructor && instruction.result)
      if (const MirConstructorInitializer *initializer =
              mirRecordPublishedConstructorInitializer(
                  program, body, address.owner, instruction))
        publishInitializer(*initializer, *instruction.result, at);
  }

  // MIR states some field initializers only as the instruction that computes
  // the value.
  void publishInitializer(const MirConstructorInitializer &initializer,
                          MirValueId value, Point at) {
    const auto receiver = storageIndex.find({Root::This, 0});
    if (receiver == storageIndex.end())
      return unsupported(std::string(fieldWithoutObject));
    initializedFields.insert(initializer.field);
    const Typed object = types.referent(storages[receiver->second].typed);
    use(receiver->second, at);
    assign(at, types.field(object, initializer.field),
           storages[valueStorage(value)].typed, "a field initializer");
  }

  void passTo(MirBlockId target, const std::vector<MirOperand> &values,
              Point at) {
    const MirBlock *block = body.findBlock(target);
    if (!block || values.size() != block->parameters.size()) {
      if (target != 0 && (!block || !values.empty()))
        unsupported("a join that does not match its values");
      return;
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
      const std::uint32_t storage = valueStorage(block->parameters[i].value);
      const Typed value = evaluate(values[i], at, storages[storage].typed.type);
      define(storage, at);
      assign(at, storages[storage].typed, value, "a join");
    }
  }

  void generate(const MirTerminator &terminator) {
    Point at = nextPoint();
    switch (terminator.kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Branch:
    case MirTerminatorKind::Switch:
      if (terminator.value)
        leave(evaluate(*terminator.value, at), Unrelated::Read);
      break;
    case MirTerminatorKind::None:
      unsupported("a block without an end");
      break;
    case MirTerminatorKind::Invoke:
    case MirTerminatorKind::Unreachable:
    case MirTerminatorKind::ContinueFailure:
    case MirTerminatorKind::ContainFailure:
    case MirTerminatorKind::TerminateCleanupFailure:
      break;
    case MirTerminatorKind::Return:
      if (terminator.value) {
        returns = true;
        const Typed value = evaluate(*terminator.value, at, body.returnType);
        returns = false;
        if (hasResult)
          assign(at, declaredResult, value, "a return");
        else if (!value.regions.empty() && types.slots(body.returnType) != 0)
          unsupported("a returned borrow without a declared result");
        else
          copyOut({value});
      } else if (types.slots(body.returnType) != 0 &&
                 body.kind != MirBodyKind::Constructor) {
        unsupported("a return without its borrowed value");
      }
      at = nextPoint();
      exits.push_back(at);
      break;
    case MirTerminatorKind::PropagateFailure:
    case MirTerminatorKind::Exit:
      exits.push_back(at);
      break;
    case MirTerminatorKind::Suspend:
    case MirTerminatorKind::ResumeDispatch:
    case MirTerminatorKind::SuspendReturn:
      unsupported("an async terminator");
      break;
    }
    passTo(terminator.target, terminator.targetArguments, at);
    passTo(terminator.elseTarget, terminator.elseArguments, at);
    for (const MirSwitchTarget &target : terminator.switchTargets)
      passTo(target.target, target.arguments, at);
  }
};

} // namespace

std::vector<MirBlockId> successors(const MirTerminator &terminator) {
  switch (terminator.kind) {
  case MirTerminatorKind::Goto:
    return {terminator.target};
  case MirTerminatorKind::Branch:
  case MirTerminatorKind::Invoke:
    return {terminator.target, terminator.elseTarget};
  case MirTerminatorKind::Switch: {
    std::vector<MirBlockId> result;
    for (const MirSwitchTarget &target : terminator.switchTargets)
      result.push_back(target.target);
    result.push_back(terminator.target);
    result.push_back(terminator.elseTarget);
    return result;
  }
  case MirTerminatorKind::ContinueFailure:
  case MirTerminatorKind::ContainFailure:
    return {terminator.target, terminator.elseTarget};
  case MirTerminatorKind::None:
  case MirTerminatorKind::Return:
  case MirTerminatorKind::PropagateFailure:
  case MirTerminatorKind::Unreachable:
  case MirTerminatorKind::Exit:
  case MirTerminatorKind::TerminateCleanupFailure:
    return {};
  case MirTerminatorKind::Suspend:
  case MirTerminatorKind::ResumeDispatch:
  case MirTerminatorKind::SuspendReturn:
    return {terminator.target, terminator.elseTarget};
  }
  return {};
}

GeneratedBody generateBody(const HirProgram &hir, const MirProgram &program,
                           TypeTable &types, MirBodyAddress address,
                           const InferredTable &inferred,
                           const std::set<CalleeKey> &lending,
                           const HirBody *source, const BodyWrites &writes,
                           const RankCallPlan *calls) {
  const MirBody *body = findMirBody(program, address);
  if (!body) {
    GeneratedBody missing;
    ++missing.unsupported["a body that does not exist"];
    return missing;
  }
  return Generator(hir, program, types, address, *body, inferred, lending,
                   source, writes, nullptr, nullptr, calls)
      .run();
}

GeneratedBody
generateBodyInContext(const HirProgram &hir, const MirProgram &program,
                      TypeTable &types, const RankSignature &context,
                      const InferredRelations &ordinaryNeeds,
                      const InferredTable &inferred,
                      const std::set<CalleeKey> &lending, const HirBody *source,
                      const BodyWrites &writes, const RankCallPlan *calls) {
  const MirBody *body = findMirBody(program, context.address);
  if (!body) {
    GeneratedBody missing;
    ++missing.unsupported["a rank context without its body"];
    return missing;
  }
  return Generator(hir, program, types, context.address, *body, inferred,
                   lending, source, writes, &context, &ordinaryNeeds, calls)
      .run();
}

} // namespace lang::regions
