#include "../native_region_proof_support.h"
// Checks every body of a program and finds the relations signatures do not
// write (RFC 0021 LC-7).
//
// A body's result depends on its callees' inferred relations, so callees come
// first and a body is checked again when a callee's relations grow. They only
// grow and a signature has finitely many slots, so this ends at the least
// fixed point. What a body publishes stays published also if a later judgment
// no longer finds it: asking a caller for more than is needed is safe.

#include "body.h"
#include "globals.h"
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
#include <iostream>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>

namespace lang {
namespace regions {
// The ranges of the numbers that a body sees next to those of its signature:
// written here without a lifetime, bound by a signature inside a type
// parameter, written in a type, and not known.
static_assert(firstUnwritten < unwrittenRegion / 2);
static_assert(!isLost(unwrittenRegion / 2) && !isLost(unwrittenRegion) &&
              !isLost(firstUnwritten) && !isLost(staticRegion) &&
              !isLost(boundRegion));
// `region_intrinsic_flow.cpp` counts down from here.
static_assert(lastLostRegion < 0x7fffffffu);
} // namespace regions

namespace {

// A parameter, or a variable that no block or loop of the body encloses.
bool endsWithFunction(const HirBody &body, HirBindingId id) {
  for (const HirBinding &binding : body.bindings)
    if (binding.id == id && binding.parameter)
      return true;
  return std::ranges::any_of(body.roots, [&](HirStatementId root) {
    const HirStatement *statement = body.findStatement(root);
    return statement && statement->binding == id;
  });
}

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
                           step.kind == Projection::Kind::UnionMember ||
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
    add(region.variable, region.universal, region.writable, region.observe);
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
    add(loan.region, loan.issued, loan.exclusive, loan.local, loan.observe);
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
               const NativeConstantCoverage *constantCoverage = nullptr,
               RegionProgram judged = RegionProgram::Whole, bool staged = false)
      : hir(hir), program(program), schemes(schemes), digests(digests),
        constantCoverage(constantCoverage), judged(judged),
        closedCalls(hir, program, staged, judged == RegionProgram::Part),
        types(program, schemes, digests),
        writtenTypes(
            WrittenTypes::find({schemes.declarations(), hir, program.target()},
                               schemes.keptWrittenTypes())) {
    types.staged = staged;
    for (const MirBodyAddress &address : program.incompleteBodies())
      incomplete.insert(findMirBody(program, address));
    initializing = findInitializing();
  }

  RegionCheckReport run(GlobalEffectsTable *comparison = nullptr,
                        std::string_view unit = {}) {
    const auto omitted = [](const auto &instances) {
      return std::ranges::any_of(
          instances, [](const auto &one) { return one.bodyOmitted; });
    };
    compiledElsewhere = omitted(hir.functionInstances()) ||
                        omitted(hir.constructorInstances()) ||
                        omitted(hir.destructorInstances());
    order = calleesFirst();
    assumeCreationNeeds();
    std::deque<Key> pending(order.begin(), order.end());
    std::set<Key> queued(order.begin(), order.end());
    for (;;) {
      while (!pending.empty()) {
        const Key key = pending.front();
        pending.pop_front();
        queued.erase(key);
        RegionBodyReport &report = reports[key];
        const InferredRelations before = report.inferred;
        const bool lent = lending.contains(key);
        check(key, report);
        const bool binds = bindCallables(key, report);
        if (binds)
          check(key, report);
        const bool any = updateForAny(key, report);
        for (const Key &maker : updateCreation(key))
          if (queued.insert(maker).second)
            pending.push_back(maker);
        if (!binds && !any && report.inferred == before &&
            lent == lending.contains(key))
          continue;
        const auto revisit = [&](const Key &changed) {
          for (const Key &caller : callers[changed])
            if (queued.insert(caller).second)
              pending.push_back(caller);
        };
        publish(key, report.inferred);
        revisit(key);
        // Whoever calls through a base calls this body too.
        if (!report.inferred.empty() && dispatched(key))
          if (const auto bases = dispatchNeeds(
                  program, types, *program.findFunctionInstance(key.second),
                  report.inferred))
            for (const DispatchedNeeds &base : *bases)
              if (publish({MirBodyKind::Function, base.method}, base.needs))
                revisit({MirBodyKind::Function, base.method});
      }
      auto refreshed =
          programGlobalEffects(hir, program, localGlobals, &closedCalls);
      if (refreshed == globalRows)
        break;
      globalRows = std::move(refreshed);
      // Only ambient borrowers need another solve for a changed effect closure.
      // Their inferred lifetime changes use the ordinary caller worklist above.
      for (const Key &key : globalCandidates)
        if (queued.insert(key).second)
          pending.push_back(key);
      if (pending.empty())
        break;
    }
    confirmSettled();
    confirmGlobalRows();
    confirmCreationNeeds();
    std::vector<Key> listed = order;
    checkOverrides(listed);
    doubtCallers();
    // Suggestions retry bodies with hypothetical lifetime contracts. Freeze
    // program dependencies before a trial can reuse the last consumer.
    RegionCheckReport result;
    if (digests)
      result.classQueries = types.classQueries();
    suggest();
    confirmAccepted();
    for (auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Accepted) {
        // With what the overrides that a call can reach ask for.
        const auto asked = inferred.find(key);
        const auto signature = signatures.find(key);
        report.row = determinedRegionRelations(
            signature == signatures.end() || !signature->second
                ? std::string()
                : numbering(*signature->second),
            asked == inferred.end() ? report.inferred : asked->second,
            lending.contains(key));
        if (const auto found = globalRows.find(key); found != globalRows.end())
          report.row.globals = found->second;
      }
    if (judged == RegionProgram::Part)
      result.openQuestions = openQuestions();
    explainGlobals();
    for (const Key &key : listed) {
      blameCallable(reports.at(key));
      result.bodies.push_back(std::move(reports.at(key)));
    }
    countBodies(result);
    countMissingConstants(result);
    nameUninstantiated(result);
    // An empty override is listed only for its signature.
    if (listed.size() != order.size())
      result.skipped["empty"] -= listed.size() - order.size();
    if (comparison) {
      settleRegionBodies(hir, program, schemes, result, digests);
      *comparison = compareCallbacks(result, unit);
    }
    return result;
  }

private:
  const HirProgram &hir;
  const MirProgram &program;
  RegionSchemeProvider &schemes;
  const bool digests;
  const NativeConstantCoverage *constantCoverage;
  const RegionProgram judged;
  const ClosedCalls closedCalls;
  TypeTable types;
  InferredTable inferred;
  // Adds to what callers of `key` provide. Overrides add to their bases, so
  // nothing may be taken back here.
  bool publish(const Key &key, const InferredRelations &needs) {
    InferredRelations &known = inferred[key];
    const std::size_t before = known.size();
    for (const auto &need : needs)
      if (std::ranges::find(known, need) == known.end())
        known.push_back(need);
    return known.size() != before;
  }
  // Whether the program calls bodies that were judged without the overrides
  // that exist here.
  bool compiledElsewhere = false;
  GlobalEffectsTable localGlobals;
  GlobalEffectsTable globalRows;
  std::set<Key> globalCandidates;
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
  // The same, by the body that makes them.
  std::map<Key, std::set<HirLambdaId>> madeIn;
  std::vector<Key> order;
  std::map<Key, RegionBodyReport> reports;
  // Bodies whose callers may have to provide something.
  std::set<Key> relating;
  std::map<Key, const SignatureShape *> signatures;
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

  // `upcast_shared<T, M<F>>` needs what is in `F` to be `static`, as nobody can
  // see it later. A callable in it that is for any lifetime meets that, but
  // then the body has one too, and not one for `static`. So the body is judged
  // with that as well, and a caller has either all or none of them
  // (`applySignature`). True if the answer changed. A body that lost it once
  // does not get it back, so that bodies which call each other settle.
  bool updateForAny(const Key &key, const RegionBodyReport &report) {
    const auto signature = signatures.find(key);
    const bool had = types.alsoForAny(key);
    bool any = report.verdict == RegionVerdict::Accepted &&
               signature != signatures.end() && signature->second &&
               signature->second->passesCallables &&
               !types.bindsCallables(key.first, key.second) &&
               !notForAny.contains(key) &&
               std::ranges::any_of(signature->second->generic,
                                   [&](const Region number) {
                                     return isNeeded(&report.inferred, number);
                                   });
    if (any) {
      types.bindCallables(key.first, key.second);
      const GeneratedBody generated =
          generateInOtherShape(key, *signature->second);
      types.unbindCallables(key.first, key.second);
      const std::map<Region, std::size_t> known =
          positionsIn(generated, *signature->second);
      const Solution solution = solve(generated.problem);
      any = generated.unsupported.empty() && solution.conflicts.empty() &&
            !verifySolution(generated.problem, solution) &&
            generated.signature &&
            std::ranges::all_of(
                solution.missing, [&](const MissingRelation &missing) {
                  const auto longer = known.find(missing.longer);
                  const auto shorter = known.find(missing.shorter);
                  // Callers provide this one already.
                  return longer != known.end() && shorter != known.end() &&
                         std::ranges::find(
                             report.inferred,
                             std::pair{longer->second, shorter->second}) !=
                             report.inferred.end();
                });
      for (const HirClassInstanceId object : generated.created)
        creators[object].insert(key);
    }
    if (any == had)
      return false;
    if (had)
      notForAny.insert(key);
    types.setAlsoForAny(key, any);
    return true;
  }
  std::set<Key> notForAny;

  // A body whose signature now numbers other lifetimes than `known`, where its
  // callables are for any lifetime in one of the two only. What the body asks
  // of its callers has the numbers of `known`. A call of itself has to get it
  // with those of the shape that it is judged for: the same number can be
  // another lifetime there, or none.
  GeneratedBody generateInOtherShape(const Key &key,
                                     const SignatureShape &known) {
    const auto generate = [&](const InferredTable &needs) {
      return generateBody(hir, program, types,
                          {.kind = key.first, .owner = key.second}, needs,
                          lending, sourceBody(key), writesOf(key));
    };
    const auto own = inferred.find(key);
    if (own == inferred.end() || own->second.empty())
      return generate(inferred);
    const InferredRelations asked = own->second;
    InferredTable needs = inferred;
    needs.erase(key);
    GeneratedBody generated = generate(needs);
    if (!generated.withoutNeeds.contains(key))
      return generated;
    auto renumbered = generated.signature
                          ? renumberedNeeds(asked, known, *generated.signature)
                          : std::nullopt;
    if (!renumbered) {
      ++generated.unsupported[std::string(internalErrorReason) +
                              "a body that calls itself with needs that its "
                              "other signature cannot say"];
      return generated;
    }
    needs.insert_or_assign(key, std::move(*renumbered));
    return generate(needs);
  }

