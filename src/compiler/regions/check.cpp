// Checks every body of a program and finds the relations signatures do not
// write (RFC 0021 LC-7).
//
// A body's result depends on its callees' inferred relations, so callees come
// first and a body is checked again when a callee's relations grow. They only
// grow and a signature has finitely many slots, so this ends at the least
// fixed point.

#include "../mir_verification_support.h"
#include "body.h"
#include "override.h"
#include "suggestion.h"
#include "written.h"

#include "gti/hir.h"
#include "gti/mir_printer.h"
#include "gti/region_check.h"
#include "gti/support.h"
#include "gti/work_census.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <iomanip>
#include <iostream>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>

namespace lang {
bool regions::GeneratedBody::coversStoreOrigins() const {
  if (stores.size() != storeSpans.size() ||
      stores.size() != storeInputs.size() ||
      flows.size() != problem.flows.size())
    return false;
  std::map<Point, InstructionSpan> ordered;
  for (const auto &[id, span] : storeSpans)
    if (!stores.contains(id) || span.first > span.end ||
        span.end > problem.regions.size() ||
        !ordered.emplace(span.point, span).second)
      return false;
  std::size_t end = 0;
  for (const auto &[point, span] : ordered) {
    if (span.first < end || point >= problem.pointCount)
      return false;
    end = span.end;
  }
  for (std::size_t i = 0; i < flows.size(); ++i) {
    const auto &origin = flows[i];
    if ((origin.role == FlowRole::ContextualStore) !=
        (origin.what == "a store in the contextual callee"))
      return false;
    if (origin.role != FlowRole::ContextualStore)
      continue;
    const auto site = stores.find(origin.instruction);
    if (site == stores.end() || i < site->second.first || i >= site->second.end)
      return false;
  }
  return true;
}

bool regions::GeneratedBody::verifiesStore(
    MirInstructionId instruction, const InferredRelations &needs) const {
  const auto site = stores.find(instruction);
  if (site == stores.end())
    return false;
  const auto &[point, positions, first, end] = site->second;
  const auto input = storeInputs.find(instruction);
  if (input == storeInputs.end())
    return false;
  const auto &call = input->second;
  const auto scheduled = storeSpans.find(instruction);
  if (scheduled == storeSpans.end())
    return false;
  const auto &span = scheduled->second;
  if (span.point != call.point || call.base < span.first ||
      call.base > span.end || call.count > span.end - call.base ||
      call.base != span.formalFirst || call.base + call.count != span.formalEnd)
    return false;
  if (call.point != point || point >= problem.pointCount || !call.base ||
      call.count != positions.size() || call.base > problem.regions.size() ||
      call.count > problem.regions.size() - call.base)
    return false;
  for (std::size_t i = 0; i < positions.size(); ++i)
    if (positions[i] != call.base + i ||
        problem.regions[positions[i]].universal)
      return false;
  if (first > end || end > problem.flows.size() || end > flows.size() ||
      end - first != needs.size())
    return false;
  auto index = first;
  for (const auto &[longer, shorter] : needs) {
    if (longer >= positions.size() ||
        (shorter != staticSlotPosition && shorter >= positions.size()))
      return false;
    const auto &edge = problem.flows[index];
    if (flows[index].instruction != instruction ||
        flows[index].role != FlowRole::ContextualStore ||
        flows[index].what != "a store in the contextual callee" ||
        edge.at != point || edge.longer != positions[longer] ||
        edge.shorter !=
            (shorter == staticSlotPosition ? staticRegion : positions[shorter]))
      return false;
    ++index;
  }
  return true;
}

namespace {

// The CPU time of this thread, so other work on the machine does not count.
struct Clock {
  static double now() {
    timespec time{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
    return static_cast<double>(time.tv_sec) * 1e6 +
           static_cast<double>(time.tv_nsec) / 1e3;
  }
};

double since(double start) { return Clock::now() - start; }

using namespace regions;
using Key = std::pair<MirBodyKind, std::size_t>;

constexpr std::string_view notLoweredCompletely =
    "a body that was not lowered completely";

// All of a problem. Symbols and run-time indexes are numbered across the
// program, so they count in the order in which they appear.
std::string digest(const Problem &problem) {
  std::vector<std::uint64_t> all;
  std::map<std::pair<Projection::Kind, std::uint64_t>, std::uint64_t> seen;
  const auto add = [&](auto... values) {
    (all.push_back(static_cast<std::uint64_t>(values)), ...);
  };
  const auto list = [&](const auto &values) {
    add(values.size());
    for (const auto value : values)
      add(value);
  };
  const auto place = [&](const Place &one) {
    add(one.root, one.projections.size());
    for (const Projection &step : one.projections) {
      const bool numbered =
          step.id != 0 && (step.kind == Projection::Kind::Part ||
                           step.kind == Projection::Kind::Element);
      add(step.kind,
          numbered ? seen.try_emplace({step.kind, step.id}, seen.size() + 1)
                         .first->second
                   : step.id);
    }
  };
  add(problem.entry, problem.pointCount, problem.blocks.size());
  for (const Block &block : problem.blocks) {
    add(block.first, block.last);
    list(block.successors);
  }
  add(problem.regions.size());
  for (const RegionInfo &region : problem.regions)
    add(region.variable, region.universal, region.writable);
  add(problem.variables.size());
  for (const regions::Variable &variable : problem.variables) {
    list(variable.regions);
    list(variable.observed);
    list(variable.uses);
    list(variable.definitions);
    list(variable.moves);
    list(variable.drops);
  }
  add(problem.flows.size());
  for (const Flow &flow : problem.flows)
    add(flow.at, flow.longer, flow.shorter);
  add(problem.loans.size());
  for (const Loan &loan : problem.loans) {
    add(loan.region, loan.issued, loan.exclusive, loan.local);
    place(loan.place);
  }
  add(problem.accesses.size());
  for (const Access &access : problem.accesses) {
    add(access.at, access.kind, access.through.has_value(),
        access.through.value_or(0));
    place(access.place);
  }
  for (const auto *pairs : {&problem.retired, &problem.known}) {
    add(pairs->size());
    for (const auto &[first, second] : *pairs)
      add(first, second);
  }
  const auto *const bytes = reinterpret_cast<const std::uint8_t *>(all.data());
  return llvm::toHex(llvm::BLAKE3::hash<16>(llvm::ArrayRef<std::uint8_t>(
                         bytes, all.size() * sizeof(std::uint64_t))),
                     true);
}

class ProgramCheck {
public:
  ProgramCheck(const HirProgram &hir, const MirProgram &program,
               RegionSchemeProvider &schemes, bool digests,
               bool compareCalls = false)
      : hir(hir), program(program), schemes(schemes), digests(digests),
        types(program, schemes, compareCalls),
        writtenTypes(std::make_shared<const WrittenTypes>(
            schemes.declarations(), hir.module(), program.target())) {
    for (const MirBodyAddress &address : program.incompleteBodies())
      incomplete.insert(findMirBody(program, address));
    initializing = findInitializing();
    uncovered = uncoveredDispatch();
  }

  RegionCheckReport run() {
    std::vector<Key> listed;
    order = settleOrdinary(listed);
    std::set<Key> ranked;
    for (const Key &key : order)
      if (hasRankCalls(key)) {
        check(key, reports.at(key), true);
        ranked.insert(key);
      }
    checkOverrides(listed, &ranked);
    doubtCallers();
    suggest();
    for (auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Accepted &&
          (ordinaryAccepted.contains(key) || !rankDependent.contains(key))) {
        const auto signature = signatures.find(key);
        report.row = determinedRegionRelations(
            signature == signatures.end() || !signature->second
                ? std::string()
                : numbering(*signature->second),
            report.inferred, lending.contains(key));
      }
    RegionCheckReport result;
    for (const Key &key : listed)
      result.bodies.push_back(std::move(reports.at(key)));
    countBodies(result);
    countMissingConstants(result);
    nameUninstantiated(result);
    // An empty override is listed only for its signature.
    if (listed.size() != order.size())
      result.skipped["empty"] -= listed.size() - order.size();
    return result;
  }

  std::optional<DispatchContracts>
  deriveDispatch(RegionBodyReport *caller = nullptr);
  std::string compareDispatch();

private:
  struct DispatchInventory {
    std::set<Key> affected;
    std::set<Key> unprovedBoundary;
  };
  DispatchInventory dispatchClosure() const;
  std::optional<DispatchContracts>
  deriveSettled(RegionBodyReport *caller, const std::vector<Key> &order,
                const DispatchInventory &inventory);
  // A stored relation row has no proof of the dispatch inventory its body
  // used. Even ordinary helpers in this comparison need their dependencies.
  bool sourceDependency(const Key &key) const {
    const auto id = key.second;
    if (key.first == MirBodyKind::Function) {
      const auto *source = hir.findFunctionInstance(id);
      const auto *body = program.findFunctionInstance(id);
      return source && body && source->id == id && body->id == id &&
             !source->bodyOmitted && source->declaration == body->declaration &&
             source->owner == body->owner && source->linkage == body->linkage &&
             source->parameterTypes == body->parameterTypes &&
             source->returnType == body->returnType &&
             source->typeArguments == body->typeArguments &&
             source->valueArguments == body->valueArguments &&
             body->definitionKind == MirDefinitionKind::Source;
    }
    if (key.first == MirBodyKind::Constructor) {
      const auto *source = hir.findConstructorInstance(id);
      const auto *body = program.findConstructorInstance(id);
      return source && body && source->id == id && body->id == id &&
             !source->bodyOmitted && source->owner == body->owner &&
             source->generatedDefault == body->generatedDefault &&
             source->parameterTypes == body->parameterTypes &&
             source->typeArguments == body->typeArguments &&
             source->valueArguments == body->valueArguments &&
             body->definitionKind == MirDefinitionKind::Source;
    }
    if (key.first != MirBodyKind::Lambda)
      return false;
    const auto *source = hir.findLambda(id);
    const auto *body = program.findLambda(id);
    if (!source || !body || !source->source || source->id != id ||
        body->id != id || source->declaration != body->declaration ||
        source->type != body->type ||
        source->parameterTypes != body->parameterTypes ||
        source->returnType != body->returnType ||
        source->capability != body->capability ||
        source->captures.size() != body->captureTypes.size() ||
        source->captures.size() != body->captureModes.size())
      return false;
    for (std::size_t i = 0; i < source->captures.size(); ++i)
      if (source->captures[i].mode != body->captureModes[i] ||
          source->captures[i].type != body->captureTypes[i])
        return false;
    return true;
  }

  std::vector<Key> settleOrdinary(std::vector<Key> &listed) {
    std::vector<Key> order = calleesFirst();
    std::deque<Key> pending(order.begin(), order.end());
    std::set<Key> queued(order.begin(), order.end());
    while (!pending.empty()) {
      const Key key = pending.front();
      pending.pop_front();
      queued.erase(key);
      RegionBodyReport &report = reports[key];
      const std::size_t before = report.inferred.size();
      const bool lent = lending.contains(key);
      check(key, report);
      const bool binds = bindCallables(key, report);
      if (binds)
        check(key, report);
      if (!binds && report.inferred.size() == before &&
          lent == lending.contains(key))
        continue;
      inferred[key] = report.inferred;
      for (const Key &caller : callers[key])
        if (queued.insert(caller).second)
          pending.push_back(caller);
    }
    listed = order;
    checkOverrides(listed);
    doubtCallers();
    // Rank contracts are proved against the settled ordinary inference state.
    // They never feed their substitutions or extra needs back into that state.
    freezeOrdinaryProofs();
    return order;
  }

  const HirProgram &hir;
  const MirProgram &program;
  RegionSchemeProvider &schemes;
  const bool digests;
  TypeTable types;
  InferredTable inferred;
  // LC-5: the `operator*() mut` of cursors whose elements don't borrow the
  // cursor: their bodies lend what it refers to, and were excused nothing. One
  // that did not once stays out, so that bodies which call each other settle.
  std::set<Key> lending;
  std::set<Key> keeping;
  std::map<Key, std::vector<Key>> callers;
  // Every body that is judged, with those it calls or converts, in order.
  std::map<Key, std::vector<Key>> callees;
  // The bodies that make each closure.
  std::map<HirLambdaId, std::vector<Key>> makers;
  std::vector<Key> order;
  std::map<Key, RegionBodyReport> reports;
  // Bodies whose callers may have to provide something.
  std::set<Key> relating;
  std::map<Key, const SignatureShape *> signatures;
  // Contextual contracts are local to this immutable program and inference
  // state. Nothing from this table is exported as an ordinary callee row.
  using RankKey = std::pair<Key, std::vector<bool>>;
  std::set<Key> rankEligible;
  std::set<Key> ordinaryAccepted;
  // Until persisted contextual dependency identities exist, a newly accepted
  // caller must be checked from source again. Its ordinary row is no rank
  // proof.
  std::set<Key> rankDependent;
  InferredTable rankNeeds;
  std::map<RankKey, bool> rankProofs;
  std::map<RankKey, InferredRelations> contextualNeeds;
  std::set<Key> contextualOnly;
  std::set<RankKey> rankChecking;
  std::set<HirFunctionInstanceId> independentTargets;
  // Direct invocations and every source body that can reach one.
  // A fallback anywhere on that path cannot certify a caller.
  std::set<Key> invocationRoutes;
  bool witnessedCaller = false;

  void freezeOrdinaryProofs() {
    rankNeeds = inferred;
    for (const auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Accepted) {
        rankEligible.insert(key);
        ordinaryAccepted.insert(key);
        rankNeeds.insert_or_assign(key, report.inferred);
      }
    // A local certificate needs the complete ordinary dependency proof,
    // including conversion targets. Cycles keep their ordinary judgment;
    // contextual recursion is handled separately and conservatively below.
    for (bool changed = true; changed;) {
      changed = false;
      for (auto it = rankEligible.begin(); it != rankEligible.end();) {
        const auto found = callees.find(*it);
        const bool missing =
            found != callees.end() &&
            std::ranges::any_of(found->second, [&](const Key &callee) {
              return reports.contains(callee) && !rankEligible.contains(callee);
            });
        if (missing) {
          it = rankEligible.erase(it);
          changed = true;
        } else
          ++it;
      }
    }
  }

  bool hasRankCalls(const Key &key) const {
    const auto found = callees.find(key);
    return found != callees.end() &&
           std::ranges::any_of(found->second, [&](const Key &callee) {
             const auto signature = signatures.find(callee);
             return rankEligible.contains(callee) &&
                    signature != signatures.end() && signature->second &&
                    !signature->second->rankInputs.empty();
           });
  }

