// Checks every body of a program and finds the relations signatures do not
// write (RFC 0021 LC-7).
//
// A body's result depends on its callees' inferred relations, so callees come
// first and a body is checked again when a callee's relations grow. They only
// grow and a signature has finitely many slots, so this ends at the least
// fixed point. A coupled ambient proof can revoke a provisional need; that
// component is left unproven and the analysis restarts with fresh tables. The
// permanent blocked set grows on each restart, bounding those attempts.

#include "body.h"
#include "globals.h"
#include "override.h"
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

namespace lang {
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
               RegionSchemeProvider &schemes, bool digests)
      : hir(hir), program(program), schemes(schemes), digests(digests),
        types(program, schemes),
        writtenTypes(schemes.declarations(), hir.module(), program.target()) {
    for (const MirBodyAddress &address : program.incompleteBodies())
      incomplete.insert(findMirBody(program, address));
    initializing = findInitializing();
  }

  RegionCheckReport run(GlobalEffectsTable *comparison = nullptr,
                        std::string_view unit = {}) {
    if (auto result = runAttempt(comparison, unit))
      return std::move(*result);
    auto blocked = std::move(blockedGlobalProofs);
    for (;;) {
      // Rebuild every derived table, signature reference and report. Needs
      // inferred from an abandoned global proof must not reach any caller.
      ProgramCheck fresh(hir, program, schemes, digests);
      fresh.blockedGlobalProofs = std::move(blocked);
      if (auto result = fresh.runAttempt(comparison, unit))
        return std::move(*result);
      blocked = std::move(fresh.blockedGlobalProofs);
    }
  }