  // `needs` with the numbers of `to` instead of those of `from`, slot by slot.
  // One about a callable that `to` has for any lifetime is met by that, as for
  // every caller that has such a callable (`applySignature`). Null where a slot
  // does not say what a number has become.
  static std::optional<InferredRelations>
  renumberedNeeds(const InferredRelations &needs, const SignatureShape &from,
                  const SignatureShape &to) {
    std::map<std::size_t, std::size_t> numbers{
        {staticSlotPosition, staticSlotPosition}};
    std::set<std::size_t> any;
    bool same = from.receiver.has_value() == to.receiver.has_value() &&
                from.result.has_value() == to.result.has_value() &&
                from.parameters.size() == to.parameters.size();
    const auto match = [&](const Typed &one, const Typed &other) {
      same = same && one.regions.size() == other.regions.size();
      for (std::size_t i = 0; same && i < one.regions.size(); ++i) {
        const Region before = one.regions[i];
        const Region after = other.regions[i];
        if (before == boundRegion)
          continue;
        if (before == staticRegion || after == staticRegion)
          same = before == after;
        else if (after == boundRegion)
          any.insert(before - 1);
        else
          same =
              numbers.emplace(before - 1, after - 1).first->second == after - 1;
      }
    };
    if (same && from.receiver)
      match(*from.receiver, *to.receiver);
    for (std::size_t i = 0; same && i < from.parameters.size(); ++i)
      match(from.parameters[i], to.parameters[i]);
    if (same && from.result)
      match(*from.result, *to.result);
    if (!same)
      return std::nullopt;
    InferredRelations result;
    for (const auto &[longer, shorter] : needs) {
      const auto first = numbers.find(longer);
      const auto second = numbers.find(shorter);
      if (first != numbers.end() && second != numbers.end())
        result.emplace_back(first->second, second->second);
      else if ((first == numbers.end() && !any.contains(longer)) ||
               (second == numbers.end() && !any.contains(shorter)))
        return std::nullopt;
    }
    return result;
  }

  // The position in `shape` of each lifetime that callers of a body name, where
  // the body was generated for another shape of the same signature: one with
  // callables for any lifetime, which are not numbered.
  static std::map<Region, std::size_t>
  positionsIn(const GeneratedBody &generated, const SignatureShape &shape) {
    std::map<std::size_t, std::size_t> renumbered;
    const auto match = [&](const Typed &from, const Typed &to) {
      if (from.regions.size() != to.regions.size())
        return;
      for (std::size_t i = 0; i < from.regions.size(); ++i)
        if (from.regions[i] != boundRegion && from.regions[i] != staticRegion &&
            to.regions[i] != boundRegion && to.regions[i] != staticRegion)
          renumbered.emplace(from.regions[i] - 1, to.regions[i] - 1);
    };
    std::map<Region, std::size_t> result{{staticRegion, staticSlotPosition}};
    if (!generated.signature)
      return result;
    const SignatureShape &own = *generated.signature;
    if (own.receiver && shape.receiver)
      match(*own.receiver, *shape.receiver);
    if (own.parameters.size() == shape.parameters.size())
      for (std::size_t i = 0; i < own.parameters.size(); ++i)
        match(own.parameters[i], shape.parameters[i]);
    if (own.result && shape.result)
      match(*own.result, *shape.result);
    for (const auto &[region, position] : generated.positionOf)
      if (const auto found = renumbered.find(position);
          found != renumbered.end())
        result.emplace(region, found->second);
    return result;
  }

  // The bodies that make an object of each class.
  std::map<HirClassInstanceId, std::set<Key>> creators;

  // The object of a virtual method, whose slots are positions of `shape`, and
  // `boundRegion` where the method takes a callable for any lifetime.
  Typed objectOf(const SignatureShape &shape) {
    return shape.receiver->type.kind == SemanticType::Kind::Reference
               ? types.referent(*shape.receiver)
               : *shape.receiver;
  }
  std::set<std::size_t> anySlots(const Key &key) {
    std::set<std::size_t> any;
    const SignatureShape *const shape = key.first == MirBodyKind::Destructor
                                            ? destructorShape(key)
                                            : methodShape(key);
    if (!shape || !shape->receiver)
      return any;
    const Typed object = objectOf(*shape);
    for (std::size_t i = 0; i < object.regions.size(); ++i)
      if (object.regions[i] == boundRegion)
        any.insert(i);
    return any;
  }

  // Nothing is known of a virtual method or a destructor without its body here.
  void assumeCreationNeeds() {
    for (const MirDestructorInstance &destructor :
         program.destructorInstances()) {
      const Key key{MirBodyKind::Destructor, destructor.id};
      const HirDestructorInstance *const source =
          hir.findDestructorInstance(destructor.id);
      if (callees.contains(key) ||
          (source && !source->bodyOmitted &&
           destructor.definitionKind == MirDefinitionKind::Source))
        continue;
      if (auto any = anySlots(key); !any.empty())
        types.setCreationNeeds(key, {.any = std::move(any)});
    }
    for (const MirFunctionInstance &method : program.functionInstances()) {
      const Key key{MirBodyKind::Function, method.id};
      if (!dispatched(key) || method.pureVirtual || callees.contains(key))
        continue;
      const HirFunctionInstance *const source =
          hir.findFunctionInstance(method.id);
      if (source && !source->bodyOmitted &&
          method.definitionKind == MirDefinitionKind::Source)
        continue;
      if (auto any = anySlots(key); !any.empty())
        types.setCreationNeeds(key, {.any = std::move(any)});
    }
  }

  // A body with the callables in its object as they were made, and the slot of
  // the object behind each position of the signature.
  std::pair<GeneratedBody, std::map<std::size_t, std::size_t>>
  generateAsCreated(const Key &key) {
    // Null only without a class, which has no lifetimes to ask for.
    const SignatureShape *const known = key.first == MirBodyKind::Destructor
                                            ? destructorShape(key)
                                            : methodShape(key);
    types.setAsCreated(key);
    GeneratedBody generated =
        known ? generateInOtherShape(key, *known) : GeneratedBody{};
    if (!known)
      ++generated.unsupported["an object without its class"];
    std::map<std::size_t, std::size_t> slots;
    if (generated.signature && generated.signature->receiver) {
      const Typed object = objectOf(*generated.signature);
      for (std::size_t i = 0; i < object.regions.size(); ++i)
        if (object.regions[i] != staticRegion &&
            object.regions[i] != boundRegion)
          slots.emplace(object.regions[i] - 1, i);
    }
    types.setAsCreated(std::nullopt);
    return {std::move(generated), std::move(slots)};
  }

  void failed(const Key &key, const char *what) {
    RegionBodyReport &report = reports.at(key);
    // A fault of the check and not of the program.
    ++report.unsupported[std::string(internalErrorReason) + what];
    report.verdict = RegionVerdict::Unsupported;
  }

  // What was derived for the objects of a class is enough for this body: with
  // it, and with nothing else about the object, the body has no error. A body
  // that needs any lifetime was judged with that already.
  void confirmCreationNeeds() {
    for (const auto &[key, needs] : creationNeeds) {
      if (!needs.any.empty())
        continue;
      auto [generated, slots] = generateAsCreated(key);
      std::map<std::size_t, Region> regionAt;
      for (const auto &[region, position] : generated.positionOf)
        if (const auto slot = slots.find(position); slot != slots.end())
          regionAt.emplace(slot->second, region);
      regionAt.emplace(staticSlotPosition, staticRegion);
      for (const auto &[longer, shorter] : needs.outlives)
        if (regionAt.contains(longer) && regionAt.contains(shorter))
          generated.problem.known.emplace_back(regionAt.at(longer),
                                               regionAt.at(shorter));
      const Solution solution = solve(generated.problem);
      if (!generated.unsupported.empty() || !solution.conflicts.empty() ||
          !solution.missing.empty() ||
          verifySolution(generated.problem, solution))
        failed(key, "needs of an object that are not enough for it");
    }
  }

  // Some rules here decide about more than one body, so no single problem and
  // no verification of a solution covers them: who is judged again, whose
  // global effects reach whom, and who depends on a body without an answer.
  // Each has one pass below that looks only at the result, and that can only
  // refuse.

  // The fixed point is one: judging any body again changes nothing that
  // another body reads. The lists of who has to be judged again are not used,
  // so this finds what they forget.
  void confirmSettled() {
    for (const Key &key : order) {
      RegionBodyReport again = reports.at(key);
      const bool lent = lending.contains(key);
      const bool kept = keeping.contains(key);
      const auto effects = localGlobals[key];
      check(key, again);
      const auto known = inferred.find(key);
      const bool published =
          std::ranges::all_of(again.inferred, [&](const auto &need) {
            return known != inferred.end() &&
                   std::ranges::find(known->second, need) !=
                       known->second.end();
          });
      if (again.verdict == RegionVerdict::Accepted)
        acceptedTwice.insert(key);
      const auto needOf = [&] {
        const auto found = creationNeeds.find(key);
        return found == creationNeeds.end() ? TypeTable::CreationNeeds{}
                                            : found->second;
      };
      const auto needs = needOf();
      updateCreation(key);
      if (updateForAny(key, again) ||
          again.verdict != reports.at(key).verdict || !published ||
          lent != lending.contains(key) || kept != keeping.contains(key) ||
          effects != localGlobals[key] || needs != needOf() ||
          !askedOfBases(key, again.inferred))
        failed(key, "a judgment that had not settled");
    }
  }
  std::set<Key> acceptedTwice;

  // How often files that are not here could change an answer. They can have
  // code that a call runs without naming it, an override that asks its callers
  // for something, and a class behind an owner of its base.
  std::size_t openQuestions() {
    std::size_t open = types.answeredByDerived();
    for (const auto &[key, report] : reports)
      open += report.leftToProgram;
    for (const MirBodyAddress &address : enumerateMirBodyAddresses(program))
      if (const MirBody *body = findMirBody(program, address))
        for (const MirBlock &block : body->blocks)
          for (const MirInstruction &one : block.instructions) {
            if (one.tombstone || one.dispatch == CallDispatch::Static ||
                !one.functionTarget)
              continue;
            const SignatureShape *const shape =
                methodShape({MirBodyKind::Function, *one.functionTarget});
            if (!shape || shape->mayBeDoubted())
              ++open;
          }
    return open;
  }

  // Whoever calls the method that this one overrides is asked for its needs.
  bool askedOfBases(const Key &key, const InferredRelations &needs) {
    if (needs.empty() || !dispatched(key))
      return true;
    const auto bases = dispatchNeeds(
        program, types, *program.findFunctionInstance(key.second), needs);
    // What cannot be asked is an error of the override (`checkOverrides`).
    return !bases || std::ranges::all_of(*bases, [&](const auto &base) {
      const auto asked = inferred.find({MirBodyKind::Function, base.method});
      return std::ranges::all_of(base.needs, [&](const auto &need) {
        return asked != inferred.end() &&
               std::ranges::find(asked->second, need) != asked->second.end();
      });
    });
  }

  // Each row of global effects has those of its own body and of all it calls.
  void confirmGlobalRows() {
    for (const Key &key : unsettledGlobalEffects(hir, program, localGlobals,
                                                 globalRows, &closedCalls))
      if (reports.contains(key))
        failed(key, "global effects that leave out a call");
  }