  // Only the final settled plan can certify an invocation. An ordinary
  // fallback is still useful to diagnose a body, but provides no witness.
  bool completeInvocations(const Key &key, const GeneratedBody &generated,
                           bool root) const {
    const auto *body = findMirBody(program, {key.first, key.second});
    if (!body || !generated.decisionsVerified || !generated.signature ||
        !generated.missingNeeds.empty() || !generated.withoutNeeds.empty() ||
        generated.problem.blocks.empty())
      return false;
    std::unordered_map<MirInstructionId, const MirInstruction *> stages;
    for (const auto &block : body->blocks)
      for (const auto &op : block.instructions)
        if (!op.tombstone && !stages.emplace(op.id, &op).second)
          return false;
    bool witnessed = false;
    std::size_t terminals = 0, stores = 0;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        bool indirect = false;
        indirectCallees(instruction, [&](MirBodyKind kind, std::size_t id) {
          indirect |= invocationRoutes.contains({kind, id}) ||
                      (kind == MirBodyKind::Function &&
                       independentTargets.contains(id));
        });
        if (indirect)
          return false;
        if (!instruction.functionTarget)
          continue;
        const Key callee{MirBodyKind::Function, *instruction.functionTarget};
        const auto found = signatures.find(callee);
        const bool terminal = independentTargets.contains(callee.second);
        if (!terminal && !invocationRoutes.contains(callee))
          continue;
        if (instruction.kind != MirInstructionKind::Call)
          return false;
        // A pure virtual declaration has no body signature in the proof
        // cache. Its authenticated declaration supplies the input shape.
        if (terminal) {
          const auto *method = program.findFunctionInstance(callee.second);
          if (!method || !method->pureVirtual || !instruction.receiver ||
              instruction.operands.size() != method->parameterTypes.size())
            return false;
        } else if (found == signatures.end() || !found->second ||
                   instruction.receiver.has_value() !=
                       found->second->receiver.has_value())
          return false;
        // Final MIR operands must still be staged at this site in their
        // original roles. Source-level permutation is fine: it produces a
        // new set of correctly ordered argument stages.
        const auto foundSchedule =
            generated.invocationSchedules.find(instruction.id);
        if (foundSchedule == generated.invocationSchedules.end())
          return false;
        const auto &schedule = foundSchedule->second;
        const auto inputCount =
            instruction.operands.size() + instruction.receiver.has_value();
        if (schedule.first > schedule.call ||
            schedule.call >= generated.problem.pointCount ||
            schedule.inputs.size() != inputCount)
          return false;
        if (const auto store = generated.storeSpans.find(instruction.id);
            store != generated.storeSpans.end() &&
            store->second.point != schedule.call)
          return false;
        Point cursor = schedule.first;
        std::size_t observed = 0;
        const auto staged = [&](const MirOperand &arg, MirCallInputRole role,
                                std::size_t index) {
          if (arg.kind != MirOperandKind::Value)
            return false;
          const auto *value = body->findValue(arg.value);
          if (!value)
            return false;
          const auto stage = stages.find(value->definition);
          if (stage == stages.end())
            return false;
          const auto &op = *stage->second;
          // Read the exact producer kind from MIR independently of the
          // generator's decision to create a temporary operand point.
          const bool exclusive =
              op.callInputKind == HirCallInputKind::MutableBorrow ||
              op.callInputKind == HirCallInputKind::MutableTemporaryBorrow;
          Point expected = schedule.call;
          if (role == MirCallInputRole::Argument && inputCount > 1 &&
              exclusive) {
            if (cursor >= schedule.call)
              return false;
            expected = cursor++;
          }
          if (observed >= schedule.inputs.size() ||
              schedule.inputs[observed++] != std::pair{arg.value, expected})
            return false;
          return op.kind == MirInstructionKind::CallInput &&
                 op.callSite == instruction.hirValue &&
                 op.callInputRole == role && op.callInputIndex == index &&
                 op.result == arg.value;
        };
        if (instruction.receiver &&
            !staged(*instruction.receiver, MirCallInputRole::Receiver, 0))
          return false;
        for (std::size_t i = 0; i < instruction.operands.size(); ++i)
          if (!staged(instruction.operands[i], MirCallInputRole::Argument, i))
            return false;
        if (cursor != schedule.call || observed != schedule.inputs.size())
          return false;
        if (terminal) {
          const auto evidence =
              generated.forwardedInvocations.find(instruction.id);
          if (evidence == generated.forwardedInvocations.end() ||
              evidence->second != callee.second)
            return false;
          ++terminals;
          continue;
        }
        const auto call = generated.rankCalls.find(instruction.id);
        if (call == generated.rankCalls.end() ||
            call->second.callee != callee || !call->second.actual ||
            *call->second.actual != call->second.used)
          return false;
        const auto proof = rankProofs.find({callee, call->second.used});
        if (proof == rankProofs.end() || !proof->second)
          return false;
        // Independently replay the proved relation list against the solver
        // input. A sibling with the same pattern cannot witness this call.
        const auto needs = contextualNeeds.find(proof->first);
        if (needs != contextualNeeds.end()) {
          if (!generated.verifiesStore(instruction.id, needs->second))
            return false;
          ++stores;
        }
        witnessed = true;
      }
    if (terminals != generated.forwardedInvocations.size() ||
        stores != generated.stores.size() || !generated.coversStoreOrigins())
      return false;
    if (root)
      return witnessed;
    if (!generated.signature->invocationInputs.empty())
      return terminals != 0;
    return witnessed || !invocationRoutes.contains(key);
  }

  GeneratedBody generateRanked(const Key &key,
                               const RankSignature *context = nullptr) {
    RankCallPlan plan{.verifyDecisions = !independentTargets.empty(),
                      .eligible = &rankEligible,
                      .forwarders =
                          contextualOnly.empty() ? nullptr : &contextualOnly};
    std::set<std::pair<decltype(plan.patterns), decltype(plan.needs)>> seen;
    const auto generate = [&](const RankCallPlan *calls) {
      if (context)
        return generateBodyInContext(hir, program, types, *context,
                                     rankNeeds.at(key), rankNeeds, lending,
                                     sourceBody(key), writesOf(key), calls);
      return generateBody(hir, program, types,
                          {.kind = key.first, .owner = key.second}, rankNeeds,
                          lending, sourceBody(key), writesOf(key), calls);
    };
    while (seen.emplace(plan.patterns, plan.needs).second) {
      GeneratedBody generated = generate(&plan);
      bool changed = false;
      for (const auto &[instruction, request] : generated.rankCalls) {
        if (!request.actual) {
          plan.patterns.insert_or_assign(instruction, std::nullopt);
          changed = true;
        } else if (*request.actual != request.used) {
          plan.patterns.insert_or_assign(instruction, *request.actual);
          changed = true;
        }
      }
      if (changed)
        continue;
      // No borrow verdict is inspected while discovering a pattern. Prove
      // each complete tuple only after the entire body rank graph settles.
      for (const auto &[instruction, request] : generated.rankCalls) {
        const RankKey selected{request.callee, request.used};
        if (!proveRank(selected)) {
          plan.patterns.insert_or_assign(instruction, std::nullopt);
          changed = true;
        } else if (const auto found = contextualNeeds.find(selected);
                   found != contextualNeeds.end()) {
          // Rebuild every use with the proved requirements. A changed
          // pattern cannot inherit a different pattern's obligations.
          if (plan.needs.emplace(selected, found->second).second)
            changed = true;
        }
      }
      if (!changed)
        return generated;
      // A fallback changes reverse writable edges and can change ranks at
      // other calls, so regenerate and revalidate the whole body.
    }
    // No principal pattern was established. Retain the ordinary constraints;
    // a failed provisional shape is never a reason to erase an ordinary error.
    return generate(nullptr);
  }

  bool proveRank(const RankKey &key) {
    if (const auto found = rankProofs.find(key); found != rankProofs.end())
      return found->second;
    if (!rankEligible.contains(key.first) ||
        key.first.first != MirBodyKind::Function ||
        !rankChecking.insert(key).second)
      return false;
    const auto remember = [&](bool proved) {
      rankChecking.erase(key);
      rankProofs.emplace(key, proved);
      return proved;
    };
    const auto *function = program.findFunctionInstance(key.first.second);
    if (!function || function->virtualMethod || function->overrideMethod ||
        function->pureVirtual || function->async ||
        function->definitionKind != MirDefinitionKind::Source ||
        function->linkage != LanguageLinkage::Gti ||
        function->body.blocks.empty() || incomplete.contains(&function->body) ||
        written(key.first))
      return remember(false);
    const auto *owner =
        function->owner ? program.findClassInstance(*function->owner) : nullptr;
    auto context = types.signatureInContext(
        {SchemeOwner::Kind::Function, function->declaration},
        MirBodyKind::Function, function->id, owner ? &owner->type : nullptr,
        function->typeArguments, function->parameterTypes,
        &function->returnType, key.second);
    if (!context)
      return remember(false);
    if (!context->shape.invocationInputs.empty()) {
      const auto &shape = context->shape;
      if (!shape.receiver || independentTargets.empty())
        return remember(false);
      for (const auto &input : shape.invocationInputs)
        if (shape.receiver->regions.at(input.slot) != boundRegion)
          return remember(false);
      context->independentTargets = independentTargets;
    }
    const GeneratedBody generated = generateRanked(key.first, &*context);
    if (!generated.signature || !generated.unsupported.empty() ||
        (!independentTargets.empty() &&
         !completeInvocations(key.first, generated, false)) ||
        !generated.withoutNeeds.empty() || generated.problem.blocks.empty() ||
        (lending.contains(key.first) && !generated.lends))
      return remember(false);
    const Solution solution = solve(generated.problem);
    if (!solution.conflicts.empty() ||
        verifySolution(generated.problem, solution))
      return remember(false);
    if (solution.missing.empty())
      return remember(true);
    // Infer from the premise-free helper proof. Only real, visible argument
    // positions may carry a requirement back to the exact contextual call.
    if (!contextualOnly.contains(key.first))
      return remember(false);
    InferredRelations needs;
    for (const auto &missing : solution.missing)
      inferRequirement(generated, missing, needs);
    const auto visible = [&](std::size_t index) {
      const auto contains = [&](const Typed &typed) {
        const auto layout = types.layout(typed.type);
        if (layout.kinds.size() != typed.regions.size())
          return false;
        for (std::size_t i = 0; i < typed.regions.size(); ++i)
          if (layout.kinds[i] == SlotKind::Value &&
              typed.regions[i] == index + 1)
            return true;
        return false;
      };
      return (context->shape.receiver && contains(*context->shape.receiver)) ||
             std::ranges::any_of(context->shape.parameters, contains);
    };
    for (const auto &[longer, shorter] : needs)
      if (!visible(longer) ||
          (shorter != staticSlotPosition && !visible(shorter)))
        return remember(false);
    const auto proven = closure(generated, needs);
    for (const auto &missing : solution.missing)
      if (!proven.contains({missing.longer, missing.shorter}))
        return remember(false);
    contextualNeeds.emplace(key, std::move(needs));
    return remember(true);
  }

  // A generic body that calls a callable of its type argument with a borrow of
  // its own needs one for any lifetime. Such a body shows by its verdict.
  bool bindCallables(const Key &key, RegionBodyReport &report) {
    const auto signature = signatures.find(key);
    if (report.verdict == RegionVerdict::Accepted ||
        signature == signatures.end() || !signature->second ||
        !signature->second->passesCallables ||
        types.bindsCallables(key.first, key.second))
      return false;
    types.bindCallables(key.first, key.second);
    report.inferred.clear();
    inferred.erase(key);
    keeping.erase(key);
    return true;
  }

  // For each error of a body, the missing relation it is about, if any.
  using Relation = std::pair<Region, Region>;
  std::map<Key, std::vector<std::optional<Relation>>> errorRelations;
  // The same for a suggestion of what to write. Empty where the relation
  // cannot be written in the signature.
  std::map<Key, std::vector<std::optional<SuggestionNeed>>> errorNeeds;
  // Where a body's result comes from.
  struct ResultFacts {
    // The inputs of each slot that the body shows, and `static` without one.
    std::map<std::size_t, std::set<SuggestionEnd>> ends;
    // The slots that the signature gives another lifetime, with their inputs.
    std::vector<SuggestionNeed> sources;
  };
  std::map<Key, ResultFacts> resultFacts;
  // Where slots of results come from, instead of what the signatures say.
  using Results = std::map<Key, std::map<std::size_t, std::set<SuggestionEnd>>>;
  // All that a body with such an error puts into the slots of its result, also
  // where the signature allows it: a new name must not lose that.
  std::map<Key, std::vector<SuggestionNeed>> resultNeeds;
  // The precomputed edit depends on the complete set of missing relations.
  // A surviving error alone cannot justify edits for the discarded ones.
  std::set<Key> uncertainEdits;
  const std::shared_ptr<const WrittenTypes> writtenTypes;
  std::map<Key, std::optional<std::string>> writtenBodies;
  std::map<Key, BodyWrites> writes;
  // Bodies that lack a part of their source.
  std::set<const MirBody *> incomplete;
  std::set<const MirBody *> initializing;

  std::set<Key> uncovered;
  // Empty source definitions are valid. An omitted concrete method is a
  // different case: neither its declaration nor a package storage summary
  // proves the override's lifetime obligations. Keep the exact root instance
  // and walk the dynamic owner's bases for calls through intermediate methods.
  std::set<Key> uncoveredDispatch() const {
    std::set<Key> missing;
    const auto omit = [&](HirFunctionInstanceId id) {
      missing.emplace(MirBodyKind::Function, id);
    };
    const auto available = [&](HirFunctionInstanceId id) {
      const auto *method = program.findFunctionInstance(id);
      const auto *source = hir.findFunctionInstance(id);
      return method && source && method->id == id && source->id == id &&
             !source->bodyOmitted && method->owner == source->owner &&
             method->declaration == source->declaration &&
             method->pureVirtual == source->pureVirtual &&
             method->virtualRoots == source->virtualRoots &&
             (method->pureVirtual ||
              (method->definitionKind == MirDefinitionKind::Source &&
               !method->body.blocks.empty() &&
               !incomplete.contains(&method->body)));
    };
    const auto members = mir_detail::indexVirtualMembers(program);
    std::unordered_map<HirClassInstanceId, const HirClassInstance *> sources;
    std::unordered_map<HirClassInstanceId, std::vector<HirFunctionInstanceId>>
        declared;
    for (const auto &method : hir.functionInstances())
      if (method.virtualMethod || method.overrideMethod) {
        if (method.owner)
          declared[*method.owner].push_back(method.id);
        if (!available(method.id))
          omit(method.id);
      }
    for (const auto &source : hir.classInstances())
      if (!source.virtualDispatch.empty() || !source.bases.empty() ||
          declared.contains(source.id))
        sources.emplace(source.id, &source);

    // On inconsistent inspection input neither hierarchy alone suffices.
    // For a broken inventory even the missing root may be unknown.
    const auto doubt = [&](HirClassInstanceId owner,
                           std::optional<HirFunctionInstanceId> root) {
      std::set<HirClassInstanceId> seen;
      std::vector<HirClassInstanceId> pending{owner};
      const auto visit = [&](const auto &base) {
        for (const auto &selection : base.virtualDispatch)
          if (!root || selection.root == *root) {
            omit(selection.root);
            omit(selection.target);
          }
        for (const auto &parent : base.bases)
          pending.push_back(parent.instance);
      };
      while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (!seen.insert(id).second)
          continue;
        if (!root) {
          if (const auto it = members.find(id); it != members.end())
            for (const auto *method : it->second)
              omit(method->id);
          if (const auto it = declared.find(id); it != declared.end())
            for (const auto method : it->second)
              omit(method);
        }
        if (const auto *base = program.findClassInstance(id))
          visit(*base);
        if (const auto it = sources.find(id); it != sources.end())
          visit(*it->second);
      }
    };
    for (const auto &owner : program.classInstances()) {
      const auto it = sources.find(owner.id);
      if (it == sources.end() && owner.virtualDispatch.empty() &&
          owner.bases.empty() && !members.contains(owner.id))
        continue;
      MirVerificationResult checked;
      mir_detail::verifyDispatch(program, members, owner, checked);
      if (it == sources.end() || !checked.errors.empty() ||
          owner.bases != it->second->bases ||
          owner.virtualDispatch != it->second->virtualDispatch) {
        doubt(owner.id, std::nullopt);
        continue;
      }
      for (const auto &row : owner.virtualDispatch)
        if (!available(row.root) || !available(row.target))
          doubt(owner.id, row.root);
    }
    for (const auto &[id, source] : sources)
      if (!program.findClassInstance(id))
        doubt(id, std::nullopt);
    return missing;
  }

  // A signature leaves relations between its unwritten lifetimes to its body.
  // Those of an unsupported body are not known, so a caller without errors is
  // not accepted. One with errors stays rejected if one of them stands whatever
  // the callee needs. Callers of a signature that leaves nothing open
  // (`relating`) keep their verdict.
  void doubtCallers() {
    // A call through a base may run any override of the method.
    std::map<FunctionId, std::vector<Key>> dispatchedFrom;
    for (const MirFunctionInstance &function : program.functionInstances())
      for (const FunctionId root : function.virtualRoots)
        dispatchedFrom[root].emplace_back(MirBodyKind::Function, function.id);
    std::vector<Key> doubted;
    for (const auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Unsupported)
        doubted.push_back(key);
    std::set<Key> seen(doubted.begin(), doubted.end());
    while (!doubted.empty()) {
      const Key key = doubted.back();
      doubted.pop_back();
      if (!relating.contains(key))
        continue;
      std::set<Key> called{key};
      if (key.first == MirBodyKind::Function)
        for (const FunctionId root :
             program.findFunctionInstance(key.second)->virtualRoots)
          called.insert(dispatchedFrom[root].begin(),
                        dispatchedFrom[root].end());
      for (const Key &target : called)
        for (const Key &caller : callers[target]) {
          RegionBodyReport &report = reports.at(caller);
          if (report.verdict == RegionVerdict::Accepted) {
            report.verdict = RegionVerdict::Unsupported;
            ++report.unsupported["a call of a body that is not covered"];
          }
          if (seen.insert(caller).second)
            doubted.push_back(caller);
        }
    }
    InferredTable needs = inferred;
    for (const Key &key : seen)
      if (const auto signature = signatures.find(key);
          signature != signatures.end() && signature->second &&
          relating.contains(key) && publishes(key))
        needs.insert_or_assign(key, signature->second->everyNeed());
    for (const Key &key : seen)
      if (reports.at(key).verdict == RegionVerdict::Rejected)
        keepCertainErrors(key, needs);
  }