private:
  std::optional<RegionCheckReport> runAttempt(GlobalEffectsTable *comparison,
                                               std::string_view unit) {
    const std::vector<Key> order = calleesFirst();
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
        const bool revoked = std::ranges::any_of(before, [&](const auto &need) {
          return std::ranges::find(report.inferred, need) == report.inferred.end();
        }) || (lent && !lending.contains(key));
        if (revoked && globalCandidates.contains(key) &&
            !report.unsupported.empty() && !blockedGlobalProofs.contains(key)) {
          blockGlobalComponent(key);
          return std::nullopt;
        }
        if (report.inferred == before && lent == lending.contains(key))
          continue;
        inferred[key] = report.inferred;
        for (const Key &caller : callers[key])
          if (queued.insert(caller).second)
            pending.push_back(caller);
      }
      auto refreshed = programGlobalEffects(hir, program, types, localGlobals);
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
    std::vector<Key> listed = order;
    checkOverrides(listed);
    doubtCallers();
    for (auto &[key, report] : reports)
      if (report.verdict == RegionVerdict::Accepted) {
        const auto signature = signatures.find(key);
        report.row = determinedRegionRelations(
            signature == signatures.end() || !signature->second
                ? std::string()
                : numbering(*signature->second),
            report.inferred, lending.contains(key));
        if (const auto found = globalRows.find(key); found != globalRows.end())
          report.row.globals = found->second;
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
  TypeTable types;
  InferredTable inferred;
  GlobalEffectsTable localGlobals;
  GlobalEffectsTable globalRows;
  std::set<Key> globalCandidates;
  // This set only grows across fresh attempts, so revocation cannot loop.
  std::set<Key> blockedGlobalProofs;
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
  std::map<Key, RegionBodyReport> reports;
  // Bodies whose callers may have to provide something.
  std::set<Key> relating;
  std::map<Key, const SignatureShape *> signatures;
  // For each error of a body, the missing relation it is about, if any.
  using Relation = std::pair<Region, Region>;
  std::map<Key, std::vector<std::optional<Relation>>> errorRelations;
  const WrittenTypes writtenTypes;
  std::map<Key, std::optional<std::string>> writtenBodies;
  std::map<Key, BodyWrites> writes;
  // Bodies that lack a part of their source.
  std::set<const MirBody *> incomplete;
  std::set<const MirBody *> initializing;

  void blockGlobalComponent(const Key &key) {
    const auto reachable = [&](const auto &edges) {
      std::set<Key> seen{key};
      std::vector<Key> pending{key};
      while (!pending.empty()) {
        const Key next = pending.back();
        pending.pop_back();
        if (const auto found = edges.find(next); found != edges.end())
          for (const Key &neighbor : found->second)
            if (seen.insert(neighbor).second)
              pending.push_back(neighbor);
      }
      return seen;
    };
    const auto forward = reachable(callees);
    const auto backward = reachable(callers);
    // Include the revoking key even if transitive ambient effects cross an
    // otherwise singleton lifetime-call component.
    for (const Key &member : forward)
      if (backward.contains(member))
        blockedGlobalProofs.insert(member);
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
    for (std::size_t i = 0; i < report.errors.size(); ++i)
      if (i >= known->second.size() || !known->second[i] ||
          !provable.contains(*known->second[i]))
        certain.push_back(std::move(report.errors[i]));
    report.errors = std::move(certain);
    if (!report.errors.empty())
      return;
    report.verdict = RegionVerdict::Unsupported;
    ++report.unsupported["a call of a body that is not covered"];
  }

  // An override's signature is judged whatever its body does.
  void checkOverrides(std::vector<Key> &listed) {
    for (const MirFunctionInstance &function : program.functionInstances()) {
      if (function.virtualRoots.empty())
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
          else if (instruction.lambdaTarget)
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
      const auto generated = generateBody(hir, program, types, address, inferred,
                                          lending, sourceBody(key), writesOf(key));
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
            sites.emplace(instruction.id, prefix + std::to_string(sites.size()));
      const auto calls = bodyGlobalCallEffects(*body, hir, program, types, globalRows);
      const auto extra = bodyGlobalCallbackObligations(
          generated, solution, calls, types, hir, *body, program, globalRows, sites);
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
    return programGlobalEffects(hir, program, types, local);
  }

  void check(const Key &key, RegionBodyReport &report) {
    const MirBodyAddress address{.kind = key.first, .owner = key.second};
    const MirBody &body = *findMirBody(program, address);
    if (report.rounds++ == 0) {
      report.address = address;
      report.name = describe(key);
      report.instructions = body.instructionCount();
    }
    report.errors.clear();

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
    if (blockedGlobalProofs.contains(key))
      ++report.unsupported["global effects that revoke inferred lifetime facts"];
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
    constexpr std::string_view globalGuard = "a borrow of a mutable global";
    const bool onlyGlobalGuard =
        generated.unsupported.size() == 1 &&
        generated.unsupported.contains(std::string(globalGuard));
    localGlobals[key] = !blockedGlobalProofs.contains(key) &&
                                (generated.unsupported.empty() || onlyGlobalGuard) &&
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
          bodyGlobalCallEffects(body, hir, program, types, globalRows);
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
           .path = explain(key, generated, conflict.path)});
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
    for (const MissingRelation &missing : solution.missing)
      infer(key, generated, missing, report);
    // What the callers provide can also prove what only `return` needs, such
    // as a parameter kept in the receiver and returned with it.
    const std::set<std::pair<Region, Region>> proven =
        closure(generated, report.inferred);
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
      report.errors = std::move(certain);
      about = std::move(certainAbout);
    }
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
  }

  // LC-7: records a relation the callers must provide, if the signature
  // leaves the shorter lifetime unwritten. An input stored in a global has to
  // be `static`, which its own lifetime must say where it is written.
  void infer(const Key &key, const GeneratedBody &generated,
             const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    if (longer == generated.positionOf.end() || !publishes(key))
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
    if (inferred.empty())
      return proven;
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
  // an instance's analysis does make, inside a body, the program retains for
  // the check (HirLoweringScope::retainMadeSyntax).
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
      result = instance ? writtenTypes.reason(instance->source,
                                              owner(instance->owner),
                                              instance->body, judged)
                        : "a body without its source";
    };
    const auto initializers = [&](const ClassDecl *type, const HirBody &body) {
      result = writtenTypes.initializerReason(type, body);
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

  void relationError(const Key &key, const GeneratedBody &generated,
                     const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    const auto name = [&](Region region, auto position) -> std::string {
      if (region == staticRegion || generated.staticResults.contains(region))
        return "static";
      if (position == generated.positionOf.end())
        return "the result's lifetime";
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
         .message = name(missing.longer, longer) + " must outlive " +
                    name(missing.shorter, shorter) +
                    ", and the signature does not say so",
         .instruction = at,
         .source = std::move(source),
         .borrow = std::move(origin),
         .path = explain(key, generated, missing.path)});
  }
};

} // namespace

RegionCheckReport checkRegions(const HirProgram &hir, const MirProgram &mir,
                               RegionSchemeProvider &schemes, bool digests) {
  const auto start = Clock::now();
  RegionCheckReport report = ProgramCheck(hir, mir, schemes, digests).run();
  report.hasMir = true;
  report.microseconds = since(start);
  return report;
}

RegionCheckReport regions::checkWithCallbackEffects(
    const HirProgram &hir, const MirProgram &mir, RegionSchemeProvider &schemes,
    bool digests, std::string_view unit, GlobalEffectsTable &effects) {
  const auto start = Clock::now();
  auto report = ProgramCheck(hir, mir, schemes, digests).run(&effects, unit);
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
                                            compilation),
                         "beside-error ");
  }
  return formatRegionReport(*report, everyBody, &result.sources, compilation);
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
  bool keepsText = false;
  std::string callbackSummary;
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