  // An accepted body was accepted by both judgments, and calls no body whose
  // needs are still unknown.
  void confirmAccepted() {
    std::map<FunctionId, std::vector<Key>> overrides;
    for (const MirFunctionInstance &function : program.functionInstances())
      for (const FunctionId root : function.virtualRoots)
        overrides[root].emplace_back(MirBodyKind::Function, function.id);
    const auto unknown = [&](const Key &key) {
      if (!relating.contains(key))
        return false;
      if (const auto known = reports.find(key); known != reports.end())
        return known->second.verdict == RegionVerdict::Unsupported;
      const HirFunctionInstance *const source =
          key.first == MirBodyKind::Function
              ? hir.findFunctionInstance(key.second)
              : nullptr;
      const RegionRelations *const row =
          program.regionRelations({.kind = key.first, .owner = key.second});
      return source && source->bodyOmitted && !source->virtualRoots.empty() &&
             !(row && row->determined && row->pairs.empty());
    };
    std::vector<std::pair<Key, const char *>> wrong;
    for (const auto &[key, report] : reports) {
      if (report.verdict != RegionVerdict::Accepted)
        continue;
      if (!acceptedTwice.contains(key))
        wrong.emplace_back(key, "a refusal that was taken back");
      const auto called = callees.find(key);
      if (called == callees.end())
        continue;
      if (std::ranges::any_of(called->second, [&](const Key &callee) {
            if (unknown(callee))
              return true;
            const MirFunctionInstance *const method =
                callee.first == MirBodyKind::Function
                    ? program.findFunctionInstance(callee.second)
                    : nullptr;
            return method &&
                   std::ranges::any_of(
                       method->virtualRoots, [&](const FunctionId root) {
                         return std::ranges::any_of(overrides[root], unknown);
                       });
          }))
        wrong.emplace_back(key, "a call of a body whose needs are unknown");
    }
    for (const auto &[key, what] : wrong)
      failed(key, what);
  }

  // Judges a virtual method once more, without taking the callables in its
  // object for any lifetime. What is missing then is what the object needs.
  // Returns the bodies that must be judged again.
  std::set<Key> updateCreation(const Key &key) {
    if (!dispatched(key) && key.first != MirBodyKind::Destructor)
      return {};
    const std::set<std::size_t> any = anySlots(key);
    if (any.empty())
      return {};
    TypeTable::CreationNeeds &known = creationNeeds[key];
    TypeTable::CreationNeeds needs = known;
    types.observeClasses(key);
    const auto [generated, slots] = generateAsCreated(key);
    const Solution solution = solve(generated.problem);
    const auto slotOf = [&](Region region) -> std::optional<std::size_t> {
      if (region == staticRegion)
        return staticSlotPosition;
      const auto position = generated.positionOf.find(region);
      if (position == generated.positionOf.end())
        return std::nullopt;
      const auto slot = slots.find(position->second);
      return slot == slots.end() ? std::nullopt : std::optional(slot->second);
    };
    bool complete = generated.unsupported.empty() &&
                    solution.conflicts.empty() &&
                    !verifySolution(generated.problem, solution);
    for (const MissingRelation &missing : solution.missing) {
      const auto longer = slotOf(missing.longer);
      const auto shorter = slotOf(missing.shorter);
      if (longer && shorter && *longer != staticSlotPosition)
        needs.outlives.emplace(*longer, *shorter);
      else
        complete = false;
    }
    if (!complete)
      needs.any.insert(any.begin(), any.end());
    if (needs == known)
      return {};
    known = needs;
    types.setCreationNeeds(key, std::move(needs));
    const auto owner = types.ownerOf(key);
    return owner ? creators[*owner] : std::set<Key>{};
  }
  std::map<Key, TypeTable::CreationNeeds> creationNeeds;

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

  // A signature leaves relations between its unwritten lifetimes to its body.
  // Those of an unsupported body are not known, so a caller without errors is
  // not accepted. One with errors stays rejected if one of them stands whatever
  // the callee needs. Callers of a signature that leaves nothing open
  // (`relating`) keep their verdict.
  // Only rejected bodies with a receiver tie need an alternate diagnostic
  // proof. Keep the exact final problem, including all rank decisions.
  struct DiagnosticProblem {
    GeneratedBody body;
    std::vector<std::pair<LoanIndex, std::uint32_t>> conflicts;
  };
  std::map<Key, DiagnosticProblem> diagnosticProblems;

  void doubtCallers() {
    // A call through a base may run any override of the method.
    std::map<FunctionId, std::vector<Key>> dispatchedFrom;
    for (const MirFunctionInstance &function : program.functionInstances())
      for (const FunctionId root : function.virtualRoots)
        dispatchedFrom[root].emplace_back(MirBodyKind::Function, function.id);
    std::set<Key> uncertainTargets;
    std::vector<Key> doubted;
    for (const auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Unsupported)
        doubted.push_back(key);
    // A missing definition has no report of its own. A provisional
    // rejection may disappear below, so visit its callers before deriving
    // upper bounds or deciding which inferred rows are determined.
    for (const auto &[key, problem] : diagnosticProblems)
      if (std::ranges::any_of(
              problem.body.invocationTies, [&](const auto &tie) {
                return problem.body.missingNeeds.contains(tie.second);
              }))
        doubted.push_back(key);
    // Callers through a base cannot see what an override compiled elsewhere
    // asks for.
    if (compiledElsewhere)
      for (const MirFunctionInstance &function : program.functionInstances()) {
        const HirFunctionInstance *const source =
            hir.findFunctionInstance(function.id);
        const RegionRelations *const row = program.regionRelations(
            {.kind = MirBodyKind::Function, .owner = function.id});
        if (function.virtualRoots.empty() || !source || !source->bodyOmitted ||
            (row && row->determined && row->pairs.empty()))
          continue;
        const Key key{MirBodyKind::Function, function.id};
        relating.insert(key);
        doubted.push_back(key);
      }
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
      uncertainTargets.insert(called.begin(), called.end());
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
    // Any override of an uncertain one's root can be what a call runs.
    for (const Key &key : uncertainTargets)
      if (dispatched(key))
        if (const SignatureShape *const shape = methodShape(key))
          needs.insert_or_assign(key, shape->everyNeed());
    for (const Key &key : seen)
      if (const auto known = reports.find(key);
          known != reports.end() &&
          known->second.verdict == RegionVerdict::Rejected) {
        keepCertainErrors(key, needs, uncertainTargets);
        diagnosticProblems.erase(key);
      }
    diagnosticProblems.clear();
  }

  const SignatureShape *methodShape(const Key &key) {
    const MirFunctionInstance &method =
        *program.findFunctionInstance(key.second);
    const MirClassInstance *const owner =
        method.owner ? program.findClassInstance(*method.owner) : nullptr;
    return types.signature({SchemeOwner::Kind::Function, method.declaration},
                           MirBodyKind::Function, method.id,
                           owner ? &owner->type : nullptr, method.typeArguments,
                           method.parameterTypes, &method.returnType);
  }

  const SignatureShape *destructorShape(const Key &key) {
    const MirClassInstance *const owner = program.findClassInstance(
        program.findDestructorInstance(key.second)->owner);
    return owner ? types.signature(
                       {SchemeOwner::Kind::Destructor, owner->declaration},
                       MirBodyKind::Destructor, key.second, &owner->type, {},
                       {}, nullptr)
                 : nullptr;
  }

  void keepCertainErrors(const Key &key, const InferredTable &needs,
                         const std::set<Key> &uncertainTargets) {
    RegionBodyReport &report = reports.at(key);
    const auto known = errorRelations.find(key);
    if (known == errorRelations.end())
      return;
    const auto &about = known->second;
    const bool relations = std::ranges::any_of(
        about, [](const auto &item) { return item.has_value(); });
    const auto provable =
        relations ? mostProvable(key, needs) : std::set<Relation>{};
    // This second solve can only withdraw a rejection. It never feeds
    // inference, lends, stored rows, or an accepted verdict. Freeze the
    // original classification of callable slots and all other constraints.
    DiagnosticProblem *trial = nullptr;
    std::optional<Solution> independent;
    if (auto it = diagnosticProblems.find(key);
        it != diagnosticProblems.end()) {
      auto &body = it->second.body;
      auto &flows = body.problem.flows;
      auto tie = body.invocationTies.begin();
      std::size_t out = 0;
      for (std::size_t i = 0; i < flows.size(); ++i) {
        if (tie != body.invocationTies.end() && tie->first == i) {
          const Key target = (tie++)->second;
          if (uncertainTargets.contains(target) ||
              body.missingNeeds.contains(target))
            continue;
        }
        flows[out] = flows[i];
        body.flows[out++] = body.flows[i];
      }
      if (out < flows.size()) {
        flows.resize(out);
        body.flows.resize(out);
        trial = &it->second;
        independent = solve(body.problem);
        if (auto wrong = verifySolution(body.problem, *independent)) {
          report.verification = std::move(wrong);
          independent.reset();
        }
        uncertainEdits.insert(key);
      }
    }
    if (!trial && !relations)
      return;
    std::map<Relation, const MissingRelation *> missing;
    std::map<std::pair<LoanIndex, std::uint32_t>, const Conflict *> conflicts;
    if (independent) {
      for (const auto &m : independent->missing)
        missing.emplace(Relation{m.longer, m.shorter}, &m);
      for (const auto &c : independent->conflicts)
        conflicts.emplace(std::pair{c.loan, c.access}, &c);
    }
    std::vector<RegionCheckError> certain;
    for (std::size_t i = 0; i < report.errors.size(); ++i) {
      auto &error = report.errors[i];
      if (i < about.size()) {
        if (about[i] && provable.contains(*about[i]))
          continue;
        if (trial) {
          if (!independent)
            continue;
          if (about[i]) {
            const auto found = missing.find(*about[i]);
            if (found == missing.end())
              continue;
            RegionBodyReport rebuilt;
            relationError(key, trial->body, *found->second, rebuilt);
            error = std::move(rebuilt.errors.back());
          } else {
            const auto found = conflicts.find(trial->conflicts.at(i));
            if (found == conflicts.end())
              continue;
            error.kind = kindOf(trial->body, *found->second);
            error.path = explain(key, trial->body, found->second->path);
          }
        }
      }
      certain.push_back(std::move(error));
    }
    if (certain.size() != report.errors.size())
      uncertainEdits.insert(key);
    report.errors = std::move(certain);
    if (!report.errors.empty())
      return;
    report.verdict = RegionVerdict::Unsupported;
    report.inferred.clear();
    ++report.unsupported["a call of a body that is not covered"];
  }

  // An override's signature is judged whatever its body does.
  void checkOverrides(std::vector<Key> &listed) {
    for (const MirFunctionInstance &function : program.functionInstances()) {
      if (function.virtualRoots.empty())
        continue;
      const auto start = Clock::now();
      types.observeClasses({MirBodyKind::Function, function.id});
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
             .borrow = declarationOf({MirBodyKind::Function, missing.method}),
             .overriding = true,
             .returned = missing.returned});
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
      if (constantCoverage && constantCoverage->covers(one, schemes))
        continue;
      RegionBodyReport body;
      body.address.kind = MirBodyKind::Function;
      body.missingConstant = std::visit(
          [](const auto *source) { return tokenSpan(source->name()); },
          one.source);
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

  // Cleared once the effects on globals of a body without other reasons are
  // known.
  static constexpr std::string_view globalGuard =
      "a borrow of a mutable global";

  // Says for the reader where an answer about globals comes from. No verdict
  // depends on it.
  void explainGlobals() {
    std::optional<std::map<Key, Key>> sources;
    std::optional<CallbackSearch> search;
    for (auto &[key, report] : reports) {
      if (report.verdict == RegionVerdict::Unsupported &&
          report.unsupported.contains(std::string(globalGuard))) {
        if (!sources)
          sources =
              unknownEffectSources(hir, program, localGlobals, &closedCalls);
        if (const auto found = sources->find(key);
            found != sources->end() && found->second != key)
          report.unknownEffects = {.address = {.kind = found->second.first,
                                               .owner = found->second.second},
                                   .name = describe(found->second)};
      }
      if (report.verdict != RegionVerdict::Rejected)
        continue;
      for (RegionCheckError &error : report.errors) {
        if (error.access != RegionCheckError::Access::Callee ||
            error.global.empty())
          continue;
        if (!search)
          search.emplace(hir, program, localGlobals, closedCalls);
        for (const CallbackSearch::Call &call :
             search->find(key, error.instruction, error.global,
                          error.exclusiveBorrow, 3)) {
          const MirInstruction *const made =
              instructionOf(call.caller, call.instruction);
          const auto *const function =
              made && made->functionTarget
                  ? hir.findFunctionInstance(*made->functionTarget)
                  : nullptr;
          if (!function || !function->source)
            continue;
          error.callsBack.push_back(
              {.function = std::string(function->source->name().lexeme),
               .place = sourceOf(call.caller, call.instruction, true),
               .callback =
                   call.callback ? describe(*call.callback) : std::string(),
               .global = globalName(error.global)});
        }
      }
    }
  }