  void keepCertainErrors(const Key &key, const InferredTable &needs) {
    RegionBodyReport &report = reports.at(key);
    const auto known = errorRelations.find(key);
    if (known == errorRelations.end() ||
        std::ranges::none_of(
            known->second, [](const auto &about) { return about.has_value(); }))
      return;
    const std::set<Relation> provable = mostProvable(key, needs);
    std::vector<RegionCheckError> certain;
    std::vector<std::optional<Relation>> certainRelations;
    for (std::size_t i = 0; i < report.errors.size(); ++i) {
      const std::optional<Relation> relation =
          i < known->second.size() ? known->second[i] : std::nullopt;
      if (!relation || !provable.contains(*relation)) {
        certain.push_back(std::move(report.errors[i]));
        certainRelations.push_back(relation);
      }
    }
    if (certain.size() != report.errors.size())
      uncertainEdits.insert(key);
    report.errors = std::move(certain);
    known->second = std::move(certainRelations);
    if (!report.errors.empty())
      return;
    report.verdict = RegionVerdict::Unsupported;
    ++report.unsupported["a call of a body that is not covered"];
  }

  // An override's signature is judged whatever its body does.
  void checkOverrides(std::vector<Key> &listed,
                      const std::set<Key> *only = nullptr) {
    for (const MirFunctionInstance &function : program.functionInstances()) {
      if (function.virtualRoots.empty() ||
          (only && !only->contains({MirBodyKind::Function, function.id})))
        continue;
      const auto start = Clock::now();
      OverrideResult found = compareOverride(program, types, function);
      const double time = since(start);
      const Key key{MirBodyKind::Function, function.id};
      auto known = reports.find(key);
      if (known == reports.end()) {
        if ((found.missing.empty() && found.unsupported.empty() &&
             !found.verification) ||
            function.definitionKind != MirDefinitionKind::Source)
          continue;
        known = reports.emplace(key, RegionBodyReport{}).first;
        known->second.address = {.kind = key.first, .owner = key.second};
        known->second.name = describe(key);
        listed.push_back(key);
      }
      RegionBodyReport &report = known->second;
      report.solveMicroseconds += time;
      for (std::string &reason : found.unsupported)
        ++report.unsupported[std::move(reason)];
      if (found.verification)
        report.verification = std::move(found.verification);
      if (!report.unsupported.empty() || report.verification) {
        report.verdict = RegionVerdict::Unsupported;
        // Those of the body can come from what stands in for a part of it.
        report.errors.clear();
        errorRelations.erase(key);
      }
      for (const OverrideResult::Missing &missing : found.missing) {
        report.verdict = RegionVerdict::Rejected;
        report.errors.push_back(
            {.kind = missing.shorter == "static" ? "not-static"
                                                 : "relation-missing",
             .message = "the override needs " + missing.longer +
                        " to outlive " + missing.shorter +
                        ", and the method it overrides does not say so",
             .source = declarationOf(key),
             .borrow = declarationOf({MirBodyKind::Function, missing.method})});
      }
    }
  }

  // What a constant runs and the program does not have. No body may be left
  // out in silence, so each counts as one that could not be checked.
  void countMissingConstants(RegionCheckReport &result) const {
    const HirConstantInstances *const constants = schemes.constantInstances();
    if (!constants)
      return;
    for (const auto &one : constants->missingFrom(hir)) {
      RegionBodyReport body;
      body.address.kind = MirBodyKind::Function;
      body.name =
          "constant " + std::visit(
                            [](const auto *source) {
                              return source->name().lexeme + ':' +
                                     std::to_string(source->name().line);
                            },
                            one.source);
      body.verdict = RegionVerdict::Unsupported;
      body.unsupported["a body that only a constant runs, without MIR"] = 1;
      result.bodies.push_back(std::move(body));
      ++result.programBodies;
    }
  }

  void nameUninstantiated(RegionCheckReport &result) const {
    std::unordered_set<const void *> made;
    for (const HirFunctionInstance &one : hir.functionInstances())
      made.insert(one.source);
    for (const HirConstructorInstance &one : hir.constructorInstances())
      made.insert(one.source);
    for (const HirDestructorInstance &one : hir.destructorInstances())
      made.insert(one.source);
    for (const GenericBody &body : schemes.genericBodies())
      if (std::ranges::none_of(body.sources, [&](const void *source) {
            return source && made.contains(source);
          }))
        result.uninstantiated.push_back(
            body.name + " (" + std::string(body.place->source.text()) + ":" +
            std::to_string(body.place->line) + ")");
    std::ranges::sort(result.uninstantiated);
  }

  // From the program's own tables, so that a body the loop above misses shows.
  void countBodies(RegionCheckReport &result) const {
    const auto count = [&](const MirBody &body, const char *skipped = nullptr) {
      ++result.programBodies;
      if (skipped)
        ++result.skipped[skipped];
      else if (!incomplete.contains(&body) && !initializes(body) &&
               body.instructionCount() == 0 &&
               std::none_of(body.blocks.begin(), body.blocks.end(),
                            [](const MirBlock &block) {
                              return block.terminator.value.has_value();
                            }))
        ++result.skipped["empty"];
    };
    const auto defined = [&](const auto &instance, bool omitted) {
      if (omitted)
        count(instance.body, "omitted");
      else if (instance.definitionKind == MirDefinitionKind::Source)
        count(instance.body);
    };
    count(program.module());
    for (const auto &storage : program.threadLocalStorage())
      count(storage.initializer);
    for (const MirClassInstance &instance : program.classInstances()) {
      count(instance.fieldInitializers);
      count(instance.staticFieldInitializers);
    }
    for (const MirFunctionInstance &instance : program.functionInstances()) {
      const auto *source = hir.findFunctionInstance(instance.id);
      defined(instance, source && source->bodyOmitted);
    }
    for (const MirConstructorInstance &instance :
         program.constructorInstances()) {
      const auto *source = hir.findConstructorInstance(instance.id);
      defined(instance, source && source->bodyOmitted);
    }
    for (const MirDestructorInstance &instance :
         program.destructorInstances()) {
      const auto *source = hir.findDestructorInstance(instance.id);
      defined(instance, source && source->bodyOmitted);
    }
    for (const MirLambdaInstance &instance : program.lambdaInstances())
      count(instance.body);
    if (const MirBody *startup = program.hostedStartup())
      count(*startup, "startup");
  }

  // Constructors whose record asks for something, even if MIR has no
  // instruction for it.
  bool initializes(const MirBody &body) const {
    return initializing.contains(&body);
  }
  std::set<const MirBody *> findInitializing() const {
    std::set<const MirBody *> found;
    for (const MirConstructorInstance &constructor :
         program.constructorInstances()) {
      const auto *source = hir.findConstructorInstance(constructor.id);
      if (constructor.definitionKind == MirDefinitionKind::Source &&
          !(source && source->bodyOmitted) &&
          std::any_of(constructor.initializers.begin(),
                      constructor.initializers.end(), needsInstruction))
        found.insert(&constructor.body);
    }
    return found;
  }

  // A declaration and an empty function have nothing to check, and the
  // compiler's own call of `main` borrows nothing.
  bool hasBody(const MirBody &body) const {
    return incomplete.contains(&body) || initializes(body) ||
           std::any_of(body.blocks.begin(), body.blocks.end(),
                       [](const MirBlock &block) {
                         return !block.instructions.empty() ||
                                block.terminator.value.has_value();
                       });
  }

  // Edges that cannot carry a direct ranked function-call witness.
  template <class Visit>
  void indirectCallees(const MirInstruction &instruction, Visit visit) const {
    if (instruction.constructorTarget)
      visit(MirBodyKind::Constructor, *instruction.constructorTarget);
    // What a function needs also counts where it becomes a callable.
    if (instruction.functionPointerFunctionTarget)
      visit(MirBodyKind::Function, *instruction.functionPointerFunctionTarget);
    if (instruction.functionPointerLambdaTarget)
      visit(MirBodyKind::Lambda, *instruction.functionPointerLambdaTarget);
    if (instruction.nativeCallbackAdapter)
      if (const auto *adapter = program.findNativeCallbackAdapter(
              *instruction.nativeCallbackAdapter))
        visit(MirBodyKind::Function, adapter->target);
    // Making a closure does not run it.
    if (instruction.lambdaTarget &&
        instruction.kind == MirInstructionKind::Call)
      visit(MirBodyKind::Lambda, *instruction.lambdaTarget);
  }

  std::vector<Key> calleesFirst() {
    std::vector<Key> all;
    for (const MirBodyAddress &address : enumerateMirBodyAddresses(program)) {
      const MirBody *body = findMirBody(program, address);
      if (!body || !hasBody(*body) ||
          address.kind == MirBodyKind::HostedStartup)
        continue;
      const Key key{address.kind, address.owner};
      all.push_back(key);
      std::vector<Key> &list = callees[key];
      for (const MirBlock &block : body->blocks)
        for (const MirInstruction &instruction : block.instructions) {
          if (instruction.tombstone)
            continue;
          if (instruction.functionTarget)
            list.emplace_back(MirBodyKind::Function,
                              *instruction.functionTarget);
          indirectCallees(instruction, [&](MirBodyKind kind, std::size_t id) {
            list.emplace_back(kind, id);
          });
          if (instruction.lambdaTarget &&
              instruction.kind != MirInstructionKind::Call)
            makers[*instruction.lambdaTarget].push_back(key);
        }
      std::sort(list.begin(), list.end());
      list.erase(std::unique(list.begin(), list.end()), list.end());
      for (const Key &callee : list)
        callers[callee].push_back(key);
    }
    std::vector<Key> order;
    std::set<Key> seen;
    for (const Key &root : all) {
      if (!seen.insert(root).second)
        continue;
      std::vector<std::pair<Key, std::size_t>> stack{{root, 0}};
      while (!stack.empty()) {
        auto &[key, next] = stack.back();
        const std::vector<Key> &list = callees[key];
        if (next == list.size()) {
          order.push_back(key);
          stack.pop_back();
          continue;
        }
        const Key callee = list[next++];
        if (callees.contains(callee) && seen.insert(callee).second)
          stack.emplace_back(callee, 0);
      }
    }
    return order;
  }

  // Whether callers read the body's inferred relations.
  bool publishes(const Key &key) const {
    if (key.first == MirBodyKind::Constructor ||
        key.first == MirBodyKind::Lambda)
      return true;
    if (key.first != MirBodyKind::Function)
      return false;
    const MirFunctionInstance *function =
        program.findFunctionInstance(key.second);
    return function && !function->virtualMethod && !function->pureVirtual &&
           !function->overrideMethod &&
           function->linkage == LanguageLinkage::Gti;
  }

  bool dispatched(const Key &key) const {
    if (key.first != MirBodyKind::Function)
      return false;
    const MirFunctionInstance *function =
        program.findFunctionInstance(key.second);
    return function && (function->virtualMethod || function->overrideMethod);
  }

  // Whether a caller lifetime arrived inside a type argument.
  static bool isArgument(const GeneratedBody &generated, Region region) {
    const auto found = generated.positionOf.find(region);
    return found != generated.positionOf.end() &&
           found->second >= generated.signature->names.size();
  }

  std::string describe(const Key &key) const {
    const auto numbered = [&](const char *kind) {
      return std::string(kind) + " " + std::to_string(key.second);
    };
    const auto className = [&](HirClassInstanceId id) -> std::string {
      for (const HirClassInstance &instance : hir.classInstances())
        if (instance.id == id && instance.source)
          return std::string(instance.source->name().lexeme);
      return "class";
    };
    switch (key.first) {
    case MirBodyKind::Function: {
      const HirFunctionInstance *function =
          hir.findFunctionInstance(key.second);
      if (function && function->source)
        return (function->owner ? className(*function->owner) + "::" : "") +
               std::string(function->source->name().lexeme);
      return numbered("function");
    }
    case MirBodyKind::Constructor: {
      const HirConstructorInstance *constructor =
          hir.findConstructorInstance(key.second);
      return constructor ? className(constructor->owner) + "::constructor"
                         : numbered("constructor");
    }
    case MirBodyKind::Destructor: {
      const HirDestructorInstance *destructor =
          hir.findDestructorInstance(key.second);
      return destructor ? className(destructor->owner) + "::destructor"
                        : numbered("destructor");
    }
    case MirBodyKind::Module:
      return "module";
    case MirBodyKind::FieldInitializers:
      return className(key.second) + "::fields";
    case MirBodyKind::StaticFieldInitializers:
      return className(key.second) + "::static fields";
    case MirBodyKind::Lambda:
      return numbered("closure");
    case MirBodyKind::HostedStartup:
      return "startup";
    case MirBodyKind::ThreadLocalInitializer:
      return numbered("thread-local initializer");
    }
    return "body";
  }

  // Where an instruction is written. Compiler-made ones have no place of their
  // own; `near` then takes that of the closest one after it in its block,
  // which is the operation its value is for, or of the closest one before it.
  std::optional<SourceSpan> sourceOf(const Key &key, MirInstructionId id,
                                     bool near = false) const {
    const MirBody &body = *findMirBody(
        program, MirBodyAddress{.kind = key.first, .owner = key.second});
    const HirBody *const source = writtenBody(key);
    if (!source || id == 0)
      return std::nullopt;
    const auto written =
        [&](const MirInstruction &one) -> std::optional<SourceSpan> {
      const auto of = [&](const auto &rows, std::size_t wanted,
                          const auto &place) -> std::optional<SourceSpan> {
        const auto row = std::ranges::find_if(
            rows, [&](const auto &one) { return one.id == wanted; });
        if (wanted == 0 || row == rows.end() || !row->source)
          return std::nullopt;
        const std::optional<SourceSpan> found = place(*row->source);
        return found && !found->source.empty() ? found : std::nullopt;
      };
      if (auto value =
              of(source->values, one.hirValue, [](const Expr &expression) {
                const auto &origin = expression.writtenOrigin();
                return origin ? std::optional(*origin) : std::nullopt;
              }))
        return value;
      return of(source->statements, one.hirStatement,
                [](const Stmt &statement) -> std::optional<SourceSpan> {
                  // Somewhere in a block is no place.
                  if (statement.stmtKind() == StmtKind::BlockStmt)
                    return std::nullopt;
                  return statement.extent();
                });
    };
    for (const MirBlock &block : body.blocks)
      for (std::size_t i = 0; i < block.instructions.size(); ++i) {
        if (block.instructions[i].id != id)
          continue;
        if (auto own = written(block.instructions[i]); own || !near)
          return own;
        for (std::size_t j = i + 1; j < block.instructions.size(); ++j)
          if (auto after = written(block.instructions[j]))
            return after;
        for (std::size_t j = i; j-- > 0;)
          if (auto before = written(block.instructions[j]))
            return before;
        return sourceBeside(body, block.id, written);
      }
    return std::nullopt;
  }

  // The closest written place after a block, and else before it. A call that
  // can fail ends its block, so what its result is for is in the next one.
  template <class Written>
  std::optional<SourceSpan> sourceBeside(const MirBody &body, MirBlockId start,
                                         const Written &written) const {
    for (const bool forward : {true, false}) {
      std::vector<MirBlockId> work{start};
      std::set<MirBlockId> met{start};
      for (std::size_t next = 0; next < work.size(); ++next) {
        const MirBlock *block = body.findBlock(work[next]);
        if (block && next != 0) {
          std::optional<SourceSpan> found;
          for (const MirInstruction &one : block->instructions) {
            if (found && forward)
              break;
            if (auto here = written(one))
              found = std::move(here);
          }
          if (found)
            return found;
        }
        if (block && forward) {
          for (const MirBlockId after : successors(block->terminator))
            if (after != 0 && met.insert(after).second)
              work.push_back(after);
          continue;
        }
        for (const MirBlock &other : body.blocks) {
          const auto targets = successors(other.terminator);
          if (std::find(targets.begin(), targets.end(), work[next]) !=
                  targets.end() &&
              met.insert(other.id).second)
            work.push_back(other.id);
        }
      }
    }
    return std::nullopt;
  }

  std::vector<std::string> explain(const GeneratedBody &generated,
                                   const std::vector<FlowIndex> &path) const {
    std::vector<std::string> steps;
    for (const FlowIndex index : path) {
      const FlowOrigin &origin = generated.flows[index];
      std::string step(origin.what);
      step += " (i" + std::to_string(origin.instruction) + ")";
      if (steps.empty() || steps.back() != step)
        steps.push_back(std::move(step));
    }
    return steps;
  }