  std::string globalName(std::string_view identity) {
    const auto named = [&](const auto &rows) -> std::string {
      for (const auto &row : rows)
        if (row.source)
          if (const auto &storage = types.globalStorage(row.symbol, hir);
              storage && storage->identity == identity)
            return std::string(row.source->name().lexeme);
      return {};
    };
    std::string name = named(hir.threadLocalStorage());
    return name.empty() ? named(hir.programInitializationPlan().steps) : name;
  }

  const MirInstruction *instructionOf(const Key &key,
                                      MirInstructionId id) const {
    const MirBody *const body =
        findMirBody(program, {.kind = key.first, .owner = key.second});
    if (body)
      for (const MirBlock &block : body->blocks)
        for (const MirInstruction &one : block.instructions)
          if (one.id == id)
            return &one;
    return nullptr;
  }

  // Only for the reader of the finished report. Until then the body counts as
  // one that cannot be judged, and it is accepted at no time.
  static void blameCallable(RegionBodyReport &report) {
    if (report.verdict != RegionVerdict::Unsupported || report.verification ||
        !report.unsupported.contains(std::string(callableForOneLifetime)) ||
        std::ranges::any_of(report.unsupported, [](const auto &reason) {
          return reason.first != callableForOneLifetime &&
                 reason.first != globalGuard;
        }))
      return;
    report.unsupported.clear();
    report.verdict = RegionVerdict::Rejected;
    report.errors = {{.kind = callableForOneLifetimeKind,
                      .message = std::string(callableForOneLifetime),
                      .source = report.oneLifetimeCallable,
                      .borrow = report.oneLifetimeCallable}};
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
          if (instruction.constructorTarget)
            list.emplace_back(MirBodyKind::Constructor,
                              *instruction.constructorTarget);
          // What a function needs also counts where it becomes a callable.
          if (instruction.functionPointerFunctionTarget)
            list.emplace_back(MirBodyKind::Function,
                              *instruction.functionPointerFunctionTarget);
          if (instruction.functionPointerLambdaTarget)
            list.emplace_back(MirBodyKind::Lambda,
                              *instruction.functionPointerLambdaTarget);
          if (instruction.nativeCallbackAdapter)
            if (const auto *adapter = program.findNativeCallbackAdapter(
                    *instruction.nativeCallbackAdapter))
              list.emplace_back(MirBodyKind::Function, adapter->target);
          // Making a closure does not run it.
          if (instruction.lambdaTarget &&
              instruction.kind == MirInstructionKind::Call)
            list.emplace_back(MirBodyKind::Lambda, *instruction.lambdaTarget);
          else if (instruction.lambdaTarget) {
            makers[*instruction.lambdaTarget].push_back(key);
            madeIn[key].insert(*instruction.lambdaTarget);
          }
        }
      // Another thread calls these.
      for (const MirThreadTaskAdapter &task : program.threadTaskAdapters())
        if (task.sourceBody == address) {
          if (task.functionTarget)
            list.emplace_back(MirBodyKind::Function, *task.functionTarget);
          if (task.lambdaTarget)
            list.emplace_back(MirBodyKind::Lambda, *task.lambdaTarget);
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

  // A virtual method's own lifetimes follow its signature. What its class's
  // type arguments owe each other is for the caller, who chose them, as long
  // as every base that a call can go through names them too.
  bool asksThroughBase(const Key &key, const GeneratedBody &generated,
                       const MissingRelation &missing) {
    if (compiledElsewhere || !dispatched(key) ||
        !isArgument(generated, missing.longer) ||
        (missing.shorter != staticRegion &&
         !isArgument(generated, missing.shorter)))
      return false;
    return dispatchNeeds(program, types,
                         *program.findFunctionInstance(key.second),
                         {{generated.positionOf.at(missing.longer),
                           missing.shorter == staticRegion
                               ? staticSlotPosition
                               : generated.positionOf.at(missing.shorter)}})
        .has_value();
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
                return writtenPlace(expression);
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

  // The `await` whose waiting ends the block at a point.
  std::optional<SourceSpan> waitingAt(const Key &key, const MirBody &body,
                                      const GeneratedBody &generated,
                                      Point at) const {
    const HirBody *const source = writtenBody(key);
    const auto &blocks = generated.problem.blocks;
    for (std::size_t b = 0; source && b < blocks.size(); ++b) {
      if (at < blocks[b].first || blocks[b].last < at)
        continue;
      const MirBlock *const block = body.findBlock(generated.blocks[b]);
      const HirValue *const value =
          block ? source->findValue(block->terminator.hirValue) : nullptr;
      if (value && value->source)
        if (auto place = writtenPlace(*value->source))
          return place;
      return sourceAt(key, body, generated, b, at);
    }
    return std::nullopt;
  }

  // The variable that an instruction destroys, where it is declared.
  std::optional<SourceSpan> destroyedAt(const Key &key, const MirBody &body,
                                        MirInstructionId id) const {
    const HirBody *const source = writtenBody(key);
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &one : block.instructions) {
        if (one.id != id || one.kind != MirInstructionKind::Drop ||
            !one.destination || !source)
          continue;
        const MirPlace *const place = body.findPlace(*one.destination);
        if (place && place->root == MirPlaceRootKind::Binding)
          for (const HirBinding &binding : source->bindings)
            if (binding.id == place->binding && binding.variable &&
                !binding.variable->name().generated)
              return tokenSpan(binding.variable->name());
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

  std::vector<RegionCheckStep>
  explain(const Key &key, const GeneratedBody &generated,
          const std::vector<FlowIndex> &path) const {
    std::vector<RegionCheckStep> steps;
    for (const FlowIndex index : path) {
      const FlowOrigin &origin = generated.flows[index];
      if (steps.empty() || steps.back().instruction != origin.instruction ||
          steps.back().what != origin.what)
        steps.push_back({std::string(origin.what), origin.instruction,
                         sourceOf(key, origin.instruction)});
    }
    return steps;
  }

  // The ordinary worklist has converged. Recreate one body at a time with
  // its final inputs, before any ambient loan augmentation. No provisional
  // round, abandoned attempt or foreign solver result can supply a witness.
  GlobalEffectsTable compareCallbacks(const RegionCheckReport &report,
                                      std::string_view unit) {
    auto local = localGlobals;
    std::map<std::string, unsigned> counts;
    for (const auto &[key, name] : report.names)
      ++counts[name.instance];
    const auto field = [](std::string_view text) {
      return std::to_string(text.size()) + ":" + std::string(text);
    };
    for (auto &[key, row] : local) {
      if (!row.known)
        continue;
      const auto owner = report.names.find(key);
      if (unit.empty() || unit.find('\0') != unit.npos ||
          owner == report.names.end() || owner->second.instance.empty() ||
          counts.at(owner->second.instance) != 1 ||
          owner->second.coverage != RegionCheckReport::Name::Coverage::Judged ||
          owner->second.omitted) {
        row = {};
        continue;
      }
      if (!globalCandidates.contains(key))
        continue;
      const MirBodyAddress address{key.first, key.second};
      const auto *body = findMirBody(program, address);
      if (!body || incomplete.contains(body)) {
        row = {};
        continue;
      }
      const auto generated =
          generateBody(hir, program, types, address, inferred, lending,
                       sourceBody(key), writesOf(key));
      const auto solution = solve(generated.problem);
      if (verifySolution(generated.problem, solution) ||
          bodyGlobalEffects(generated, solution, types, hir) != row) {
        row = {};
        continue;
      }
      const auto prefix = field(unit) + field(owner->second.instance);
      std::map<MirInstructionId, std::string> sites;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions)
          if (!instruction.tombstone)
            sites.emplace(instruction.id,
                          prefix + std::to_string(sites.size()));
      const auto calls =
          bodyGlobalCallEffects(*body, hir, program, globalRows, &closedCalls);
      const auto extra = bodyGlobalCallbackObligations(
          generated, solution, calls, types, hir, *body, program, globalRows,
          sites, &closedCalls);
      if (!extra) {
        row = {};
        continue;
      }
      row.obligations.insert(row.obligations.end(), extra->obligations.begin(),
                             extra->obligations.end());
      row.invokesNativeCallbacks |= extra->invokesNativeCallbacks;
      row.invokesFunctionPointers |= extra->invokesFunctionPointers;
    }
    // Invocation families already reached their fixed point in globalRows.
    // Adding obligations cannot create new invocations. Propagate through
    // every caller, including recursive components with no ambient loans.
    return programGlobalEffects(hir, program, local, &closedCalls);
  }

  void check(const Key &key, RegionBodyReport &report) {
    types.observeClasses(key);
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    const MirBody &body = *findMirBody(program, address);
    if (report.rounds++ == 0) {
      report.address = address;
      report.name = describe(key);
      report.instructions = body.instructionCount();
    }
    report.errors.clear();
    report.leftToProgram = 0;
    diagnosticProblems.erase(key);
    uncertainEdits.erase(key);

    auto start = Clock::now();
    GeneratedBody generated =
        generateBody(hir, program, types, address, inferred, lending,
                     sourceBody(key), writesOf(key));
    report.generateMicroseconds += since(start);
    const Problem &problem = generated.problem;
    if (digests)
      report.constraints = digest(problem);
    report.points = problem.pointCount;
    report.regions = problem.regions.size();
    report.flows = problem.flows.size();
    report.loans = problem.loans.size();
    report.accesses = problem.accesses.size();
    report.unsupported = generated.unsupported;
    report.unsupportedAt.clear();
    for (const auto &[reason, instruction] : generated.unsupportedAt)
      if (auto place = sourceOf(key, instruction, true))
        report.unsupportedAt.emplace(reason, std::move(*place));
    report.oneLifetimeCallable =
        sourceOf(key, generated.oneLifetimeCallable, true);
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
    for (const HirClassInstanceId object : generated.created)
      creators[object].insert(key);
    if (problem.blocks.empty())
      ++report.unsupported["a body without code to follow"];

    start = Clock::now();
    Solution solution = solve(problem);
    report.solveMicroseconds += since(start);
    report.nodeVisits += solution.nodeVisits;
    start = Clock::now();
    report.verification = verifySolution(problem, solution);
    report.verifyMicroseconds += since(start);
    const bool onlyGlobalGuard =
        generated.unsupported.size() == 1 &&
        generated.unsupported.contains(std::string(globalGuard));
    localGlobals[key] = (generated.unsupported.empty() || onlyGlobalGuard) &&
                                !report.verification &&
                                !incomplete.contains(&body)
                            ? bodyGlobalEffects(generated, solution, types, hir)
                            : RegionGlobalEffects{};
    const bool ambientBorrow =
        std::ranges::any_of(problem.loans, [&](const Loan &loan) {
          return generated.globalRoots.contains(loan.place.root);
        });
    if (ambientBorrow) {
      globalCandidates.insert(key);
      const auto calls =
          bodyGlobalCallEffects(body, hir, program, globalRows, &closedCalls);
      if (localGlobals[key].known && !report.verification &&
          constrainGlobalBody(generated, solution, calls, types, hir)) {
        report.unsupported.erase(std::string(globalGuard));
        start = Clock::now();
        solution = solve(problem);
        report.solveMicroseconds += since(start);
        report.nodeVisits += solution.nodeVisits;
        start = Clock::now();
        report.verification = verifySolution(problem, solution);
        report.verifyMicroseconds += since(start);
        report.regions = problem.regions.size();
        report.flows = problem.flows.size();
        report.loans = problem.loans.size();
        report.accesses = problem.accesses.size();
        if (digests)
          report.constraints = digest(problem);
      }
    }

    for (const Conflict &conflict : solution.conflicts) {
      const FlowOrigin &access = generated.accesses[conflict.access];
      if (judged != RegionProgram::Whole &&
          access.what == codeChosenElsewhere) {
        ++report.leftToProgram;
        continue;
      }
      const auto thread =
          problem.accesses[conflict.access].kind == AccessKind::EndBody ||
                  access.what == "the end of its storage"
              ? generated.threadLocals.find(conflict.loan)
              : generated.threadLocals.end();
      report.errors.push_back(
          {.message = (thread == generated.threadLocals.end()
                           ? problem.accesses[conflict.access].kind ==
                                         AccessKind::EndBody &&
                                     generated.canonicalGlobalLoans.contains(
                                         conflict.loan)
                                 ? std::string("the end of what a mutable "
                                               "global can lend for")
                                 : std::string(access.what)
                           : "the end of the thread that '" + thread->second +
                                 "' belongs to") +
                      " (i" + std::to_string(access.instruction) +
                      ") conflicts with a borrow made at i" +
                      std::to_string(generated.loans[conflict.loan]),
           .instruction = access.instruction,
           .source = sourceOf(key, access.instruction),
           .path = explain(key, generated, conflict.path)});
      RegionCheckError &error = report.errors.back();
      if (thread != generated.threadLocals.end())
        error.persistent = RegionCheckError::Persistent::ThreadLocal;
      else if (problem.accesses[conflict.access].kind == AccessKind::EndBody &&
               generated.canonicalGlobalLoans.contains(conflict.loan))
        error.persistent = RegionCheckError::Persistent::Global;
      // A compiler-made operand is written where its operation is; what a
      // scope's end destroys has no place, so the borrow stands for it.
      const AccessKind kind = problem.accesses[conflict.access].kind;
      // An object whose destructor runs is told by its declaration.
      if (!error.source && access.what.starts_with("a called body's access"))
        error.source = destroyedAt(key, body, access.instruction);
      // What runs while a task waits has the place of the waiting.
      if (access.what.starts_with("what runs during"))
        if (auto waits = waitingAt(key, body, generated,
                                   problem.accesses[conflict.access].at))
          error.source = std::move(waits);
      if (!error.source && kind != AccessKind::End &&
          kind != AccessKind::EndBody && access.what != "a destructor")
        error.source = sourceOf(key, access.instruction, true);
      error.kind = kindOf(generated, conflict);
      if (const auto global =
              generated.canonicalGlobalLoans.find(conflict.loan);
          global != generated.canonicalGlobalLoans.end())
        error.global = global->second.place.storage;
      error.borrow = sourceOf(key, generated.loans[conflict.loan], true);
      if (!error.borrow)
        error.borrow = declarationOf(key);
      if (!error.source)
        error.source = error.borrow;
      describeConflict(key, body, generated, conflict, error);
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
    // What a mutable global lent for too long was refused at the body's end.
    std::set<LoanIndex> overlong;
    for (const Conflict &conflict : solution.conflicts)
      if (problem.accesses[conflict.access].kind == AccessKind::EndBody)
        overlong.insert(conflict.loan);
    std::erase_if(solution.missing, [&](const MissingRelation &missing) {
      const auto source = generated.globalSources.find(missing.longer);
      return source != generated.globalSources.end() &&
             overlong.contains(source->second.loan);
    });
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
        // Not all callers of such a virtual method can be asked, or they
        // cannot name both: one belongs to what the object holds.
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
    if (report.unsupported.contains(std::string(globalGuard))) {
      lending.erase(key);
      return;
    }
    if (!generated.lends || excused ||
        report.verdict != RegionVerdict::Accepted)
      keeping.insert(key);
    if (keeping.contains(key))
      lending.erase(key);
    else
      lending.insert(key);
    if (report.verdict == RegionVerdict::Rejected &&
        !generated.invocationTies.empty() && !report.verification) {
      auto &saved = diagnosticProblems[key];
      saved.body = std::move(generated);
      saved.conflicts.reserve(solution.conflicts.size());
      for (const Conflict &conflict : solution.conflicts)
        saved.conflicts.emplace_back(conflict.loan, conflict.access);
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
    // False when a part of the body could not be judged.
    bool covered = true;
    // False when a lifetime of the result is neither known nor an error.
    bool settled = true;

    [[nodiscard]] std::size_t errors() const { return wrong.size() + missing; }
  };

  // The type of a result proves how its lifetimes relate. With another name in
  // `changed`, that no longer holds for the lifetimes that it named before.
  static void forgetResultBounds(
      GeneratedBody &generated,
      const std::map<std::size_t, std::set<SuggestionEnd>> &changed) {
    std::map<Region, std::set<std::size_t>> before;
    for (const Relation &known : generated.problem.known)
      if (const auto slot = generated.resultSlots.find(known.second);
          slot != generated.resultSlots.end())
        before[known.first].insert(slot->second);
    std::erase_if(generated.problem.known, [&](const Relation &known) {
      const auto longer = before.find(known.first);
      const auto shorter = before.find(known.second);
      if (longer == before.end() || shorter == before.end())
        return false;
      return std::ranges::any_of(longer->second, [&](std::size_t one) {
        return std::ranges::any_of(shorter->second, [&](std::size_t other) {
          return one != other &&
                 (changed.contains(one) || changed.contains(other));
        });
      });
    });
  }

  Judged judge(const Key &key, const Trial &trial) {
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    GeneratedBody generated =
        generateBody(hir, program, types, address, trial.needs, lending,
                     sourceBody(key), writesOf(key));
    generated.problem =
        corrected(*findMirBody(program, address), generated, trial.results);
    // The body's own result.
    std::set<Region> open;
    if (const auto own = trial.results.find(key); own != trial.results.end()) {
      forgetResultBounds(generated, own->second);
      for (const auto &[copy, slot] : generated.resultSlots)
        if (const auto ends = own->second.find(slot);
            ends != own->second.end()) {
          std::erase_if(generated.problem.known, [&](const Relation &known) {
            return known.first == copy || known.second == copy;
          });
          open.insert(copy);
          if (ends->second.size() != 1)
            continue;
          // One name for both says it in both directions.
          const auto same = [&](Region region) {
            generated.problem.known.emplace_back(region, copy);
            generated.problem.known.emplace_back(copy, region);
            open.erase(copy);
          };
          if (ends->second.contains({SuggestionEnd::Kind::Static}))
            same(staticRegion);
          for (const auto &[region, position] : generated.positionOf)
            if (ends->second.contains(
                    {SuggestionEnd::Kind::Position, position}))
              same(region);
        }
    }
    const Solution solution = solve(generated.problem);
    Judged result;
    result.covered = generated.unsupported.empty();
    result.settled = open.empty();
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
      if (!dispatched(key))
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

  // Whether the check has nothing against `key` with the suggestion written,
  // and nothing new against the bodies that change or that call one of those.
  bool accepts(const Key &key, const SuggestedLifetimes &suggested) {
    const Trial trial = trialOf(suggested);
    std::vector<Key> pending{key};
    for (const auto &[changed, positions] : trial.named)
      if (!positions.empty())
        pending.push_back(changed);
    std::set<Key> met;
    while (!pending.empty()) {
      const Key one = pending.back();
      pending.pop_back();
      if (!met.insert(one).second)
        continue;
      const auto report = reports.find(one);
      // A rejected caller already shows its own errors.
      if (one == key || (report != reports.end() &&
                         report->second.verdict != RegionVerdict::Rejected)) {
        const Judged judged = judge(one, trial);
        if (!judged.covered || !judged.settled || judged.errors() != 0)
          return false;
      }
      if (const auto found = callers.find(one); found != callers.end())
        pending.insert(pending.end(), found->second.begin(),
                       found->second.end());
    }
    return true;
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
    SuggestedLifetimes result = suggestLifetimes(
        hir, schemes, {{body, needs, &asked(trial, key)}}, reliancesOf(trial));
    result.text.accepted = result.text.none.empty() &&
                           !result.text.declarations.empty() &&
                           accepts(key, result);
    return std::move(result.text);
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
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    if (longer == generated.positionOf.end() ||
        !(publishes(key) || asksThroughBase(key, generated, missing)))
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
    if (std::find(report.inferred.begin(), report.inferred.end(), relation) ==
        report.inferred.end())
      report.inferred.push_back(relation);
  }

  // The relations a body can count on if the functions it calls need `needs`,
  // and its own callers provide what that asks of them. A callee without its
  // body that `needs` does not list could need everything.
  // Callees without a body need all they could.
  std::set<Relation> mostProvable(const Key &key, const InferredTable &needs) {
    types.observeClasses(key);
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

  // The facts that a message about a conflict is written from.
  void describeConflict(const Key &key, const MirBody &body,
                        const GeneratedBody &generated,
                        const Conflict &conflict,
                        RegionCheckError &error) const {
    using Shown = RegionCheckError::Access;
    const Problem &problem = generated.problem;
    const Access &access = problem.accesses[conflict.access];
    const FlowOrigin &origin = generated.accesses[conflict.access];
    const Loan &loan = problem.loans[conflict.loan];
    const HirBody *const source = writtenBody(key);
    const auto named = [&](HirBindingId id) -> std::string {
      if (source && id)
        for (const HirBinding &binding : source->bindings)
          if (binding.id == id)
            return std::string(
                binding.variable    ? binding.variable->name().lexeme
                : binding.parameter ? binding.parameter->name.lexeme
                                    : std::string_view{});
      return {};
    };
    const auto declared = [&](HirBindingId id) -> std::optional<SourceSpan> {
      if (source && id)
        for (const HirBinding &binding : source->bindings)
          if (binding.id == id && (binding.variable || binding.parameter))
            return tokenSpan(binding.variable ? binding.variable->name()
                                              : binding.parameter->name);
      return std::nullopt;
    };
    const auto throughReference = [](const Projection &step) {
      return step.kind == Projection::Kind::SharedReference ||
             step.kind == Projection::Kind::MutableReference;
    };
    error.exclusiveBorrow = loan.exclusive;
    if (loan.place.root < generated.storages.size()) {
      const auto &storage = generated.storages[loan.place.root];
      error.temporary = storage.temporary;
      // What a reference refers to goes by its name too.
      const auto &steps = loan.place.projections;
      if (steps.empty() ||
          (steps.size() == 1 &&
           (steps.front().kind == Projection::Kind::SharedReference ||
            steps.front().kind == Projection::Kind::MutableReference)))
        error.borrowed = named(storage.binding);
      // The compiler's own variable for a loop's range says nothing.
      if (error.borrowed.starts_with("__gti"))
        error.borrowed.clear();
      if (std::ranges::none_of(steps, throughReference) &&
          !named(storage.binding).starts_with("__gti")) {
        error.owner = named(storage.binding);
        error.ownerPlace = declared(storage.binding);
        error.ownerEndsWithFunction =
            source && endsWithFunction(*source, storage.binding);
      }
    }

    // The first use of a mutable borrow is described by what made the borrow.
    const MirInstructionId made =
        access.through ? generated.loans[*access.through] : origin.instruction;
    const MirInstruction *instruction = nullptr;
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &one : block.instructions)
        if (made && one.id == made)
          instruction = &one;
    // A receiver may be borrowed in the call itself, after the arguments.
    if (instruction && instruction->kind == MirInstructionKind::Call &&
        instruction->receiver &&
        instruction->receiver->kind == MirOperandKind::Value) {
      const MirValueId receiver = instruction->receiver->value;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &one : block.instructions)
          if (one.kind == MirInstructionKind::CallInput && one.result &&
              *one.result == receiver)
            instruction = &one;
    }
    const auto does = [&](MirInstructionKind kind) {
      return instruction && instruction->kind == kind;
    };
    if (origin.what.starts_with("a called body's access"))
      error.access = Shown::Callee;
    else if (origin.what.starts_with("what runs during"))
      error.access = Shown::Suspension;
    else
      switch (access.kind) {
      case AccessKind::Read:
        error.access = does(MirInstructionKind::Borrow) ? Shown::SharedBorrow
                                                        : Shown::Read;
        break;
      case AccessKind::Write:
        error.access = Shown::Write;
        break;
      case AccessKind::End:
      case AccessKind::EndBody:
        error.access = Shown::End;
        break;
      case AccessKind::Exclusive:
        if (origin.what == "a move")
          error.access = Shown::Move;
        else if (origin.what == "a destructor")
          error.access = Shown::End;
        else if (origin.what == "a reset" || origin.what == "a construction")
          error.access = Shown::Write;
        else if (does(MirInstructionKind::CallInput) ||
                 does(MirInstructionKind::Call)) {
          error.access = Shown::MutableCall;
          if (instruction->callInputRole == MirCallInputRole::Receiver &&
              instruction->callInputKind == HirCallInputKind::MutableBorrow) {
            MirPlaceId id = 0;
            if (instruction->loan)
              if (const MirLoan *made = body.findLoan(*instruction->loan))
                id = made->source;
            if (!id && !instruction->operands.empty())
              id = instruction->operands.front().place;
            const MirPlace *receiver = body.findPlace(id);
            if (receiver && receiver->access == AccessMode::Mutable &&
                !receiver->traits.copyable && receiver->traits.movable)
              error.access = Shown::MoveOnlyReceiver;
          }
        } else
          error.access = Shown::MutableBorrow;
        break;
      }

    if (origin.what == "a destructor" && source &&
        access.place.root < generated.storages.size() &&
        std::ranges::any_of(loan.place.projections, throughReference)) {
      const HirBindingId id = generated.storages[access.place.root].binding;
      error.destroyer = named(id);
      if (!error.destroyer.empty())
        error.destroyerPlace = declared(id);
    }

    findLaterUse(key, body, generated, access.at, conflict.holder, named,
                 error);
    if (!problem.regions[conflict.holder].universal)
      return;
    // The step that lets the borrow out of the body.
    if (!conflict.path.empty()) {
      const FlowOrigin &last = generated.flows[conflict.path.back()];
      error.store = sourceOf(key, last.instruction);
      // What the signature itself says about a parameter has no place.
      if (!error.destroyer.empty())
        for (std::size_t i = conflict.path.size(); !error.store && i-- > 0;)
          error.store = sourceOf(
              key, generated.flows[conflict.path[i]].instruction, true);
      const MirInstruction *by = nullptr;
      for (const MirBlock &block : body.blocks)
        for (const MirInstruction &one : block.instructions)
          if (last.instruction && one.id == last.instruction)
            by = &one;
      // A new variable outlives nothing by itself, only by its written type.
      const HirStatement *const declares =
          by && source ? source->findStatement(by->hirStatement) : nullptr;
      if (last.what == "a written lifetime" ||
          (declares && declares->source &&
           declares->source->stmtKind() == StmtKind::VariableDecl)) {
        error.demand = RegionCheckError::Demand::Written;
        if (returnedAt(key, last.instruction)) {
          error.returned = true;
          error.laterUse = error.store;
        }
      } else if (by && conflict.holder == staticRegion &&
                 (by->kind == MirInstructionKind::Call ||
                  by->kind == MirInstructionKind::Construct))
        error.demand = RegionCheckError::Demand::StaticCall;
    }
    for (const FlowIndex flow : conflict.path)
      if (generated.flows[flow].what == "a return") {
        error.returned = true;
        const Point at = problem.flows[flow].at;
        for (std::size_t b = 0; b < problem.blocks.size(); ++b)
          if (problem.blocks[b].first <= at && at <= problem.blocks[b].last)
            error.laterUse = sourceAt(key, body, generated, b, at);
      }
  }

  // Whether the instruction is part of a `return`.
  bool returnedAt(const Key &key, MirInstructionId id) const {
    const HirBody *const source = writtenBody(key);
    const auto place = sourceOf(key, id, true);
    return source && place &&
           std::ranges::any_of(source->statements, [&](const auto &one) {
             if (!one.source || one.source->stmtKind() != StmtKind::ReturnStmt)
               return false;
             const auto whole = one.source->extent();
             return whole && whole->source == place->source &&
                    whole->start <= place->start && place->end <= whole->end;
           });
  }

  // Follows control from `at` to the closest point that still needs `holder`,
  // and to a destructor that does, which holds on to it whatever is used last.
  template <class Named>
  void findLaterUse(const Key &key, const MirBody &body,
                    const GeneratedBody &generated, Point at, Region holder,
                    const Named &named, RegionCheckError &error) const {
    const Problem &problem = generated.problem;
    const VariableIndex index = problem.regions[holder].variable;
    const regions::Variable *const variable =
        index == noVariable ? nullptr : &problem.variables[index];
    const auto has = [](const std::vector<Point> &points, Point p) {
      return std::ranges::find(points, p) != points.end();
    };
    std::set<Point> flows;
    for (const Flow &flow : problem.flows)
      if (flow.longer == holder)
        flows.insert(flow.at);
    const auto blockAt = [&](Point p) {
      std::size_t b = 0;
      while (b < problem.blocks.size() &&
             !(problem.blocks[b].first <= p && p <= problem.blocks[b].last))
        ++b;
      return b;
    };
    std::vector<Point> work{at};
    // The step of `work` that each one comes from.
    std::vector<std::size_t> from{0};
    std::set<Point> met;
    const auto again = [&](std::size_t step) {
      const std::size_t use = blockAt(work[step]);
      for (; step != 0; step = from[step])
        if (loopHolds(problem, blockAt(work[from[step]]), blockAt(work[step]),
                      {blockAt(at), use}))
          return true;
      return false;
    };
    for (std::size_t next = 0; next < work.size(); ++next) {
      const std::size_t b = blockAt(work[next]);
      if (b == problem.blocks.size())
        return;
      bool ended = false;
      for (Point p = work[next]; p <= problem.blocks[b].last; ++p) {
        if (!met.insert(p).second) {
          ended = true;
          break;
        }
        if (!error.laterUse &&
            (variable ? has(variable->uses, p) : flows.contains(p))) {
          error.laterUse = sourceAt(key, body, generated, b, p);
          error.laterIteration = again(next);
          for (std::size_t i = 0; i < problem.flows.size(); ++i)
            error.laterReturn |= problem.flows[i].at == p &&
                                 generated.flows[i].what == "a return";
          // An error at the use itself is about the variable that holds the
          // borrow, wherever it stands in the statement.
          if (error.laterUse && error.kind == "destroyed-while-borrowed" &&
              !error.temporary && error.destroyer.empty())
            for (const auto &storage : generated.storages)
              if (storage.variable == index && index != noVariable)
                error.laterUse =
                    useOf(key, storage.binding, *std::move(error.laterUse));
        }
        if (variable && has(variable->drops, p) &&
            std::ranges::find(variable->observed, holder) !=
                variable->observed.end()) {
          for (const auto &storage : generated.storages)
            if (storage.variable == index)
              error.holder = named(storage.binding);
          return;
        }
        if (variable && p != at && has(variable->definitions, p)) {
          ended = true;
          break;
        }
      }
      if (!ended)
        for (const std::uint32_t after : problem.blocks[b].successors) {
          work.push_back(problem.blocks[after].first);
          from.push_back(next);
        }
    }
  }

  // Where a statement first names a variable, or else the statement.
  SourceSpan useOf(const Key &key, HirBindingId variable,
                   SourceSpan statement) const {
    const HirBody *const source = writtenBody(key);
    const HirBinding *binding = nullptr;
    for (const HirBinding &one : source->bindings)
      if (variable && one.id == variable && one.info.symbol)
        binding = &one;
    std::optional<SourceSpan> first;
    for (const HirValue &value : source->values) {
      if (!binding || value.symbol != binding->info.symbol || !value.source ||
          value.source->exprKind() != ExprKind::Variable)
        continue;
      const Token name = expressionAnchorToken(*value.source);
      const SourceSpan place = tokenSpan(name);
      if (!name.generated && place.source == statement.source &&
          statement.start <= place.start && place.end <= statement.end &&
          (!first || place.start < first->start))
        first = place;
    }
    return first.value_or(std::move(statement));
  }

  // Whether the step from one block to another goes back to the start of a
  // loop that has all of `members`. A use after such a step is one of a later
  // iteration, wherever it stands in the source.
  static bool loopHolds(const Problem &problem, std::size_t from,
                        std::size_t to, const std::set<std::size_t> &members) {
    // Every way from the entry to `from` has to pass `to`.
    std::set<std::size_t> reached;
    std::vector<std::size_t> work;
    const auto visit = [&](std::size_t block) {
      if (block != to && reached.insert(block).second)
        work.push_back(block);
    };
    visit(problem.entry);
    while (!work.empty()) {
      const std::size_t block = work.back();
      work.pop_back();
      for (const std::uint32_t after : problem.blocks[block].successors)
        visit(after);
    }
    if (reached.contains(from))
      return false;
    // What gets to `from` without `to` is in the loop.
    reached = {to};
    visit(from);
    while (!work.empty()) {
      const std::size_t block = work.back();
      work.pop_back();
      for (std::size_t before = 0; before < problem.blocks.size(); ++before)
        if (std::ranges::find(problem.blocks[before].successors, block) !=
            problem.blocks[before].successors.end())
          visit(before);
    }
    return std::ranges::includes(reached, members);
  }

  // The statement that runs at a point.
  std::optional<SourceSpan> sourceAt(const Key &key, const MirBody &body,
                                     const GeneratedBody &generated,
                                     std::size_t block, Point at) const {
    const Problem &problem = generated.problem;
    std::optional<MirInstructionId> id;
    for (std::size_t i = 0; !id && i < problem.flows.size(); ++i)
      if (problem.flows[i].at == at)
        id = generated.flows[i].instruction;
    for (std::size_t i = 0; !id && i < problem.accesses.size(); ++i)
      if (problem.accesses[i].at == at)
        id = generated.accesses[i].instruction;
    if (!id) {
      Point closest = problem.blocks[block].last + 1;
      for (const auto &[instruction, point] : generated.instructionPoints)
        if (point >= at && point < closest) {
          closest = point;
          id = instruction;
        }
    }
    const HirBody *const source = writtenBody(key);
    const MirBlock *const mir = body.findBlock(generated.blocks[block]);
    if (!source || !mir)
      return std::nullopt;
    const auto statement =
        [&](HirStatementId wanted) -> std::optional<SourceSpan> {
      if (const HirStatement *found = source->findStatement(wanted);
          found && found->source &&
          found->source->stmtKind() != StmtKind::BlockStmt)
        return found->source->extent();
      return std::nullopt;
    };
    // The statement that a written place is part of.
    const auto around = [&](const SourceSpan &place) {
      std::optional<SourceSpan> closest;
      for (const HirStatement &one : source->statements)
        if (const auto span = statement(one.id);
            span && span->source == place.source &&
            span->start <= place.start && span->end >= place.end &&
            (!closest ||
             span->end - span->start < closest->end - closest->start))
          closest = span;
      return closest ? *closest : place;
    };
    const auto valueAt = [&](HirValueId value) -> std::optional<SourceSpan> {
      const HirValue *const found = value ? source->findValue(value) : nullptr;
      if (!found || !found->source)
        return std::nullopt;
      const Token token = expressionAnchorToken(*found->source);
      if (token.lexeme.empty())
        return std::nullopt;
      return around(tokenSpan(token));
    };
    const auto terminator = [&] {
      const auto found = statement(mir->terminator.hirStatement);
      return found ? found : valueAt(mir->terminator.hirValue);
    };
    if (!id || *id == 0)
      return terminator();
    // An instruction without a place is part of what follows it.
    bool reached = false;
    for (const MirInstruction &one : mir->instructions) {
      reached |= one.id == *id;
      if (!reached)
        continue;
      if (auto found = statement(one.hirStatement))
        return found;
      if (auto found = valueAt(one.hirValue))
        return found;
    }
    if (auto found = terminator())
      return found;
    const auto written = sourceOf(key, *id, true);
    return written ? std::optional(around(*written)) : std::nullopt;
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
    if (key.first != MirBodyKind::StaticFieldInitializers)
      return sourceBody(key);
    const auto &classes = hir.classInstances();
    return key.second && key.second <= classes.size()
               ? &classes[key.second - 1].staticFieldInitializers
               : nullptr;
  }

  // The HIR of a body that can name lifetimes.
  const HirBody *sourceBody(const Key &key) const {
    const auto body = [](const auto *instance) {
      return instance ? &instance->body : nullptr;
    };
    if (key.first == MirBodyKind::FieldInitializers) {
      const auto &classes = hir.classInstances();
      return key.second && key.second <= classes.size()
                 ? &classes[key.second - 1].fieldInitializers
                 : nullptr;
    }
    switch (key.first) {
    case MirBodyKind::Function:
      return body(hir.findFunctionInstance(key.second));
    case MirBodyKind::Constructor:
      return body(hir.findConstructorInstance(key.second));
    case MirBodyKind::Destructor:
      return body(hir.findDestructorInstance(key.second));
    case MirBodyKind::Lambda:
      return body(hir.findLambda(key.second));
    case MirBodyKind::Module:
      return &hir.module();
    case MirBodyKind::ThreadLocalInitializer:
      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())
        if (storage.symbol == key.second)
          return &storage.initializer;
      return nullptr;
    default:
      return nullptr;
    }
  }

  // Each global and static field has an initializer in the module's body, and
  // its own place for the names in there.
  BodyWrites writesOfModule() {
    const HirBody &body = hir.module();
    std::vector<const HirProgramInitializationStep *> variables;
    std::vector<std::vector<HirValueId>> roots;
    for (const auto &step : hir.programInitializationPlan().steps)
      if (step.initializer) {
        variables.push_back(&step);
        roots.push_back({*step.initializer});
      }
    const auto parts = hirInitializerReachabilityBatch(body, roots);
    const auto places = [](const auto &all) {
      std::unordered_map<std::size_t, std::size_t> at;
      for (std::size_t i = 0; i < all.size(); ++i)
        at.try_emplace(all[i].id, i);
      return at;
    };
    const auto bindingAt = places(body.bindings);
    const auto valueAt = places(body.values);
    const auto statementAt = places(body.statements);
    BodyWrites all;
    SchemeRegion next = firstUnwritten;
    for (std::size_t i = 0; i < parts.size(); ++i) {
      // What is left out stays without a judgement, and is searched.
      if (!parts[i].complete)
        continue;
      HirBody part;
      const auto take = [](const auto &all, const auto &at, const auto &ids,
                           auto &into) {
        for (const auto id : std::set(ids.begin(), ids.end()))
          if (const auto known = at.find(id); known != at.end())
            into.push_back(all[known->second]);
      };
      take(body.bindings, bindingAt, parts[i].bindings, part.bindings);
      take(body.values, valueAt, parts[i].values, part.values);
      take(body.statements, statementAt, parts[i].statements, part.statements);
      BodyWrites own =
          findWrites(part, {SchemeOwner::Kind::Variable, variables[i]->symbol},
                     hir, schemes, nullptr, &next);
      all.locals.merge(own.locals);
      all.expressions.merge(own.expressions);
      all.forwarded.merge(own.forwarded);
      all.open.merge(own.open);
      all.unknown.merge(own.unknown);
      all.judged.merge(own.judged);
    }
    return all;
  }

  const BodyWrites &writesOf(const Key &key) {
    if (const auto known = writes.find(key); known != writes.end())
      return known->second;
    using Owner = SchemeOwner::Kind;
    if (key.first == MirBodyKind::Module)
      return writes.emplace(key, writesOfModule()).first->second;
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
    } else if (key.first == MirBodyKind::FieldInitializers) {
      if (const auto *type = program.findClassInstance(key.second))
        owner = {Owner::Class, type->declaration};
    } else if (key.first == MirBodyKind::ThreadLocalInitializer) {
      owner = {Owner::Variable, key.second};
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
    if (const auto made = madeIn.find(key); made != madeIn.end())
      for (const HirLambdaId closure : made->second)
        addJudged({MirBodyKind::Lambda, closure}, judged);
  }

  // MIR can call a closure without captures where the variable's initializer
  // is, with no instruction that makes it.
  std::optional<std::string> inThreadLocal(HirLambdaId id) {
    if (const HirLambda *closure = hir.findLambda(id))
      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())
        for (const HirValue &value : storage.initializer.values)
          if (closure->source && value.source == closure->source)
            return written(
                {MirBodyKind::ThreadLocalInitializer, storage.symbol});
    return "a closure without the body around it";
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
    const auto &classes = hir.classInstances();
    const auto instance = [&](HirClassInstanceId id) {
      return id != 0 && id <= classes.size() ? &classes[id - 1] : nullptr;
    };
    const auto owner =
        [&](std::optional<HirClassInstanceId> id) -> const ClassDecl * {
      const HirClassInstance *const type = id ? instance(*id) : nullptr;
      return type ? type->source : nullptr;
    };
    std::optional<std::string> result;
    const auto search = [&](const auto *instance) {
      WrittenTypes::Judged judged;
      addJudged(key, judged);
      // Its text has the closures in the initializers of its `thread_local`
      // variables, too, which those bodies make.
      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())
        addJudged({MirBodyKind::ThreadLocalInitializer, storage.symbol},
                  judged);
      result = instance ? writtenTypes->reason(instance->source,
                                               owner(instance->owner),
                                               instance->body, judged)
                        : "a body without its source";
    };
    const auto initializers = [&](const ClassDecl *type, bool fields,
                                  const HirBody &body) {
      WrittenTypes::Judged judged;
      addJudged(key, judged);
      result = writtenTypes->initializerReason(type, fields, body, judged);
    };
    if (key.first == MirBodyKind::Function)
      search(hir.findFunctionInstance(key.second));
    if (key.first == MirBodyKind::Constructor)
      search(hir.findConstructorInstance(key.second));
    if (key.first == MirBodyKind::Destructor)
      search(hir.findDestructorInstance(key.second));
    if (key.first == MirBodyKind::FieldInitializers)
      if (const HirClassInstance *const type = instance(key.second))
        initializers(type->source, true, type->fieldInitializers);
    if (key.first == MirBodyKind::StaticFieldInitializers)
      if (const HirClassInstance *const type = instance(key.second))
        initializers(type->source, false, type->staticFieldInitializers);
    if (key.first == MirBodyKind::Module)
      initializers(nullptr, false, hir.module());
    // Its text is a part of the body around it, whose names it can use.
    if (key.first == MirBodyKind::Lambda) {
      auto made = makers.find(key.second);
      // A closure with `auto` parameters is made once, and has a body for each
      // kind of argument.
      if (const HirLambda *closure = hir.findLambda(key.second);
          made == makers.end() && closure && closure->environment)
        made = makers.find(*closure->environment);
      if (made == makers.end())
        result = inThreadLocal(key.second);
      else
        for (const Key &maker : made->second)
          if (!result)
            result = written(maker);
    }
    if (key.first == MirBodyKind::ThreadLocalInitializer)
      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())
        if (storage.symbol == key.second)
          initializers(nullptr, false, storage.initializer);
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

  // Whether an expression in a part of a body names a parameter.
  bool namedAt(const Key &key, const std::string &name,
               const SourceSpan &place) const {
    const HirBody *const source = writtenBody(key);
    return source &&
           std::ranges::any_of(source->values, [&](const HirValue &value) {
             if (!value.source ||
                 value.source->exprKind() != ExprKind::Variable)
               return false;
             const Token token = expressionAnchorToken(*value.source);
             const SourceSpan span = tokenSpan(token);
             return token.lexeme == name && span.source == place.source &&
                    place.start <= span.start && span.end <= place.end;
           });
  }

  // The parameter, or `this`, whose type has the lifetime at a position. If
  // there are several, the first that is named at `place`, where the borrow
  // comes from.
  std::string inputWith(const Key &key, const SignatureShape &signature,
                        std::size_t position,
                        const std::optional<SourceSpan> &place = {}) const {
    const auto number = static_cast<Region>(position + 1);
    const auto in = [&](const Typed &typed) {
      return std::ranges::find(typed.regions, number) != typed.regions.end();
    };
    const bool own = signature.receiver && in(*signature.receiver);
    if (own && !place)
      return "this";
    const std::vector<Parameter> *parameters = nullptr;
    if (key.first == MirBodyKind::Function) {
      if (const auto *function = hir.findFunctionInstance(key.second);
          function && function->source)
        parameters = &function->source->parameters();
    } else if (key.first == MirBodyKind::Constructor)
      if (const auto *constructor = hir.findConstructorInstance(key.second);
          constructor && constructor->source)
        parameters = &constructor->source->parameters();
    std::string first = own ? "this" : "";
    if (parameters && parameters->size() == signature.parameters.size())
      for (std::size_t i = 0; i < parameters->size(); ++i)
        if (in(signature.parameters[i])) {
          const std::string name((*parameters)[i].name.lexeme);
          if (!place || namedAt(key, name, *place))
            return name;
          if (first.empty())
            first = name;
        }
    return first;
  }

  void relationError(const Key &key, const GeneratedBody &generated,
                     const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    const auto name = [&](Region region, auto position) -> std::string {
      if (region == staticRegion || generated.staticResults.contains(region))
        return "static";
      if (generated.globalSources.contains(region))
        return "a mutable global";
      if (position == generated.positionOf.end())
        return generated.resultSlots.contains(region) || !consumes(key)
                   ? "the result's lifetime"
                   : "the object that the method consumes";
      return lifetimeName(*generated.signature, position->second);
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
    const auto *const function = key.first == MirBodyKind::Function
                                     ? hir.findFunctionInstance(key.second)
                                     : nullptr;
    const auto input = [&](auto position,
                           const std::optional<SourceSpan> &place = {}) {
      return position == generated.positionOf.end()
                 ? std::string{}
                 : inputWith(key, *generated.signature, position->second,
                             place);
    };
    std::string lender = input(longer, origin);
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
         .path = explain(key, generated, missing.path),
         .lender = std::move(lender),
         // A lifetime that a `return` names is the result's.
         .keeper = !missing.path.empty() &&
                           generated.flows[missing.path.back()].what ==
                               "a written lifetime" &&
                           returnedAt(key, at)
                       ? std::string{}
                       : input(shorter),
         .inOverride = function && function->overrideMethod});
  }
};

} // namespace