  void check(const Key &key, RegionBodyReport &report, bool ranked = false) {
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    const MirBody &body = *findMirBody(program, address);
    if (report.rounds++ == 0) {
      report.address = address;
      report.name = describe(key);
      report.instructions = body.instructionCount();
    }
    report.errors.clear();
    uncertainEdits.erase(key);

    auto start = Clock::now();
    const GeneratedBody generated =
        ranked ? generateRanked(key)
               : generateBody(hir, program, types, address, inferred, lending,
                              sourceBody(key), writesOf(key));
    report.generateMicroseconds += since(start);
    if (ranked && !independentTargets.empty())
      witnessedCaller = completeInvocations(key, generated, true);
    if (ranked && !generated.rankCalls.empty())
      rankDependent.insert(key);
    const Problem &problem = generated.problem;
    if (digests)
      report.constraints = digest(problem);
    report.points = problem.pointCount;
    report.regions = problem.regions.size();
    report.flows = problem.flows.size();
    report.loans = problem.loans.size();
    report.accesses = problem.accesses.size();
    report.unsupported = generated.unsupported;
    if (!uncovered.empty() &&
        std::ranges::any_of(callees.at(key), [&](const Key &callee) {
          return uncovered.contains(callee);
        }))
      ++report
            .unsupported["virtual dispatch without a verified implementation"];
    if (key.first == MirBodyKind::Function ||
        key.first == MirBodyKind::Constructor ||
        key.first == MirBodyKind::Lambda) {
      const SignatureShape *signature = generated.signature;
      signatures[key] = signature;
      if (!signature || signature->mayBeDoubted())
        relating.insert(key);
    }
    // What a callee needs is only found if a change of it brings this body
    // back.
    for (const Key &callee : generated.withoutNeeds)
      if (callees.contains(callee) &&
          !std::ranges::binary_search(callees[key], callee))
        ++report.unsupported["a call of a body that was not expected"];
    if (problem.blocks.empty())
      ++report.unsupported["a body without code to follow"];

    start = Clock::now();
    Solution solution = solve(problem);
    report.solveMicroseconds += since(start);
    report.nodeVisits += solution.nodeVisits;
    start = Clock::now();
    report.verification = verifySolution(problem, solution);
    report.verifyMicroseconds += since(start);

    for (const Conflict &conflict : solution.conflicts) {
      const FlowOrigin &access = generated.accesses[conflict.access];
      const auto thread = generated.threadLocals.find(conflict.loan);
      report.errors.push_back(
          {.message = (thread == generated.threadLocals.end()
                           ? std::string(access.what)
                           : "the end of the thread that '" + thread->second +
                                 "' belongs to") +
                      " (i" + std::to_string(access.instruction) +
                      ") conflicts with a borrow made at i" +
                      std::to_string(generated.loans[conflict.loan]),
           .instruction = access.instruction,
           .source = sourceOf(key, access.instruction),
           .path = explain(generated, conflict.path)});
      RegionCheckError &error = report.errors.back();
      // A compiler-made operand is written where its operation is; what a
      // scope's end destroys has no place, so the borrow stands for it.
      const AccessKind kind = problem.accesses[conflict.access].kind;
      if (!error.source && kind != AccessKind::End &&
          kind != AccessKind::EndBody && access.what != "a destructor")
        error.source = sourceOf(key, access.instruction, true);
      error.kind = kindOf(generated, conflict);
      error.borrow = sourceOf(key, generated.loans[conflict.loan], true);
      if (!error.borrow)
        error.borrow = declarationOf(key);
      if (!error.source)
        error.source = error.borrow;
    }
    // LC-5: by hand, such an element borrows the cursor after all.
    const bool excused =
        generated.excused &&
        std::erase_if(solution.missing, [&](const MissingRelation &missing) {
          return std::pair{missing.longer, missing.shorter} ==
                 *generated.excused;
        }) != 0;
    // Conflicts stand whatever a callee without its body needs.
    std::vector<RegionCheckError> certain = report.errors;
    std::vector<std::optional<Relation>> about(report.errors.size());
    std::vector<std::optional<Relation>> certainAbout = about;
    if (!ranked)
      for (const MissingRelation &missing : solution.missing)
        infer(key, generated, missing, report);
    // What the callers provide can also prove what only `return` needs, such
    // as a parameter kept in the receiver and returned with it.
    std::set<Relation> proven;
    if (!report.inferred.empty())
      proven = closure(generated, report.inferred);
    // What the callers might also provide if the callees without a body need
    // all they could.
    const bool lacksCallee =
        report.unsupported.size() == 1 &&
        report.unsupported.contains(std::string(missingCalleeBody));
    std::set<Relation> provable;
    if (lacksCallee && !solution.missing.empty())
      provable = mostProvable(key, inferred);
    for (const MissingRelation &missing : solution.missing)
      if (!proven.contains({missing.longer, missing.shorter})) {
        // A virtual method has no callers to ask. What its type arguments
        // owe each other, as in an erased callable, belongs to the call
        // through the interface, which is not covered yet.
        if (dispatched(key) && isArgument(generated, missing.longer) &&
            (missing.shorter == staticRegion ||
             isArgument(generated, missing.shorter)))
          ++report.unsupported["a virtual method that relates the lifetimes of "
                               "its type arguments"];
        else {
          const Relation relation{missing.longer, missing.shorter};
          relationError(key, generated, missing, report);
          about.emplace_back(relation);
          if (!provable.contains(relation)) {
            certain.push_back(report.errors.back());
            certainAbout.emplace_back(relation);
          }
        }
      }
    if (lacksCallee && report.unsupported.size() == 1 && !certain.empty() &&
        !report.verification) {
      report.unsupported.clear();
      report.inferred.clear();
      // Reconstructing a result slot below also inspects the original body.
      if (certain.size() != report.errors.size())
        uncertainEdits.insert(key);
      report.errors = std::move(certain);
      about = std::move(certainAbout);
    }
    needsOf(key, generated, about);
    errorRelations[key] = std::move(about);
    // What stands in for an unsupported part says nothing about callers.
    if (!report.unsupported.empty())
      report.inferred.clear();

    // A body with an unsupported part is not judged: its errors can come from
    // what stands in for that part.
    report.verdict = !report.unsupported.empty() || report.verification
                         ? RegionVerdict::Unsupported
                     : report.errors.empty() ? RegionVerdict::Accepted
                                             : RegionVerdict::Rejected;
    // An error in what is left of the body stands. Without one, nothing is
    // known about the part that is missing. A written lifetime only adds to
    // what must hold, so the same goes for it.
    std::optional<std::string> missing = written(key);
    if (incomplete.contains(&body))
      missing = notLoweredCompletely;
    if (missing && report.verdict != RegionVerdict::Rejected) {
      ++report.unsupported[*missing];
      report.verdict = RegionVerdict::Unsupported;
      report.inferred.clear();
    }
    if (!ranked) {
      if (!generated.lends || excused ||
          report.verdict != RegionVerdict::Accepted)
        keeping.insert(key);
      if (keeping.contains(key))
        lending.erase(key);
      else
        lending.insert(key);
    }
  }

  bool consumes(const Key &key) const {
    const auto *function = key.first == MirBodyKind::Function
                               ? hir.findFunctionInstance(key.second)
                               : nullptr;
    return function && function->source &&
           function->source->receiverMutability() ==
               ReceiverMutability::Consuming;
  }

  void needsOf(const Key &key, const GeneratedBody &generated,
               const std::vector<std::optional<Relation>> &about) {
    auto &needs = errorNeeds[key];
    needs.clear();
    auto &whole = resultNeeds[key];
    whole.clear();
    // The slots of a type argument have no place in the written signature.
    if (!generated.signature || generated.signature->names.size() !=
                                    generated.signature->unwritten.size())
      return;
    const auto end = [&](Region region) -> std::optional<SuggestionEnd> {
      using Kind = SuggestionEnd::Kind;
      if (region == staticRegion)
        return SuggestionEnd{Kind::Static};
      if (const auto slot = generated.resultSlots.find(region);
          slot != generated.resultSlots.end())
        return SuggestionEnd{Kind::Result, slot->second};
      if (const auto position = generated.positionOf.find(region);
          position != generated.positionOf.end())
        return SuggestionEnd{Kind::Position, position->second};
      if (consumes(key))
        return SuggestionEnd{Kind::Consumed};
      return std::nullopt;
    };
    for (const std::optional<Relation> &relation : about) {
      needs.emplace_back();
      if (!relation)
        continue;
      const auto longer = end(relation->first);
      const auto shorter = end(relation->second);
      if (longer && shorter)
        needs.back() = {*longer, *shorter};
    }
    // The slot of the result that a need is about.
    const auto slotOf =
        [](const SuggestionNeed &need) -> std::optional<std::size_t> {
      for (const SuggestionEnd &one : {need.longer, need.shorter})
        if (one.kind == SuggestionEnd::Kind::Result)
          return one.index;
      return std::nullopt;
    };
    std::set<std::size_t> renamed;
    for (const auto &need : needs)
      if (const auto slot = need ? slotOf(*need) : std::nullopt)
        renamed.insert(*slot);
    if (renamed.empty())
      return;
    Problem unwritten = generated.problem;
    std::erase_if(unwritten.known, [&](const Relation &known) {
      return generated.resultSlots.contains(known.first) ||
             generated.resultSlots.contains(known.second);
    });
    const std::vector<MissingRelation> held = solve(unwritten).missing;
    const std::set<Relation> known = closure(generated, {});
    for (const MissingRelation &missing : held) {
      const auto longer = end(missing.longer);
      const auto shorter = end(missing.shorter);
      if (!longer || !shorter || longer->kind == shorter->kind)
        continue;
      const SuggestionNeed need{*longer, *shorter};
      const auto slot = slotOf(need);
      // What outlives another lifetime in the slot needs no name there.
      const bool implied =
          std::ranges::any_of(held, [&](const MissingRelation &other) {
            return other.shorter == missing.shorter &&
                   known.contains({missing.longer, other.longer}) &&
                   !known.contains({other.longer, missing.longer});
          });
      if (slot && renamed.contains(*slot) && !implied)
        whole.push_back(need);
    }
  }

  // For an error in a caller. Only a rejected program needs them.
  const ResultFacts &factsOf(const Key &key) {
    using End = SuggestionEnd::Kind;
    const auto [entry, added] = resultFacts.try_emplace(key);
    ResultFacts &facts = entry->second;
    const MirBody *body =
        findMirBody(program, {.kind = key.first, .owner = key.second});
    if (!added || dispatched(key) || !body || !hasBody(*body))
      return facts;
    const GeneratedBody generated = generateBody(
        hir, program, types, {.kind = key.first, .owner = key.second}, inferred,
        lending, sourceBody(key), writesOf(key));
    const SignatureShape *signature = generated.signature;
    if (!signature || !signature->result ||
        signature->names.size() != signature->unwritten.size())
      return facts;
    std::unordered_map<Region, std::vector<Region>> longer;
    std::set<Region> kept;
    for (const Flow &flow : generated.problem.flows) {
      longer[flow.shorter].push_back(flow.longer);
      kept.insert(flow.longer);
    }
    for (const auto &[copy, slot] : generated.resultSlots) {
      std::set<SuggestionEnd> ends;
      std::vector<Region> pending{copy};
      std::set<Region> seen{copy};
      bool known = !kept.contains(copy);
      while (!pending.empty()) {
        const Region next = pending.back();
        pending.pop_back();
        for (const Region from : longer[next]) {
          if (!seen.insert(from).second)
            continue;
          const auto position = generated.positionOf.find(from);
          if (position != generated.positionOf.end())
            ends.insert({End::Position, position->second});
          else if (from != staticRegion &&
                   generated.problem.regions[from].universal)
            known = false;
          else if (from != staticRegion)
            pending.push_back(from);
        }
      }
      if (!known)
        continue;
      if (ends.empty())
        ends.insert({End::Static});
      facts.ends.emplace(slot, ends);
      const auto promised =
          generated.positionOf.find(signature->result->regions[slot]);
      if (promised == generated.positionOf.end() ||
          ends.contains({End::Position, promised->second}))
        continue;
      for (const SuggestionEnd &from : ends)
        facts.sources.push_back({from, {End::Result, slot}});
    }
    return facts;
  }

  Results resultsOf(const std::set<Key> &callees) {
    Results results;
    for (const Key &callee : callees) {
      const ResultFacts &facts = factsOf(callee);
      for (const SuggestionNeed &need : facts.sources)
        results[callee].emplace(need.shorter.index,
                                facts.ends.at(need.shorter.index));
    }
    return results;
  }

  // The problem of a body as it is when what it calls has these results.
  static Problem corrected(const MirBody &body, const GeneratedBody &generated,
                           const Results &results) {
    Problem problem = generated.problem;
    std::vector<Flow> flows;
    for (std::size_t i = 0; i < problem.flows.size(); ++i) {
      const Flow flow = problem.flows[i];
      const FlowOrigin &origin = generated.flows[i];
      const auto callee = calledAt(body, origin.instruction);
      const auto input = [&] {
        const auto found = generated.callPositions.find(flow.longer);
        return found != generated.callPositions.end()
                   ? found
                   : generated.callPositions.find(flow.shorter);
      }();
      const bool gives =
          input != generated.callPositions.end() && input->first == flow.longer;
      const auto slot = generated.receivedSlots.find(
          {origin.instruction, gives ? flow.shorter : flow.longer});
      if (origin.what != "the result of a call" || !callee ||
          !results.contains(*callee) ||
          input == generated.callPositions.end() ||
          slot == generated.receivedSlots.end()) {
        flows.push_back(flow);
        continue;
      }
      const auto &slots = results.at(*callee);
      const auto ends = slots.find(slot->second);
      if (ends == slots.end()) {
        flows.push_back(flow);
        continue;
      }
      // One call's lifetimes are numbered one after the other.
      const Region first = input->first - static_cast<Region>(input->second);
      for (const SuggestionEnd &end : ends->second) {
        const Region from = end.kind == SuggestionEnd::Kind::Position
                                ? first + static_cast<Region>(end.index)
                                : staticRegion;
        flows.push_back(gives ? Flow{flow.at, from, flow.shorter}
                              : Flow{flow.at, flow.longer, from});
      }
    }
    problem.flows = std::move(flows);
    return problem;
  }

  static std::optional<Key> calledAt(const MirBody &body,
                                     MirInstructionId instruction) {
    for (const auto &block : body.blocks)
      for (const MirInstruction &one : block.instructions)
        if (one.id == instruction && one.functionTarget)
          return Key{MirBodyKind::Function, *one.functionTarget};
    return std::nullopt;
  }

  // Where something was borrowed, as a line and a place, and the operation that
  // conflicts with it. The report shows such a pair as one error.
  using WrongPairs = std::set<std::tuple<int, std::size_t, MirInstructionId>>;

  WrongPairs wrongPairs(const Key &key, const GeneratedBody &generated,
                        const Solution &solution) const {
    WrongPairs wrong;
    for (const Conflict &conflict : solution.conflicts) {
      const MirInstructionId loan = generated.loans[conflict.loan];
      const auto from = sourceOf(key, loan, true);
      wrong.emplace(from ? from->line : 0, from ? from->start : loan,
                    generated.accesses[conflict.access].instruction);
    }
    return wrong;
  }

  // The functions without whose promise the body would have fewer errors, or
  // ask less of its callers.
  std::vector<Key> blamed(const Key &key, std::set<Key> &seen) {
    if (!seen.insert(key).second)
      return {};
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    const MirBody &body = *findMirBody(program, address);
    const GeneratedBody generated =
        generateBody(hir, program, types, address, inferred, lending,
                     sourceBody(key), writesOf(key));
    const Solution solution = solve(generated.problem);
    std::set<Key> callees, stores;
    const auto follow = [&](const std::vector<FlowIndex> &path) {
      for (const FlowIndex index : path) {
        const FlowOrigin &origin = generated.flows[index];
        const bool result = origin.what == "the result of a call";
        if (!result && origin.what != "a store in the callee")
          continue;
        const auto callee = calledAt(body, origin.instruction);
        if (callee && !result)
          stores.insert(*callee);
        else if (callee && !factsOf(*callee).sources.empty())
          callees.insert(*callee);
      }
    };
    for (const Conflict &conflict : solution.conflicts)
      follow(conflict.path);
    for (const MissingRelation &missing : solution.missing)
      follow(missing.path);
    const auto errors = [&](const std::set<Key> &changed) {
      const Solution other =
          solve(corrected(body, generated, resultsOf(changed)));
      return wrongPairs(key, generated, other).size() + other.missing.size();
    };
    std::vector<Key> result;
    // Without those that change nothing, the rest are the reason.
    const std::size_t least = callees.empty() ? 0 : errors(callees);
    for (const Key &callee : std::set<Key>(callees)) {
      callees.erase(callee);
      if (errors(callees) == least)
        continue;
      callees.insert(callee);
      result.push_back(callee);
    }
    for (const Key &callee : stores)
      for (const Key &other : blamed(callee, seen))
        result.push_back(other);
    return result;
  }

  std::optional<SuggestionBody> suggestionBody(const Key &key) const {
    using Owner = SchemeOwner::Kind;
    const auto ownerOf = [&](HirClassInstanceId id) -> ClassId {
      const auto found =
          std::ranges::find(hir.classInstances(), id, &HirClassInstance::id);
      return found == hir.classInstances().end() ? 0 : found->declaration;
    };
    if (key.first == MirBodyKind::Function) {
      const auto *function = hir.findFunctionInstance(key.second);
      if (function && function->source)
        return SuggestionBody{
            .owner = {Owner::Function, function->declaration},
            .function = function->source,
            .ownerClass = function->owner ? ownerOf(*function->owner) : 0};
    }
    if (key.first == MirBodyKind::Constructor) {
      const auto *constructor = hir.findConstructorInstance(key.second);
      if (constructor && constructor->source && constructor->declaration != 0)
        return SuggestionBody{
            .owner = {Owner::Constructor, constructor->declaration},
            .constructor = constructor->source,
            .ownerClass = ownerOf(constructor->owner)};
    }
    return std::nullopt;
  }

  static bool writesLifetimes(const TypeRef &type) {
    return type.referenceLifetime || !type.lifetimeArguments.empty() ||
           std::ranges::any_of(type.arguments, writesLifetimes);
  }

  // The program with some signatures changed.
  struct Trial {
    Results results;
    // What the changed signatures say about their own lifetimes.
    InferredTable same;
    std::map<Key, std::set<std::size_t>> named;
    // What the bodies ask of their callers then.
    InferredTable needs;
  };

  struct Judged {
    WrongPairs wrong;
    // The relations that neither the signature nor a caller provides.
    std::size_t missing = 0;
    InferredRelations asks;

    [[nodiscard]] std::size_t errors() const { return wrong.size() + missing; }
  };

  Judged judge(const Key &key, const Trial &trial) {
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    GeneratedBody generated =
        generateBody(hir, program, types, address, trial.needs, lending,
                     sourceBody(key), writesOf(key));
    generated.problem =
        corrected(*findMirBody(program, address), generated, trial.results);
    // The body's own result.
    std::set<Region> open;
    if (const auto own = trial.results.find(key); own != trial.results.end())
      for (const auto &[copy, slot] : generated.resultSlots)
        if (const auto ends = own->second.find(slot);
            ends != own->second.end()) {
          std::erase_if(generated.problem.known, [&](const Relation &known) {
            return known.first == copy || known.second == copy;
          });
          open.insert(copy);
          for (const auto &[region, position] : generated.positionOf)
            if (ends->second.size() == 1 &&
                ends->second.contains(
                    {SuggestionEnd::Kind::Position, position})) {
              generated.problem.known.emplace_back(region, copy);
              open.erase(copy);
            }
        }
    const Solution solution = solve(generated.problem);
    Judged result;
    result.wrong = wrongPairs(key, generated, solution);
    const auto same = trial.same.find(key);
    if (same != trial.same.end())
      result.asks = same->second;
    const std::set<Relation> written = closure(generated, result.asks);
    RegionBodyReport asks;
    for (const MissingRelation &missing : solution.missing)
      if (!written.contains({missing.longer, missing.shorter}))
        infer(key, generated, missing, asks);
    const auto named = trial.named.find(key);
    for (const auto &relation : asks.inferred)
      if (named == trial.named.end() ||
          !named->second.contains(relation.second == staticSlotPosition
                                      ? relation.first
                                      : relation.second))
        result.asks.push_back(relation);
    const std::set<Relation> proven = closure(generated, result.asks);
    for (const MissingRelation &missing : solution.missing)
      if (!open.contains(missing.shorter) && !open.contains(missing.longer) &&
          !proven.contains({missing.longer, missing.shorter}))
        ++result.missing;
    return result;
  }

  // The changed bodies and those that call them, directly or not, ask for
  // something else.
  Trial trialOf(Results results, InferredTable same = {},
                std::map<Key, std::set<std::size_t>> named = {}) {
    Trial trial{.results = std::move(results),
                .same = std::move(same),
                .named = std::move(named),
                .needs = inferred};
    std::vector<Key> pending;
    for (const auto &[key, slots] : trial.results)
      pending.push_back(key);
    for (const auto &[key, relations] : trial.same)
      pending.push_back(key);
    std::set<Key> affected;
    while (!pending.empty()) {
      const Key key = pending.back();
      pending.pop_back();
      const auto report = reports.find(key);
      if (report == reports.end() ||
          report->second.verdict == RegionVerdict::Unsupported ||
          !affected.insert(key).second)
        continue;
      if (const auto found = callers.find(key); found != callers.end())
        pending.insert(pending.end(), found->second.begin(),
                       found->second.end());
    }
    for (const Key &key : affected)
      trial.needs.erase(key);
    for (bool changed = true; changed;) {
      changed = false;
      for (const Key &key : order) {
        if (!affected.contains(key) || !publishes(key))
          continue;
        InferredRelations asks = judge(key, trial).asks;
        InferredRelations &known = trial.needs[key];
        if (asks.size() > known.size()) {
          known = std::move(asks);
          changed = true;
        }
      }
    }
    return trial;
  }

  // The program with a suggestion written.
  Trial trialOf(const SuggestedLifetimes &suggested) {
    Results results;
    InferredTable same;
    std::map<Key, std::set<std::size_t>> named;
    for (const auto &[key, report] : reports)
      if (const auto body = suggestionBody(key))
        for (const SuggestedSignature &one : suggested.signatures) {
          if (one.owner != body->owner)
            continue;
          named.emplace(key, one.named);
          if (!one.same.empty())
            same.emplace(key, one.same);
          for (const auto &[slot, end] : one.result)
            results[key][slot].insert(end);
        }
    return trialOf(std::move(results), std::move(same), std::move(named));
  }

  static const InferredRelations &asked(const Trial &trial, const Key &key) {
    static const InferredRelations nothing;
    const auto found = trial.needs.find(key);
    return found == trial.needs.end() ? nothing : found->second;
  }

  std::vector<SuggestionReliance> reliancesOf(const Trial &trial) const {
    std::vector<SuggestionReliance> reliances;
    for (const auto &[key, relations] : trial.needs)
      if (const auto body = suggestionBody(key))
        reliances.push_back({*body, &relations});
    return reliances;
  }

  // Whether new signatures of the callees take away all the errors of `key`
  // that their results are the reason for, and make none in the bodies that
  // change. One name for two lifetimes can ask too much of a caller.
  bool helps(const Key &key, const std::set<Key> &callees,
             const SuggestedLifetimes &suggested) {
    const Trial trial = trialOf(suggested);
    const std::size_t after = judge(key, trial).errors();
    if (after >= judge(key, Trial{.needs = inferred}).errors() ||
        after > judge(key, trialOf(resultsOf(callees))).errors())
      return false;
    return std::ranges::all_of(trial.named, [&](const auto &changed) {
      return changed.second.empty() ||
             reports.at(changed.first).verdict != RegionVerdict::Accepted ||
             judge(changed.first, trial).errors() == 0;
    });
  }

  // Whether something can be written for a function that promises less for its
  // result than its body gives: every instance of it has to do so. A written
  // lifetime is a promise that its author chose.
  bool promisesLess(const Key &callee) {
    const auto body = suggestionBody(callee);
    const std::vector<SuggestionNeed> &needs = factsOf(callee).sources;
    return body && body->function && !needs.empty() &&
           !writesLifetimes(body->function->returnType()) &&
           reports[callee].verdict == RegionVerdict::Accepted &&
           std::ranges::all_of(reports, [&](const auto &other) {
             const auto same = suggestionBody(other.first);
             return !same || same->owner != body->owner ||
                    factsOf(other.first).sources == needs;
           });
  }

  // What to write for such functions, if that helps the body that calls them.
  std::optional<LifetimeSuggestion>
  resultSuggestion(const Key &caller, const std::set<Key> &callees) {
    const Trial trial = trialOf(resultsOf(callees));
    std::vector<SuggestionTarget> targets;
    for (const Key &callee : callees)
      targets.push_back({*suggestionBody(callee), factsOf(callee).sources,
                         &asked(trial, callee)});
    SuggestedLifetimes result =
        suggestLifetimes(hir, schemes, targets, reliancesOf(trial));
    const bool written = result.text.none.empty();
    if (written &&
        (result.text.declarations.empty() || !helps(caller, callees, result)))
      return std::nullopt;
    for (const Key &callee : callees)
      if (std::ranges::find(result.text.callees, reports[callee].name) ==
          result.text.callees.end())
        result.text.callees.push_back(reports[callee].name);
    return std::move(result.text);
  }

  // A class of the result that declares all its lifetimes gets a name for each
  // of them, not only for those that an error is about.
  void completeResult(const Key &key, const SuggestionBody &body,
                      std::vector<SuggestionNeed> &needs) {
    if (!body.function || writesLifetimes(body.function->returnType()))
      return;
    const RegionScheme scheme = schemes.regionScheme(body.owner);
    if (scheme.incomplete || !scheme.result ||
        scheme.result->erased.classId == 0)
      return;
    const RegionScheme &result = schemes.regionScheme(
        {SchemeOwner::Kind::Class, scheme.result->erased.classId});
    if (result.incomplete ||
        std::ranges::count(result.regions, SchemeRegionKind::Declared,
                           &SchemeRegionInfo::kind) !=
            static_cast<std::ptrdiff_t>(scheme.result->regions.size()))
      return;
    const std::vector<SuggestionNeed> found = needs;
    const auto about = [](std::size_t slot) {
      return [slot](const SuggestionNeed &need) {
        const SuggestionEnd end{SuggestionEnd::Kind::Result, slot};
        return need.longer == end || need.shorter == end;
      };
    };
    if (std::ranges::none_of(found, [](const SuggestionNeed &need) {
          return need.longer.kind == SuggestionEnd::Kind::Result ||
                 need.shorter.kind == SuggestionEnd::Kind::Result;
        }))
      return;
    for (const SuggestionNeed &source : factsOf(key).sources)
      if (source.shorter.index < scheme.result->regions.size() &&
          std::ranges::none_of(found, about(source.shorter.index)))
        needs.push_back(source);
  }

  // What to write for a body whose own signature is wrong.
  LifetimeSuggestion ownSuggestion(const Key &key, const SuggestionBody &body,
                                   const std::vector<SuggestionNeed> &needs) {
    using End = SuggestionEnd::Kind;
    Results results;
    for (const SuggestionNeed &need : needs)
      if (need.shorter.kind == End::Result)
        results[key][need.shorter.index].insert(need.longer);
      else if (need.longer.kind == End::Result)
        results[key][need.longer.index].insert(need.shorter);
    const Trial trial = trialOf(std::move(results));
    return suggestLifetimes(hir, schemes, {{body, needs, &asked(trial, key)}},
                            reliancesOf(trial))
        .text;
  }

  // Says what to write for the bodies whose signature lacks a relation.
  void suggest() {
    for (auto &[key, report] : reports) {
      if (report.verdict != RegionVerdict::Rejected)
        continue;
      if (uncertainEdits.contains(key)) {
        report.suggestion = LifetimeSuggestion{
            .none = "a lifetime requirement depends on an uncovered callee"};
        continue;
      }
      std::vector<SuggestionNeed> needs;
      const auto &found = errorNeeds[key];
      const auto &about = errorRelations[key];
      bool complete = true;
      for (std::size_t i = 0; i < about.size(); ++i)
        if (about[i] && i < found.size() && found[i])
          needs.push_back(*found[i]);
        else
          complete = complete && !about[i];
      const auto body = suggestionBody(key);
      const bool promises =
          std::ranges::any_of(report.errors, [](const auto &error) {
            return error.kind == "relation-missing" ||
                   error.kind == "not-static";
          });
      // What an override lacks may be a relation of the base's signature.
      const bool overrides =
          body && body->function && body->function->isOverride();
      const auto &whole = resultNeeds[key];
      needs.insert(needs.end(), whole.begin(), whole.end());
      if (body && complete)
        completeResult(key, *body, needs);
      if (body && promises && (overrides || (!needs.empty() && complete)))
        report.suggestion = ownSuggestion(key, *body, needs);
      if (report.suggestion && report.suggestion->none.empty())
        continue;
      // The signature that is wrong can be that of a function it calls, or
      // of several together.
      std::set<Key> seen, all;
      for (const Key &callee : blamed(key, seen))
        if (promisesLess(callee))
          all.insert(callee);
      std::vector<std::set<Key>> choices;
      if (!all.empty())
        choices.push_back(all);
      if (all.size() > 1)
        for (const Key &callee : all)
          choices.push_back({callee});
      for (const std::set<Key> &callees : choices)
        if (auto written = resultSuggestion(key, callees)) {
          const bool complete = written->none.empty();
          // What cannot be written is said of one function.
          if (complete || (!report.suggestion && callees.size() == 1))
            report.suggestion = std::move(written);
          if (complete)
            break;
        }
    }
  }

  // LC-7: records a relation the callers must provide, if the signature
  // leaves the shorter lifetime unwritten. An input stored in a global has to
  // be `static`, which its own lifetime must say where it is written.
  void infer(const Key &key, const GeneratedBody &generated,
             const MissingRelation &missing, RegionBodyReport &report) {
    if (publishes(key))
      inferRequirement(generated, missing, report.inferred);
  }

  static void inferRequirement(const GeneratedBody &generated,
                               const MissingRelation &missing,
                               InferredRelations &requirements) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    if (longer == generated.positionOf.end())
      return;
    std::pair relation{longer->second, staticSlotPosition};
    if (missing.shorter == staticRegion) {
      if (!generated.signature->inferableStatic(longer->second))
        return;
    } else {
      if (shorter == generated.positionOf.end() ||
          !generated.signature->inferableOutlives(longer->second,
                                                  shorter->second))
        return;
      relation.second = shorter->second;
    }
    if (std::ranges::find(requirements, relation) == requirements.end())
      requirements.push_back(relation);
  }

  // The relations a body can count on if the functions it calls need `needs`,
  // and its own callers provide what that asks of them. A callee without its
  // body that `needs` does not list could need everything.
  // Callees without a body need all they could.
  std::set<Relation> mostProvable(const Key &key, const InferredTable &needs) {
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    GeneratedBody generated =
        generateBody(hir, program, types, address, needs, lending,
                     sourceBody(key), writesOf(key));
    if (std::ranges::any_of(generated.missingNeeds, [&](const auto &callee) {
          return !needs.contains(callee.first);
        })) {
      InferredTable all = needs;
      all.insert(generated.missingNeeds.begin(), generated.missingNeeds.end());
      generated = generateBody(hir, program, types, address, all, lending,
                               sourceBody(key), writesOf(key));
    }
    RegionBodyReport report;
    for (const MissingRelation &missing : solve(generated.problem).missing)
      infer(key, generated, missing, report);
    return closure(generated, report.inferred);
  }

  // The missing relations that follow from the declared and inferred ones.
  static std::set<std::pair<Region, Region>>
  closure(const GeneratedBody &generated, const InferredRelations &inferred) {
    std::set<std::pair<Region, Region>> proven;
    std::map<std::size_t, Region> regionAt{{staticSlotPosition, staticRegion}};
    for (const auto &[region, position] : generated.positionOf)
      regionAt.emplace(position, region);
    std::map<Region, std::vector<Region>> shorter;
    for (const auto &[longer, shorterOne] : generated.problem.known)
      shorter[longer].push_back(shorterOne);
    for (const auto &[longer, shorterOne] : inferred)
      shorter[regionAt.at(longer)].push_back(regionAt.at(shorterOne));
    for (const auto &[start, unused] : shorter) {
      std::vector<Region> work{start};
      while (!work.empty()) {
        const Region region = work.back();
        work.pop_back();
        const auto reach = [&](Region target) {
          if (proven.emplace(start, target).second)
            work.push_back(target);
        };
        if (const auto next = shorter.find(region); next != shorter.end())
          std::for_each(next->second.begin(), next->second.end(), reach);
        // What outlives `static` outlives everything.
        if (region == staticRegion)
          for (Region other = 0; other < generated.problem.regions.size();
               ++other)
            if (generated.problem.regions[other].universal)
              reach(other);
      }
    }
    return proven;
  }

  static std::string_view kindOf(const GeneratedBody &generated,
                                 const Conflict &conflict) {
    const std::string_view what = generated.accesses[conflict.access].what;
    switch (generated.problem.accesses[conflict.access].kind) {
    case AccessKind::Read:
      return "borrowed-while-mutably-borrowed";
    case AccessKind::Write:
      return "written-while-borrowed";
    case AccessKind::Exclusive:
      if (what == "a move")
        return "moved-while-borrowed";
      if (what == "a destructor")
        return "destroyed-while-borrowed";
      if (what == "a reset" || what == "a construction")
        return "written-while-borrowed";
      return "mutably-borrowed-while-borrowed";
    case AccessKind::End:
    case AccessKind::EndBody:
      // The caller still needs it.
      return generated.problem.regions[conflict.holder].universal
                 ? "lifetime-too-short"
                 : "destroyed-while-borrowed";
    }
    return "conflict";
  }