RegionCheckReport checkRegions(const HirProgram &hir, const MirProgram &mir,
                               RegionSchemeProvider &schemes, bool digests,
                               RegionProgram judged) {
  const auto start = Clock::now();
  RegionCheckReport report =
      ProgramCheck(hir, mir, schemes, digests, nullptr, judged).run();
  report.hasMir = true;
  report.microseconds = since(start);
  return report;
}

RegionCheckReport regions::checkStaged(const HirProgram &hir,
                                       const MirProgram &mir,
                                       RegionSchemeProvider &schemes) {
  const auto start = Clock::now();
  RegionCheckReport report = ProgramCheck(hir, mir, schemes, false, nullptr,
                                          RegionProgram::Whole, true)
                                 .run();
  report.hasMir = true;
  report.microseconds = since(start);
  return report;
}

RegionCheckReport checkRegionsWithConstantCoverage(
    const HirProgram &hir, const MirProgram &mir, RegionSchemeProvider &schemes,
    const NativeConstantCoverage *coverage, RegionProgram judged) {
  const auto start = Clock::now();
  RegionCheckReport report =
      ProgramCheck(hir, mir, schemes, false, coverage, judged).run();
  report.hasMir = true;
  report.microseconds = since(start);
  return report;
}

RegionCheckReport regions::checkWithCallbackEffects(
    const HirProgram &hir, const MirProgram &mir, RegionSchemeProvider &schemes,
    bool digests, std::string_view unit, GlobalEffectsTable &effects) {
  const auto start = Clock::now();
  auto report =
      ProgramCheck(hir, mir, schemes, digests, nullptr).run(&effects, unit);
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

std::string regionProofFile(std::string_view compilation) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(compilation.size() * 2);
  for (const char character : compilation) {
    const auto byte = static_cast<unsigned char>(character);
    encoded += digits[byte >> 4];
    encoded += digits[byte & 15];
  }
  return encoded.empty() ? "-" : encoded;
}