  const HirBody *writtenBody(const Key &key) const {
    if (const HirBody *body = sourceBody(key))
      return body;
    const auto &classes = hir.classInstances();
    const HirClassInstance *const owner =
        key.second && key.second <= classes.size() ? &classes[key.second - 1]
                                                   : nullptr;
    switch (key.first) {
    case MirBodyKind::Module:
      return &hir.module();
    case MirBodyKind::FieldInitializers:
      return owner ? &owner->fieldInitializers : nullptr;
    case MirBodyKind::StaticFieldInitializers:
      return owner ? &owner->staticFieldInitializers : nullptr;
    case MirBodyKind::ThreadLocalInitializer:
      for (const auto &storage : hir.threadLocalStorage())
        if (storage.symbol == key.second)
          return &storage.initializer;
      return nullptr;
    default:
      return nullptr;
    }
  }

  // The HIR of a body that has a signature.
  const HirBody *sourceBody(const Key &key) const {
    const auto body = [](const auto *instance) {
      return instance ? &instance->body : nullptr;
    };
    switch (key.first) {
    case MirBodyKind::Function:
      return body(hir.findFunctionInstance(key.second));
    case MirBodyKind::Constructor:
      return body(hir.findConstructorInstance(key.second));
    case MirBodyKind::Destructor:
      return body(hir.findDestructorInstance(key.second));
    case MirBodyKind::Lambda:
      return body(hir.findLambda(key.second));
    default:
      return nullptr;
    }
  }

  const BodyWrites &writesOf(const Key &key) {
    if (const auto known = writes.find(key); known != writes.end())
      return known->second;
    using Owner = SchemeOwner::Kind;
    std::optional<SchemeOwner> owner;
    if (key.first == MirBodyKind::Function) {
      if (const auto *function = hir.findFunctionInstance(key.second))
        owner = {Owner::Function, function->declaration};
    } else if (key.first == MirBodyKind::Constructor) {
      const auto *made = hir.findConstructorInstance(key.second);
      if (made && made->declaration != 0)
        owner = {Owner::Constructor, made->declaration};
    } else if (key.first == MirBodyKind::Destructor) {
      if (const auto *destructor = program.findDestructorInstance(key.second))
        if (const auto *type = program.findClassInstance(destructor->owner))
          owner = {Owner::Destructor, type->declaration};
    } else if (key.first == MirBodyKind::Lambda) {
      if (const auto *closure = hir.findLambda(key.second))
        owner = {Owner::Lambda, closure->declaration};
    }
    const HirBody *body = sourceBody(key);
    const HirLambda *closure =
        key.first == MirBodyKind::Lambda ? hir.findLambda(key.second) : nullptr;
    return writes
        .emplace(key, owner && body
                          ? findWrites(*body, *owner, hir, schemes, closure)
                          : BodyWrites{})
        .first->second;
  }

  // What the analyzer describes in a body and in the closures of its text.
  void addJudged(const Key &key, WrittenTypes::Judged &judged) {
    const BodyWrites &own = writesOf(key);
    judged.insert(own.judged.begin(), own.judged.end());
    for (const auto &[closure, made] : makers)
      if (std::ranges::find(made, key) != made.end())
        addJudged({MirBodyKind::Lambda, closure}, judged);
  }

  // A lifetime that the body's source writes (LC-3).
  // The declarations of functions and classes are the program's own or a
  // namespace-level macro's; both outlive the check, as the analyzer does that
  // owns the latter. A body cannot declare one, so no instance makes any. What
  // an instance's analysis does make, inside a body, the program keeps
  // (HirProgram::sourceStatementOwners).
  std::optional<std::string> written(const Key &key) {
    const auto known = writtenBodies.find(key);
    if (known != writtenBodies.end())
      return known->second;
    const auto owner = [&](std::optional<HirClassInstanceId> id) {
      const auto found = std::ranges::find_if(
          hir.classInstances(),
          [&](const HirClassInstance &one) { return id && one.id == *id; });
      return found == hir.classInstances().end() ? nullptr : found->source;
    };
    std::optional<std::string> result;
    const auto search = [&](const auto *instance) {
      WrittenTypes::Judged judged;
      addJudged(key, judged);
      result = instance ? writtenTypes->reason(instance->source,
                                               owner(instance->owner),
                                               instance->body, judged)
                        : "a body without its source";
    };
    const auto initializers = [&](const ClassDecl *type, const HirBody &body) {
      result = writtenTypes->initializerReason(type, body);
    };
    if (key.first == MirBodyKind::Function)
      search(hir.findFunctionInstance(key.second));
    if (key.first == MirBodyKind::Constructor)
      search(hir.findConstructorInstance(key.second));
    if (key.first == MirBodyKind::Destructor)
      search(hir.findDestructorInstance(key.second));
    for (const HirClassInstance &type : hir.classInstances())
      if (type.id == key.second) {
        if (key.first == MirBodyKind::FieldInitializers)
          initializers(type.source, type.fieldInitializers);
        if (key.first == MirBodyKind::StaticFieldInitializers)
          initializers(type.source, type.staticFieldInitializers);
      }
    if (key.first == MirBodyKind::Module)
      initializers(nullptr, hir.module());
    // Its text is a part of the body around it, whose names it can use.
    if (key.first == MirBodyKind::Lambda) {
      const auto made = makers.find(key.second);
      if (made == makers.end())
        result = "a closure without the body around it";
      else
        for (const Key &maker : made->second)
          if (!result)
            result = written(maker);
    }
    if (key.first == MirBodyKind::ThreadLocalInitializer)
      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())
        if (storage.symbol == key.second)
          initializers(nullptr, storage.initializer);
    return writtenBodies.emplace(key, std::move(result)).first->second;
  }

  std::optional<SourceSpan> declarationOf(const Key &key) const {
    if (key.first == MirBodyKind::Function) {
      const auto *function = hir.findFunctionInstance(key.second);
      if (function && function->source)
        return tokenSpan(function->source->name());
    }
    if (key.first == MirBodyKind::Constructor) {
      const auto *constructor = hir.findConstructorInstance(key.second);
      if (constructor && constructor->source)
        return tokenSpan(constructor->source->name());
    }
    if (key.first == MirBodyKind::Destructor) {
      const auto *destructor = hir.findDestructorInstance(key.second);
      if (destructor && destructor->source)
        return tokenSpan(destructor->source->name());
    }
    if (key.first == MirBodyKind::Lambda) {
      const auto *lambda = hir.findLambda(key.second);
      if (lambda && lambda->source)
        return tokenSpan(lambda->source->bracket());
    }
    return std::nullopt;
  }

  // Whether the error is about a result that several inputs could lend: then
  // its lifetime is none of theirs, only bounded by them (LC-6).
  bool ambiguousResult(const Key &key, const GeneratedBody &generated,
                       const MissingRelation &missing) const {
    auto copy = generated.resultSlots.find(missing.shorter);
    if (copy == generated.resultSlots.end())
      copy = generated.resultSlots.find(missing.longer);
    const auto body = suggestionBody(key);
    if (copy == generated.resultSlots.end() || !body || !body->function ||
        writesLifetimes(body->function->returnType()))
      return false;
    const SignatureShape &signature = *generated.signature;
    const Region promised = signature.result->regions[copy->second];
    const auto position = generated.positionOf.find(promised);
    return position != generated.positionOf.end() &&
           !signature.input[position->second];
  }

  void relationError(const Key &key, const GeneratedBody &generated,
                     const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    const auto name = [&](Region region, auto position) -> std::string {
      if (region == staticRegion || generated.staticResults.contains(region))
        return "static";
      if (position == generated.positionOf.end())
        return generated.resultSlots.contains(region) || !consumes(key)
                   ? "the result's lifetime"
                   : "the object that the method consumes";
      const std::vector<std::string> &names = generated.signature->names;
      if (position->second < names.size() && !names[position->second].empty())
        return "'" + names[position->second] + "'";
      return "lifetime #" + std::to_string(position->second);
    };
    const MirInstructionId at =
        missing.path.empty() ? 0
                             : generated.flows[missing.path.back()].instruction;
    std::optional<SourceSpan> source = sourceOf(key, at);
    for (std::size_t i = missing.path.size(); !source && i-- > 0;)
      source = sourceOf(key, generated.flows[missing.path[i]].instruction);
    if (!source)
      source = declarationOf(key);
    // Where the borrow comes from: the first step that is written down.
    std::optional<SourceSpan> origin;
    for (std::size_t i = 0; !origin && i < missing.path.size(); ++i)
      origin = sourceOf(key, generated.flows[missing.path[i]].instruction);
    for (std::size_t i = 0; !origin && i < missing.path.size(); ++i)
      origin =
          sourceOf(key, generated.flows[missing.path[i]].instruction, true);
    if (!origin)
      origin = declarationOf(key);
    if (!source)
      source = origin;
    report.errors.push_back(
        {.kind = missing.shorter == staticRegion ||
                         generated.staticResults.contains(missing.shorter)
                     ? "not-static"
                     : "relation-missing",
         .message = ambiguousResult(key, generated, missing)
                        ? "the signature does not say which lifetime of its "
                          "parameters the result has"
                        : name(missing.longer, longer) + " must outlive " +
                              name(missing.shorter, shorter) +
                              ", and the signature does not say so",
         .instruction = at,
         .source = std::move(source),
         .borrow = std::move(origin),
         .path = explain(generated, missing.path)});
  }
};

// A comparison has a separate fixed point. An implementation never sees
// promises from a sibling as assumptions about its own parameters. Only a
// call uses the union of requirements for the implementations it may reach.
std::optional<DispatchContracts>
ProgramCheck::deriveDispatch(RegionBodyReport *caller) {
  std::vector<Key> listed;
  const auto order = settleOrdinary(listed);
  return deriveSettled(caller, order, dispatchClosure());
}

ProgramCheck::DispatchInventory ProgramCheck::dispatchClosure() const {
  // The ordinary relation graph omits runtime body calls and worker
  // invocations. Inventory these separately: their obligations cannot
  // be imported as if they were synchronous argument transfers.
  DispatchInventory result;
  auto &affected = result.affected;
  std::map<Key, std::set<Key>> runtimeCallers;
  for (const auto &address : enumerateMirBodyAddresses(program)) {
    const auto *body = findMirBody(program, address);
    if (!body)
      continue;
    const Key source{address.kind, address.owner};
    const auto worker = [&](MirThreadTaskAdapterId id) {
      const auto *task = program.findThreadTaskAdapter(id);
      if (!task || task->id != id ||
          task->functionTarget.has_value() == task->lambdaTarget.has_value()) {
        result.unprovedBoundary.insert(source);
        return;
      }
      if (task->functionTarget)
        runtimeCallers[{MirBodyKind::Function, *task->functionTarget}].insert(
            source);
      else
        runtimeCallers[{MirBodyKind::Lambda, *task->lambdaTarget}].insert(
            source);
    };
    for (const auto &block : body->blocks)
      for (const auto &op : block.instructions) {
        if (op.tombstone)
          continue;
        if (op.bodyTarget)
          runtimeCallers[{op.bodyTarget->kind, op.bodyTarget->owner}].insert(
              source);
        if (op.threadTaskAdapter)
          worker(*op.threadTaskAdapter);
        for (const auto &task : op.scopedThreadTasks)
          worker(task.adapter);
      }
  }
  std::vector<Key> pending;
  for (const auto &method : program.functionInstances()) {
    if (!method.virtualMethod && !method.overrideMethod && !method.pureVirtual)
      continue;
    const Key key{MirBodyKind::Function, method.id};
    affected.insert(key);
    pending.push_back(key);
  }
  while (!pending.empty()) {
    const Key key = pending.back();
    pending.pop_back();
    if (const auto found = callers.find(key); found != callers.end())
      for (const auto &caller : found->second)
        if (affected.insert(caller).second)
          pending.push_back(caller);
    if (const auto found = runtimeCallers.find(key);
        found != runtimeCallers.end())
      for (const auto &caller : found->second) {
        result.unprovedBoundary.insert(caller);
        if (affected.insert(caller).second)
          pending.push_back(caller);
      }
  }
  return result;
}

// Opt-in observation only. Never supply rows or verdicts to ordinary checking.
std::string ProgramCheck::compareDispatch() {
  std::vector<Key> listed;
  const auto order = settleOrdinary(listed);
  const auto inventory = dispatchClosure();
  std::ostringstream out;
  for (const auto &key : order) {
    if (!publishes(key) || !inventory.affected.contains(key))
      continue;
    // Signatures refer to this settled table, which outlives every trial.
    // No contextual needs or proofs can flow from one caller to the next.
    auto trial = *this;
    RegionBodyReport caller;
    caller.address = {key.first, key.second};
    const bool available =
        trial.deriveSettled(&caller, order, inventory).has_value();
    const auto verdict =
        available ? caller.verdict : RegionVerdict::Unsupported;
    out << "region-dispatch caller " << describe(key) << ": "
        << (verdict == RegionVerdict::Accepted   ? "accepted"
            : verdict == RegionVerdict::Rejected ? "rejected"
                                                 : "unavailable")
        << " instance=" << key.second << '\n';
    if (!available)
      continue;
    // Several destruction accesses can refer to the same source pair.
    // Group identical locations here only, preserving every solver error.
    std::map<std::string, std::size_t> locations;
    for (const auto &error : caller.errors) {
      std::ostringstream location;
      location << "region-dispatch error " << error.kind
               << " function=" << describe(key)
               << " line=" << (error.source ? error.source->line : 0)
               << " borrow-line=" << (error.borrow ? error.borrow->line : 0)
               << " instance=" << key.second;
      const auto span = [&](const std::optional<SourceSpan> &site) {
        if (!site)
          location << " none";
        else
          location << ' ' << std::quoted(site->source) << ' ' << site->start
                   << '-' << site->end;
      };
      span(error.source);
      span(error.borrow);
      ++locations[location.str()];
    }
    for (const auto &[location, count] : locations)
      out << location << " occurrences=" << count << '\n';
  }
  return out.str();
}