std::string formatRegionProofIdentity(MirBodyAddress address,
                                      std::string_view compilation) {
  return "compilation=" + regionProofFile(compilation) +
         " body-kind=" + std::to_string(static_cast<unsigned>(address.kind)) +
         " body-owner=" + std::to_string(address.owner);
}

std::string formatRegionReport(const RegionCheckReport &report, bool everyBody,
                               const SourceManager *sources,
                               const std::set<std::string> &foreign,
                               std::string_view compilation) {
  std::ostringstream out;
  out << formatRegionSummary(report);
  if (everyBody)
    for (const auto &[key, name] : report.names) {
      using Coverage = RegionCheckReport::Name::Coverage;
      static constexpr const char *coverage[] = {
          "judged", "empty", "startup", "external", "omitted", "unjudged"};
      out << (name.coverage == Coverage::Judged
                  ? "region-check instance: "
                  : "region-check other-instance: ")
          << "body-kind=" << static_cast<unsigned>(key.first)
          << " body-owner=" << key.second
          << " file=" << regionProofFile(name.place ? name.place->source : "")
          << " offset=" << (name.place ? name.place->start : 0)
          << " instance=" << regionProofFile(name.instance)
          << " constant=" << (name.evaluated ? "yes" : "no")
          << " omitted=" << (name.omitted ? "yes" : "no")
          << " coverage=" << coverage[static_cast<std::size_t>(name.coverage)]
          << " generic-arguments="
          << (name.genericArguments ? name.genericArguments->count : 0)
          << " lifetime-arguments="
          << (name.genericArguments ? name.genericArguments->withLifetimes : 0)
          << " arguments-complete="
          << (name.genericArguments && name.genericArguments->complete ? "yes"
                                                                       : "no")
          << '\n';
    }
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
      for (const RegionCheckStep &step : error.path)
        out << "    through " << step.what << " (i" << step.instruction << ")"
            << '\n';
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
        text << "region-check origin: borrow-file="
             << regionProofFile(error.borrow ? error.borrow->source : "")
             << '\n';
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
    if (body.missingConstant)
      out << "region-check missing-constant: file="
          << regionProofFile(body.missingConstant->source)
          << " offset=" << body.missingConstant->start << '\n';
    out << "region-check proof: "
        << formatRegionProofIdentity(body.address, compilation)
        << " verdict=" << verdicts[static_cast<std::size_t>(body.verdict)]
        << '\n';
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

} // namespace