std::optional<DispatchContracts>
ProgramCheck::deriveSettled(RegionBodyReport *caller,
                            const std::vector<Key> &order,
                            const DispatchInventory &inventory) {
  const auto &affected = inventory.affected;
  if (!uncovered.empty())
    return std::nullopt;
  DispatchContracts implementations;
  for (const auto &method : program.functionInstances())
    if ((method.virtualMethod || method.overrideMethod) && !method.pureVirtual)
      implementations.try_emplace(method.id);
  auto joined =
      projectDispatchRequirements(hir, program, types, implementations);
  if (!joined)
    return std::nullopt;
  std::vector<Key> pending;
  // Only implementation dependencies need new proofs. Reuse settled ordinary
  // proofs outside the reverse closure, never a prior contextual judgment.
  std::set<Key> required, visited;
  for (const auto &[id, _] : implementations)
    pending.emplace_back(MirBodyKind::Function, id);
  const Key root =
      caller ? Key{caller->address.kind, caller->address.owner} : Key{};
  if (caller) {
    if (!affected.contains(root) || !publishes(root) || !callees.contains(root))
      return std::nullopt;
    pending.push_back(root);
  }
  while (!pending.empty()) {
    const Key key = pending.back();
    pending.pop_back();
    if (!visited.insert(key).second)
      continue;
    const auto *body = findMirBody(program, {key.first, key.second});
    if (inventory.unprovedBoundary.contains(key) || !body ||
        body->blocks.empty() || incomplete.contains(body) ||
        !sourceDependency(key) || written(key) ||
        (!dispatched(key) && !publishes(key)))
      return std::nullopt;
    // A present empty definition has an entry block but no constraints.
    // Use the ordinary rule, which includes constructor initializers.
    if (!hasBody(*body))
      continue;
    if (!callees.contains(key))
      return std::nullopt;
    if (caller && key == root) {
      // This is the subject of the final check, never a source of premises.
    } else if (affected.contains(key))
      required.insert(key);
    else if (!rankEligible.contains(key))
      return std::nullopt;
    for (const auto &target : callees.at(key)) {
      if (target.first == MirBodyKind::Function) {
        if (joined->contains(target.second))
          continue;
        const auto *function = program.findFunctionInstance(target.second);
        const auto *source = hir.findFunctionInstance(target.second);
        // Omitted definitions also lower to Declaration. Only a real
        // source-level foreign declaration stands for its own contract.
        if (source && function && source->source && !source->bodyOmitted &&
            !source->source->body() && !source->source->runtimeBinding() &&
            source->id == target.second && function->id == target.second &&
            source->linkage == LanguageLinkage::C &&
            function->linkage == LanguageLinkage::C &&
            source->externalSymbol == function->externalSymbol &&
            source->parameterTypes == function->parameterTypes &&
            source->returnType == function->returnType &&
            source->declaration == function->declaration &&
            function->definitionKind == MirDefinitionKind::Declaration)
          continue;
      }
      if (caller && target == root)
        return std::nullopt;
      pending.push_back(target);
    }
  }
  // A caller-only forwarding helper can have a writable signature whose
  // lifetime choices are known only at the call. Keep it out of ordinary
  // inference only when every use must be proved by completeInvocations.
  // Implementation bodies, invocation targets and all their dependencies
  // still require the ordinary fixed point, even when shared with the caller.
  if (caller) {
    std::vector<Key> routes;
    for (const auto &key : visited) {
      const auto found = signatures.find(key);
      if (found != signatures.end() && found->second &&
          !found->second->invocationInputs.empty())
        routes.push_back(key);
    }
    while (!routes.empty()) {
      const auto key = routes.back();
      routes.pop_back();
      if (invocationRoutes.insert(key).second)
        for (const auto &parent : callers[key])
          if (visited.contains(parent))
            routes.push_back(parent);
    }

    for (const Key &key : required) {
      const auto found = signatures.find(key);
      if (invocationRoutes.contains(key) && !dispatched(key) &&
          key.first == MirBodyKind::Function && found != signatures.end() &&
          found->second && found->second->invocationInputs.empty() &&
          (!found->second->rankInputs.empty() ||
           found->second->generic.empty()))
        contextualOnly.insert(key);
    }
    for (const Key &key : visited)
      if (key != root && !contextualOnly.contains(key))
        pending.push_back(key);
    while (!pending.empty()) {
      const Key key = pending.back();
      pending.pop_back();
      if (const auto found = callees.find(key); found != callees.end())
        for (const Key &child : found->second)
          if (contextualOnly.erase(child))
            pending.push_back(child);
    }
  }
  InferredTable trial;
  std::set<Key> lends;
  for (const Key &key : visited) {
    if (!affected.contains(key) && rankEligible.contains(key)) {
      trial.emplace(key, rankNeeds.at(key));
      if (lending.contains(key))
        lends.insert(key);
    } else {
      trial.try_emplace(key);
    }
  }
  for (const auto &[id, row] : *joined)
    trial.insert_or_assign(Key{MirBodyKind::Function, id}, row);

  // Every changing round adds an ordered pair to a finite signature.
  // Re-solve every contributor against the final table. A withdrawal or
  // an unaccounted dependency makes the entire comparison unavailable.
  for (;;) {
    bool changed = false;
    for (const Key &key : order) {
      // The empty row for a contextual helper supplies no premises.
      // Each use must independently solve its exact pattern without
      // conflicts and pass every inferred requirement to its own caller.
      if (!required.contains(key) || contextualOnly.contains(key))
        continue;
      const auto generated =
          generateBody(hir, program, types, {key.first, key.second}, trial,
                       lends, sourceBody(key), writesOf(key));
      if (!generated.signature || generated.problem.blocks.empty() ||
          !generated.unsupported.empty() || !generated.missingNeeds.empty() ||
          !generated.withoutNeeds.empty())
        return std::nullopt;
      const auto solution = solve(generated.problem);
      if (!solution.conflicts.empty() ||
          verifySolution(generated.problem, solution))
        return std::nullopt;
      InferredRelations needs;
      for (const auto &missing : solution.missing) {
        if (dispatched(key) && (!isArgument(generated, missing.longer) ||
                                (missing.shorter != staticRegion &&
                                 !isArgument(generated, missing.shorter))))
          continue;
        inferRequirement(generated, missing, needs);
      }
      const auto proven = closure(generated, needs);
      for (const auto &missing : solution.missing)
        if (!proven.contains({missing.longer, missing.shorter}))
          return std::nullopt;
      std::ranges::sort(needs);
      auto &old =
          dispatched(key) ? implementations.at(key.second) : trial.at(key);
      if (old != needs) {
        if (!std::ranges::includes(needs, old))
          return std::nullopt;
        old = std::move(needs);
        changed = true;
      }
    }
    if (!changed) {
      if (caller) {
        rankNeeds = std::move(trial);
        rankNeeds.erase(root);
        rankProofs.clear();
        rankEligible = required;
        lending = std::move(lends);
        for (const auto &[id, obligations] : implementations) {
          const Key k{MirBodyKind::Function, id};
          const auto found = signatures.find(k);
          if (found == signatures.end() || !found->second)
            return std::nullopt;
          const auto &shape = *found->second;
          if (!shape.receiver ||
              shape.receiver->type.kind != SemanticType::Kind::Reference)
            return std::nullopt;
          RankSignature storage{.address = {k.first, k.second},
                                .ordinaryBindsCallables =
                                    types.bindsCallables(k.first, k.second),
                                .shape = shape,
                                .independentReceiver = true};
          for (Region r = 1; r <= shape.unwritten.size(); ++r)
            storage.ordinaryPositions.push_back(r);
          auto proof = generateBodyInContext(
              hir, program, types, storage, obligations, rankNeeds, lending,
              sourceBody(k), writesOf(k), nullptr);
          if (!proof.signature || !proof.unsupported.empty() ||
              proof.problem.blocks.empty() || !proof.withoutNeeds.empty() ||
              !proof.missingNeeds.empty())
            return std::nullopt;
          auto result = solve(proof.problem);
          if (!result.conflicts.empty() || !result.missing.empty() ||
              verifySolution(proof.problem, result))
            return std::nullopt;
        }
        for (const auto &[id, row] : *joined) {
          const auto *method = program.findFunctionInstance(id);
          if (method && method->pureVirtual)
            independentTargets.insert(id);
        }
        check(root, *caller, true);
        if (!witnessedCaller || caller->verification ||
            !caller->unsupported.empty() || !caller->inferred.empty())
          return std::nullopt;
      }
      return joined;
    }
    joined = projectDispatchRequirements(hir, program, types, implementations);
    if (!joined)
      return std::nullopt;
    for (const auto &[id, row] : *joined)
      trial.insert_or_assign(Key{MirBodyKind::Function, id}, row);
  }
}

} // namespace

std::optional<regions::DispatchContracts>
regions::deriveDispatchRequirements(const HirProgram &hir,
                                    const MirProgram &program,
                                    RegionSchemeProvider &schemes) {
  return ProgramCheck(hir, program, schemes, false).deriveDispatch();
}

namespace {
// Evidence only; this does not establish conversion or target correctness.
regions::WrittenInvocations
observeWrittenInvocations(const HirProgram &hir, const MirProgram &program,
                          RegionSchemeProvider &schemes,
                          HirFunctionInstanceId caller) {
  using namespace regions;
  WrittenInvocations result;
  const auto refuse = [&](std::string why) {
    result.sites.clear();
    result.unsupported = std::move(why);
    return result;
  };
  const auto *h = hir.findFunctionInstance(caller);
  const auto *m = program.findFunctionInstance(caller);
  if (!h || !m || h->declaration != m->declaration ||
      !h->typeArguments.empty() || h->owner || !h->source)
    return refuse("written invocation without a concrete source body");
  const auto writes = findWrites(
      h->body, {SchemeOwner::Kind::Function, h->declaration}, hir, schemes);
  TypeTable types(program, schemes);
  std::map<MirInstructionId, const MirInstruction *> ops;
  for (const auto &block : m->body.blocks)
    for (const auto &op : block.instructions)
      if (!op.tombstone && !ops.emplace(op.id, &op).second)
        return refuse("written invocation with duplicate instructions");
  const auto definition = [&](const MirOperand &arg) -> const MirInstruction * {
    const auto *v = arg.kind == MirOperandKind::Value
                        ? m->body.findValue(arg.value)
                        : nullptr;
    const auto found = v ? ops.find(v->definition) : ops.end();
    return found != ops.end() && found->second->result == arg.value
               ? found->second
               : nullptr;
  };
  for (const auto &binding : h->body.bindings) {
    const auto written = writes.locals.find(binding.variable);
    if (written == writes.locals.end())
      continue;
    const auto &whole = written->second;
    const RegionType *signature = nullptr;
    std::vector<std::size_t> path, selected;
    bool ambiguous = false;
    const auto find = [&](auto &&self, const RegionType &part) -> void {
      if (part.erased.kind == SemanticType::FunctionSignature &&
          part.binder.printable().written.value_or(0)) {
        ambiguous |= signature != nullptr;
        signature = &part;
        selected = path;
      }
      for (std::size_t i = 0; i < part.arguments.size(); ++i) {
        path.push_back(i);
        self(self, part.arguments[i]);
        path.pop_back();
      }
    };
    find(find, whole);
    if (!signature)
      continue;
    if (ambiguous)
      return refuse("multiple written nested signatures");
    const auto &binder = signature->binder.printable();
    std::set<SchemeRegion> bound(binder.regions.begin(), binder.regions.end());
    bool closed = bound.size() == binder.regions.size() &&
                  !bound.contains(staticRegion) && !bound.contains(boundRegion);
    const auto check = [&](auto &&self, const RegionType &part,
                           bool inside) -> void {
      inside |= &part == signature;
      for (auto q : part.regions)
        closed &= inside ? q == staticRegion || bound.contains(q)
                         : !bound.contains(q);
      for (const auto &edge : part.binder.printable().bounds) {
        const auto *q = std::get_if<SchemeRegion>(&edge.longer);
        closed &=
            inside
                ? q && bound.contains(*q) && bound.contains(edge.shorter)
                : (!q || !bound.contains(*q)) && !bound.contains(edge.shorter);
      }
      if (inside && &part != signature && !part.binder.empty())
        closed = false;
      for (const auto &arg : part.arguments)
        self(self, arg, inside);
    };
    check(check, whole, false);
    auto shape = closed ? types.boundCallable(*signature) : std::nullopt;
    if (!shape)
      return refuse("written invocation without a closed lexical binder");
    const MirPlace *storage = nullptr;
    for (const auto &place : m->body.places)
      if (place.root == MirPlaceRootKind::Binding &&
          place.binding == binding.id && place.projections.empty()) {
        if (storage || place.type != whole.erased ||
            place.symbol != binding.info.symbol)
          return refuse("nonunique written storage");
        storage = &place;
      }
    if (!storage)
      return refuse("missing written storage");
    const MirInstruction *init = nullptr, *construct = nullptr;
    for (const auto &[id, op] : ops)
      if (op->destination == storage->id &&
          op->kind == MirInstructionKind::Initialize) {
        if (init || op->operands.size() != 1)
          return refuse("nonunique written initialization");
        init = op;
        construct = definition(op->operands.front());
      }
    const auto *initializer =
        binding.variable && binding.variable->initializer()
            ? h->body.initializerValueForSource(
                  *binding.variable->initializer())
            : nullptr;
    if (!init || !construct || !initializer ||
        construct->hirValue != initializer->id ||
        construct->constructorTarget != initializer->constructorTarget ||
        construct->kind != MirInstructionKind::Construct ||
        !construct->constructorTarget || !construct->result ||
        m->body.findValue(*construct->result)->info.type != whole.erased)
      return refuse("missing written constructor result");
    const auto before = result.sites.size();
    for (const auto &sourceCall : h->body.values) {
      if (!sourceCall.callPlan || !sourceCall.callPlan->receiver)
        continue;
      const auto *owner =
          h->body.findValue(sourceCall.callPlan->receiver->value);
      if (!owner || owner->symbol != binding.info.symbol)
        continue;
      const MirInstruction *call = nullptr;
      for (const auto &[id, candidate] : ops)
        if (candidate->kind == MirInstructionKind::Call &&
            candidate->hirValue == sourceCall.id) {
          if (call)
            return refuse("duplicated written invocation");
          call = candidate;
        }
      if (!call || !call->receiver)
        return refuse("missing written invocation");
      const auto *receiver = definition(*call->receiver);
      if (!receiver || receiver->operands.size() != 1 ||
          receiver->operands.front().place != storage->id)
        return refuse("written receiver no longer names its storage");
      const auto *source = &sourceCall;
      const auto *target =
          call->functionTarget
              ? program.findFunctionInstance(*call->functionTarget)
              : nullptr;
      if (!source || !source->callPlan || !source->callPlan->receiver ||
          source->functionTarget != call->functionTarget || !target ||
          target->parameterTypes.size() != shape->parameters.size() ||
          call->operands.size() != source->callPlan->arguments.size() ||
          call->operands.size() != shape->parameters.size() || !shape->result ||
          target->returnType != shape->result->type)
        return refuse("written invocation without its HIR call plan");
      const auto staged = [&](const MirInstruction *stage,
                              MirCallInputRole role, std::size_t index,
                              HirValueId value, HirCallInputKind kind) {
        const auto *expression = h->body.findValue(value);
        const auto *place =
            stage && stage->operands.size() == 1
                ? m->body.findPlace(stage->operands.front().place)
                : nullptr;
        return expression && expression->place && place && place->key &&
               *expression->place == *place->key &&
               place->type == expression->info.type && stage &&
               stage->kind == MirInstructionKind::CallInput &&
               stage->callSite == call->hirValue &&
               stage->callInputRole == role && stage->callInputIndex == index &&
               stage->hirValue == value && stage->callInputKind == kind &&
               stage->operands.size() == 1;
      };
      const auto &plan = *source->callPlan;
      if (!staged(receiver, MirCallInputRole::Receiver, 0, plan.receiver->value,
                  plan.receiver->kind))
        return refuse("changed written receiver stage");
      WrittenInvocation evidence;
      evidence.binding = binding.id;
      evidence.storage = storage->id;
      evidence.initialization = init->id;
      evidence.construction = construct->id;
      evidence.invocation = call->id;
      evidence.site = call->hirValue;
      evidence.target = *call->functionTarget;
      evidence.receiver = receiver->id;
      evidence.signaturePath = selected;
      evidence.signature = *signature;
      evidence.shape = *shape;
      for (std::size_t i = 0; i < call->operands.size(); ++i) {
        const auto *stage = definition(call->operands[i]);
        const auto &arg = plan.arguments[i];
        if (arg.parameterIndex != i ||
            target->parameterTypes[i] != shape->parameters[i].type ||
            arg.parameterType != shape->parameters[i].type ||
            call->operands[i].type != arg.parameterType ||
            !staged(stage, MirCallInputRole::Argument, i, arg.value, arg.kind))
          return refuse("changed written argument stage");
        evidence.arguments.push_back(stage->id);
      }
      result.sites.push_back(std::move(evidence));
    }
    if (result.sites.size() == before)
      return refuse("written storage without a supported direct invocation");
  }
  return result;
}
} // namespace

std::optional<RegionBodyReport>
regions::inspectDispatchCaller(const HirProgram &hir, const MirProgram &program,
                               RegionSchemeProvider &schemes,
                               HirFunctionInstanceId caller,
                               WrittenInvocations *written) {
  if (written)
    *written = observeWrittenInvocations(hir, program, schemes, caller);
  RegionBodyReport report;
  report.address = {MirBodyKind::Function, caller};
  if (!ProgramCheck(hir, program, schemes, false, true).deriveDispatch(&report))
    return std::nullopt;
  return report;
}

RegionCheckReport checkRegions(const HirProgram &hir, const MirProgram &mir,
                               RegionSchemeProvider &schemes, bool digests) {
  const auto start = Clock::now();
  RegionCheckReport report = ProgramCheck(hir, mir, schemes, digests).run();
  report.hasMir = true;
  report.microseconds = since(start);
  return report;
}

std::string formatRegionSummary(const RegionCheckReport &report) {
  std::size_t counts[3] = {};
  std::size_t errors = 0;
  for (const RegionBodyReport &body : report.bodies) {
    ++counts[static_cast<std::size_t>(body.verdict)];
    // An unsupported body is not judged, so its errors do not count.
    if (body.verdict == RegionVerdict::Rejected)
      errors += body.errors.size();
  }
  std::ostringstream out;
  out << "region-check summary: mir=" << (report.hasMir ? "yes" : "no")
      << " checked=" << report.bodies.size() << " accepted=" << counts[0]
      << " rejected=" << counts[1] << " unsupported=" << counts[2]
      << " errors=" << errors
      << " time-us=" << static_cast<std::uint64_t>(report.microseconds) << '\n';
  return out.str();
}