std::string formatRegionCheck(const FrontendResult &result,
                              const RegionCheckReport *report, bool everyBody,
                              bool besideErrors) {
  const SourceUnit *entry =
      result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
  const std::string compilation = entry ? entry->path.string() : std::string();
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
  const std::set<std::string> foreign =
      regions::foreignFiles(result.sourceGraph);
  std::string reason;
  if (result.cancelled)
    reason = "the analysis was cancelled";
  else if (internal)
    reason = "internal error: " + internal->message;
  else if (!report || !result.hirValid) // Or only an abandoned attempt did.
    reason = first ? refusal(*first) : "the analysis ended before the check";
  else if (result.regionObservation &&
           result.regionObservation->report.get() == report &&
           !result.nativeRegionProof() &&
           std::ranges::all_of(report->bodies, [](const auto &body) {
             return body.verdict == RegionVerdict::Accepted;
           }))
    reason = "native admission ended without a final proof";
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
                                            foreign, compilation),
                         "beside-error ");
  }
  return formatRegionReport(*report, everyBody, &result.sources, foreign,
                            compilation);
}

bool replacedByRegionCheck(const Diagnostic &error) {
  static constexpr std::string_view replaced[] = {"GTI-S2017", "GTI-S2045",
                                                  "GTI-S2127"};
  return error.severity == DiagnosticSeverity::Error &&
         error.phase == DiagnosticPhase::Semantics &&
         std::ranges::find(replaced, error.code) != std::end(replaced);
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

BorrowCheckOptions BorrowCheckOptions::fromEnvironment() {
  const auto on = [](const char *name) {
    const char *const value = std::getenv(name);
    return value && std::string_view(value) == "1";
  };
  const char *const enforce = std::getenv("GTI_NATIVE_BORROW_CHECK");
  // Any other value ends the program at its start, and until then decides for
  // the check.
  BorrowCheckOptions options{.enforce =
                                 !enforce || std::string_view(enforce) != "0",
                             .require = on("GTI_REQUIRE_REGIONS"),
                             .proofHints = on("GTI_REGION_PROOF")};
  if (const char *const words = std::getenv("GTI_REGION_CHECK"))
    options.report = words;
  return options;
}

bool BorrowCheckOptions::asks(std::string_view word) const {
  return report && hasWord(*report, word);
}

RegionRecordMode BorrowCheckOptions::records() const {
  return report ? recordMode(*report) : RegionRecordMode::Disabled;
}

void printUnreachedTarget(const BorrowCheckOptions &options,
                          std::string_view target) {
  if (options.reports())
    std::cerr << "region-check NOT JUDGED: the build stopped before target "
              << target << '\n';
}

struct BuildRegionCheck::State {
  std::string setting;
  // One analysis can lower a program again; the last MIR counts.
  std::optional<RegionCheckReport> report;
  std::string text;
  bool keepsText = false;
  bool native = false;
  std::string callbackSummary;
  std::vector<Diagnostic> overlooked;

  bool asks(std::string_view name) const { return hasWord(setting, name); }

  void inspect(FrontendOptions &options) {
    keepsText = [] {
      const std::lock_guard lock(checkedMirMutex);
      return checkedMirWanted;
    }();
    native = options.borrowCheck.enforce;
    if (native) {
      options.regionObservation = {true, keepsText, asks("records")};
      return;
    }
    options.inspectMir = [this](RegionSchemeProvider &schemes,
                                const HirProgram &hir, const MirProgram &mir) {
      if (keepsText)
        text = MirPrinter().print(mir);
      const PhaseTimeScope timeScope("region-check");
      const UncountedWork uncounted;
      if (asks("callbacks")) {
        regions::GlobalEffectsTable effects;
        report = regions::checkWithCallbackEffects(
            hir, mir, schemes, asks("records"), "live", effects);
        std::size_t unknown = 0, obligations = 0;
        for (const auto &[key, row] : effects) {
          unknown += !row.known;
          obligations += row.obligations.size();
        }
        callbackSummary = "region-check callback comparison: rows=" +
                          std::to_string(effects.size()) +
                          " unknown=" + std::to_string(unknown) +
                          " obligations=" + std::to_string(obligations) + "\n";
        return;
      }
      report = checkRegions(hir, mir, schemes, asks("records"));
      settleRegionBodies(hir, mir, schemes, *report, asks("records"));
    };
  }

  const RegionCheckReport *observation(const FrontendResult &result) const {
    if (native)
      return result.regionObservation ? result.regionObservation->report.get()
                                      : nullptr;
    return report ? &*report : nullptr;
  }

  std::set<std::string> print(const FrontendResult &result) {
    {
      const std::lock_guard lock(checkedMirMutex);
      checkedMir =
          native ? (result.regionObservation ? result.regionObservation->mir
                                             : std::string())
                 : std::move(text);
    }
    const RegionCheckReport *checked = observation(result);
    std::string message =
        formatRegionCheck(result, checked, asks("all"), asks("beside-errors"));
    if (!overlooked.empty())
      message = formatPastRefusal(overlooked, message);
    std::cerr << message;
    const bool judged = !message.starts_with("region-check NOT JUDGED");
    if (judged && overlooked.empty() && result.inspectionGap.empty() &&
        result.hirValid && result.mirValid && !result.cancelled &&
        !result.hadSuppressedDiagnostics && checked && checked->hasMir)
      std::cerr << callbackSummary;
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
  if (!options.borrowCheck.reports())
    return false;
  auto made = std::make_unique<State>();
  made->setting = *options.borrowCheck.report;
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
  const auto *report = state->observation(result);
  if (state->asks("records") && report && result.hirValid)
    std::cerr << recordRegionRows(result, *report, part,
                                  recordMode(state->setting));
}

std::optional<std::set<std::string>> printRegionCheck(
    FrontendOptions options,
    const std::function<FrontendResult(const FrontendOptions &)> &analyze) {
  if (!options.borrowCheck.reports())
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
  state.setting = *options.borrowCheck.report;
  state.inspect(options);
  // Rows are compared with those of a build's own analysis.
  if (state.asks("records"))
    options.inspectionOnly = false;
  if (state.asks("past-refusals"))
    options.overlook = [&](const Diagnostic &error) {
      if (!replacedByRegionCheck(error))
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
  const auto *report = state.observation(checked);
  if (state.asks("records") && report && checked.hirValid)
    std::cerr << recordRegionRows(checked, *report, false,
                                  RegionRecordMode::CompareOnly);
  return judged;
}

} // namespace lang