std::string formatRegionReport(const RegionCheckReport &report, bool everyBody,
                               const SourceManager *sources,
                               const std::set<std::string> &foreign) {
  std::ostringstream out;
  out << formatRegionSummary(report);
  std::map<std::string, std::size_t> reasons;
  std::size_t counts[3] = {};
  RegionBodyReport total;
  for (const RegionBodyReport &body : report.bodies) {
    ++counts[static_cast<std::size_t>(body.verdict)];
    for (const auto &[reason, count] : body.unsupported)
      ++reasons[reason];
    total.instructions += body.instructions;
    total.points += body.points;
    total.regions += body.regions;
    total.flows += body.flows;
    total.loans += body.loans;
    total.accesses += body.accesses;
    total.rounds += body.rounds;
    total.nodeVisits += body.nodeVisits;
    total.generateMicroseconds += body.generateMicroseconds;
    total.solveMicroseconds += body.solveMicroseconds;
    total.verifyMicroseconds += body.verifyMicroseconds;
    if (body.verdict == RegionVerdict::Accepted && !everyBody)
      continue;
    static constexpr const char *verdicts[] = {"accepted", "rejected",
                                               "unsupported"};
    out << "region-check body " << body.name << " ["
        << static_cast<unsigned>(body.address.kind) << ' ' << body.address.owner
        << "]: " << verdicts[static_cast<std::size_t>(body.verdict)]
        << " instructions=" << body.instructions << " points=" << body.points
        << " regions=" << body.regions << " flows=" << body.flows
        << " loans=" << body.loans << " accesses=" << body.accesses
        << " visits=" << body.nodeVisits << " rounds=" << body.rounds
        << " generate-us=" << body.generateMicroseconds
        << " solve-us=" << body.solveMicroseconds
        << " verify-us=" << body.verifyMicroseconds << '\n';
    for (const RegionCheckError &error : body.errors) {
      out << "  error";
      if (error.source)
        out << " at line " << error.source->line;
      out << ": " << error.message << '\n';
      for (const std::string &step : error.path)
        out << "    through " << step << '\n';
    }
    if (body.suggestion)
      for (const std::string &callee : body.suggestion->callees)
        out << "  the result of " << callee
            << " does not borrow what its signature says\n";
    if (body.suggestion && !body.suggestion->none.empty())
      out << "  no signature is suggested: " << body.suggestion->none << '\n';
    else if (body.suggestion &&
             std::ranges::any_of(
                 body.suggestion->declarations, [&](const auto &declaration) {
                   return foreign.contains(declaration.name.source);
                 }))
      out << "  no signature is suggested: it is in the library or in another "
             "package\n";
    else if (body.suggestion && sources)
      if (const auto written = writeSuggestion(*body.suggestion, *sources)) {
        for (const WrittenSuggestion::Head &head : written->heads)
          out << "  write at " << head.source << ':' << head.line << ": "
              << head.text << '\n';
        for (const WrittenSuggestion::Use &use : written->uses)
          out << "  the body writes '" << use.name << "' too, at " << use.source
              << ':' << use.line << ", and may have to change with it\n";
        for (const WrittenSuggestion::Edit &edit : written->edits)
          out << "region-check edit: start=" << edit.start
              << " end=" << edit.end << " file=" << edit.source
              << " text=" << edit.replacement << '\n';
      }
    if (body.verdict == RegionVerdict::Rejected) {
      // One line for one place: a scope's end is several accesses.
      std::set<std::string> lines;
      const auto place = [&](const std::optional<SourceSpan> &span) {
        const std::size_t column =
            span && sources && sources->find(span->source)
                ? sources->locate(*span).column
                : 0;
        return std::pair{span ? span->line : 0, column};
      };
      std::string function = body.name;
      std::replace(function.begin(), function.end(), ' ', '-');
      for (const RegionCheckError &error : body.errors) {
        const auto [line, column] = place(error.source);
        const auto [borrowLine, borrowColumn] = place(error.borrow);
        std::ostringstream text;
        text << "region-check reject: kind=" << error.kind
             << " function=" << function << " line=" << line
             << " column=" << column << " borrow-line=" << borrowLine
             << " borrow-column=" << borrowColumn
             << " file=" << (error.source ? error.source->source : "") << '\n';
        if (lines.insert(text.str()).second)
          out << text.str();
      }
    }
    if (body.verification)
      out << "  verifier: " << *body.verification << '\n';
    for (const auto &[longer, shorter] : body.inferred)
      out << "  callers must provide #" << longer << ": "
          << (shorter == staticSlotPosition ? "static"
                                            : "#" + std::to_string(shorter))
          << '\n';
    for (const auto &[reason, count] : body.unsupported)
      out << "  unsupported: " << reason << " x" << count << '\n';
  }
  std::size_t accounted = report.bodies.size();
  for (const auto &[reason, count] : report.skipped)
    accounted += count;
  const auto skipped = [&](const char *reason) {
    const auto found = report.skipped.find(reason);
    return found == report.skipped.end() ? 0 : found->second;
  };
  out << "region-check total: program=" << report.programBodies
      << " bodies=" << report.bodies.size() << " accepted=" << counts[0]
      << " rejected=" << counts[1] << " unsupported=" << counts[2]
      << " skipped-empty=" << skipped("empty")
      << " skipped-startup=" << skipped("startup")
      << " skipped-omitted=" << skipped("omitted") << " unaccounted="
      << static_cast<std::ptrdiff_t>(report.programBodies) -
             static_cast<std::ptrdiff_t>(accounted)
      << " incomplete="
      << std::ranges::count_if(report.bodies,
                               [](const RegionBodyReport &body) {
                                 return body.verdict ==
                                            RegionVerdict::Unsupported &&
                                        body.unsupported.contains(
                                            std::string(notLoweredCompletely));
                               })
      << " checks=" << total.rounds << " instructions=" << total.instructions
      << " points=" << total.points << " regions=" << total.regions
      << " flows=" << total.flows << " loans=" << total.loans
      << " accesses=" << total.accesses << " visits=" << total.nodeVisits
      << " generate-us=" << total.generateMicroseconds
      << " solve-us=" << total.solveMicroseconds
      << " verify-us=" << total.verifyMicroseconds << '\n';
  if (!report.uninstantiated.empty())
    out << "region-check uninstantiated: " << report.uninstantiated.size()
        << " generic bodies without a verdict\n";
  if (everyBody)
    for (const std::string &name : report.uninstantiated)
      out << "region-check uninstantiated: " << name << '\n';
  for (const auto &[reason, count] : reasons)
    out << "region-check unsupported: " << reason << ": " << count
        << " bodies\n";
  out << regionInternalErrors(report);
  return out.str();
}

std::string regionInternalErrors(const RegionCheckReport &report) {
  std::string out;
  const auto add = [&](const RegionBodyReport &body, std::string_view what) {
    out += "region-check internal error: " + body.name + ": ";
    out += what;
    out += '\n';
  };
  for (const RegionBodyReport &body : report.bodies) {
    if (body.verification)
      add(body, *body.verification);
    for (const auto &[reason, count] : body.unsupported)
      if (reason.starts_with(internalErrorReason))
        add(body, std::string_view(reason).substr(internalErrorReason.size()));
  }
  return out;
}

namespace {
std::mutex checkedMirMutex;
std::string checkedMir;
bool checkedMirWanted = false;
} // namespace

void keepCheckedMir() {
  const std::lock_guard lock(checkedMirMutex);
  checkedMirWanted = true;
}

std::string checkedMirText() {
  const std::lock_guard lock(checkedMirMutex);
  return checkedMir;
}

namespace {
std::string marked(std::string text, std::string_view mark) {
  constexpr std::string_view counted = "region-check ";
  for (std::size_t at = 0; (at = text.find(counted, at)) != std::string::npos;
       at += mark.size())
    text.replace(at, counted.size(), mark);
  return text;
}
} // namespace

std::string formatPastRefusal(const std::vector<Diagnostic> &overlooked,
                              const std::string &report) {
  std::ostringstream out;
  out << "region-check NOT JUDGED: refused today: "
      << overlooked.front().message << '\n';
  for (const Diagnostic &error : overlooked)
    out << "past-refusal overlooked " << error.code << " at line "
        << error.primary.line << ": " << error.message << '\n';
  return out.str() + marked(report, "past-refusal ");
}

namespace {
// Says all of it on one line: the build may accept the same program.
std::string refusal(const Diagnostic &error) {
  std::string text = "refused today: " + error.message + " " + error.code +
                     " at " + error.primary.source + ":" +
                     std::to_string(error.primary.line);
  for (const std::string &hint : error.hints)
    text += "; " + hint;
  for (const RelatedDiagnostic &related : error.related)
    text += "; " + related.span.source + ":" +
            std::to_string(related.span.line) + ": " + related.message;
  return text;
}

// The files outside the package that is compiled.
std::set<std::string> foreignFiles(const SourceGraph &graph) {
  std::set<std::string> foreign;
  const auto &units = graph.sourceUnits();
  const auto entry = std::ranges::find(units, true, &SourceUnit::entry);
  if (entry != units.end())
    for (const SourceUnit &unit : units)
      if (unit.role != entry->role ||
          unit.packageIdentity != entry->packageIdentity)
        foreign.insert(unit.path.string());
  return foreign;
}

} // namespace

std::string formatRegionCheck(const FrontendResult &result,
                              const RegionCheckReport *report, bool everyBody,
                              bool besideErrors) {
  // After an internal error nobody knows whether the check read the program's
  // real MIR. After an ordinary one, lowering marks what it left incomplete.
  const Diagnostic *internal = nullptr, *first = nullptr;
  for (const Diagnostic &diagnostic : result.diagnostics) {
    if (diagnostic.severity != DiagnosticSeverity::Error)
      continue;
    if (!first)
      first = &diagnostic;
    if (!internal && diagnostic.phase == DiagnosticPhase::Backend)
      internal = &diagnostic;
  }
  const std::set<std::string> foreign = foreignFiles(result.sourceGraph);
  std::string reason;
  if (internal)
    reason = "internal error: " + internal->message;
  else if (!report || !result.hirValid) // Or only an abandoned attempt did.
    reason = first ? refusal(*first) : "the analysis ended before the check";
  else if (report->bodies.empty() && report->skipped.contains("omitted"))
    reason = "every body that the program needs was left out";
  if (!reason.empty()) {
    std::string text = "region-check NOT JUDGED: " + reason + '\n';
    if (!besideErrors || !internal)
      return text;
    if (!report || !result.hirValid)
      return text + "beside-error NO MIR\n";
    // No line may look like one that a tool counts as a verdict.
    return text + marked(formatRegionReport(*report, everyBody, &result.sources,
                                            foreign),
                         "beside-error ");
  }
  return formatRegionReport(*report, everyBody, &result.sources, foreign);
}

bool regionCheckRequested() {
  return std::getenv("GTI_REGION_CHECK") != nullptr;
}

namespace {
bool hasWord(const std::string &setting, std::string_view word) {
  return (',' + setting + ',').find(',' + std::string(word) + ',') !=
         std::string::npos;
}

RegionRecordMode recordMode(const std::string &setting) {
  if (!hasWord(setting, "records"))
    return RegionRecordMode::Disabled;
  // New modes must explicitly opt into recording.
  std::string_view words = setting;
  for (;;) {
    const auto comma = words.find(',');
    const auto word = words.substr(0, comma);
    if (word != "all" && word != "records")
      return RegionRecordMode::CompareOnly;
    if (comma == std::string_view::npos)
      return RegionRecordMode::Store;
    words.remove_prefix(comma + 1);
  }
}
} // namespace

RegionRecordMode regionRecordMode() {
  const char *const setting = std::getenv("GTI_REGION_CHECK");
  return setting ? recordMode(setting) : RegionRecordMode::Disabled;
}

void printUnreachedTarget(std::string_view target) {
  if (regionCheckRequested())
    std::cerr << "region-check NOT JUDGED: the build stopped before target "
              << target << '\n';
}

struct BuildRegionCheck::State {
  std::string setting;
  // One analysis can lower a program again; the last MIR counts.
  std::optional<RegionCheckReport> report;
  std::string text;
  std::string dispatch;
  bool keepsText = false;
  std::vector<Diagnostic> overlooked;

  bool asks(std::string_view name) const { return hasWord(setting, name); }

  void inspect(FrontendOptions &options) {
    keepsText = [] {
      const std::lock_guard lock(checkedMirMutex);
      return checkedMirWanted;
    }();
    options.inspectMir = [this](RegionSchemeProvider &schemes,
                                const HirProgram &hir, const MirProgram &mir) {
      if (keepsText)
        text = MirPrinter().print(mir);
      const PhaseTimeScope timeScope("region-check");
      const UncountedWork uncounted;
      report = checkRegions(hir, mir, schemes, asks("records"));
      settleRegionBodies(hir, mir, schemes, *report);
      if (asks("dispatch"))
        dispatch =
            ProgramCheck(hir, mir, schemes, false, true).compareDispatch();
    };
  }

  std::set<std::string> print(const FrontendResult &result) {
    {
      const std::lock_guard lock(checkedMirMutex);
      checkedMir = std::move(text);
    }
    const RegionCheckReport *checked = report ? &*report : nullptr;
    std::string message =
        formatRegionCheck(result, checked, asks("all"), asks("beside-errors"));
    if (!overlooked.empty())
      message = formatPastRefusal(overlooked, message);
    std::cerr << message;
    const bool judged = !message.starts_with("region-check NOT JUDGED");
    if (judged && result.hirValid)
      std::cerr << dispatch;
    if (judged && !result.inspectionGap.empty())
      std::cerr
          << "region-check NOT JUDGED: what nothing calls or only a constant "
             "runs: "
          << result.inspectionGap << '\n';
    return accountedRegionBodies(judged && result.hirValid ? checked : nullptr);
  }
};

BuildRegionCheck::BuildRegionCheck() = default;
BuildRegionCheck::~BuildRegionCheck() = default;

bool BuildRegionCheck::attach(FrontendOptions &options) {
  const char *requested = std::getenv("GTI_REGION_CHECK");
  if (!requested)
    return false;
  auto made = std::make_unique<State>();
  made->setting = requested;
  // An analysis that overlooks errors says nothing about the program.
  if (made->asks("second") || made->asks("past-refusals"))
    return false;
  state = std::move(made);
  state->inspect(options);
  options.inspectionOnly = false;
  return true;
}

std::set<std::string> BuildRegionCheck::print(const FrontendResult &result) {
  return state->print(result);
}

void BuildRegionCheck::record(FrontendResult &result, bool part) {
  if (state->asks("records") && state->report && result.hirValid)
    std::cerr << recordRegionRows(result, *state->report, part,
                                  recordMode(state->setting));
}

std::optional<std::set<std::string>> printRegionCheck(
    FrontendOptions options,
    const std::function<FrontendResult(const FrontendOptions &)> &analyze) {
  const char *requested = std::getenv("GTI_REGION_CHECK");
  if (!requested)
    return std::nullopt;
  options.rawPointerAudit = RawPointerAuditMode::Off;
  options.retainBodyQueryContext = false;
  options.deferPreambleBuild = false;
  options.progress = nullptr;
  options.workMetrics = nullptr;
  options.cache = nullptr;
  options.instanceCache = nullptr;
  options.mirVerificationCache = nullptr;
  options.hirExpressions = nullptr;
  options.bodyStore = nullptr;
  options.preambleCache = nullptr;
  // Only the library's bodies that an artifact reaches are lowered for it, so
  // only they are judged. A plain check lowers and judges every body.
  if (options.lowerLibraryReachableOnly)
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
  BuildRegionCheck::State state;
  state.setting = requested;
  state.inspect(options);
  // Rows are compared with those of a build's own analysis.
  if (state.asks("records"))
    options.inspectionOnly = false;
  if (state.asks("past-refusals"))
    options.overlook = [&](const Diagnostic &error) {
      static constexpr std::string_view replaced[] = {"GTI-S2017", "GTI-S2045",
                                                      "GTI-S2127"};
      if (error.severity != DiagnosticSeverity::Error ||
          error.phase != DiagnosticPhase::Semantics ||
          std::ranges::find(replaced, error.code) == std::end(replaced))
        return false;
      // One analysis can report an error again.
      if (std::ranges::none_of(state.overlooked, [&](const Diagnostic &known) {
            return known.code == error.code && known.message == error.message &&
                   known.primary == error.primary;
          }))
        state.overlooked.push_back(error);
      return true;
    };
  const UncountedWork uncounted;
  FrontendResult checked = analyze(options);
  std::set<std::string> judged = state.print(checked);
  if (state.asks("records") && state.report && checked.hirValid)
    std::cerr << recordRegionRows(checked, *state.report, false,
                                  RegionRecordMode::CompareOnly);
  return judged;
}

} // namespace lang
