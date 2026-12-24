// Checks every body of a program and finds the relations signatures do not
// write (RFC 0021 LC-7).
//
// A body's result depends on its callees' inferred relations, so callees come
// first and a body is checked again when a callee's relations grow. They only
// grow and a signature has finitely many slots, so this ends at the least
// fixed point.

#include "body.h"

#include "gti/hir.h"
#include "gti/region_check.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <iostream>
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

class ProgramCheck {
public:
  ProgramCheck(const HirProgram &hir, const MirProgram &program,
               RegionSchemeProvider &schemes)
      : hir(hir), program(program), types(program, schemes) {}

  RegionCheckReport run() {
    const std::vector<Key> order = calleesFirst();
    std::deque<Key> pending(order.begin(), order.end());
    std::set<Key> queued(order.begin(), order.end());
    while (!pending.empty()) {
      const Key key = pending.front();
      pending.pop_front();
      queued.erase(key);
      RegionBodyReport &report = reports[key];
      const std::size_t before = report.inferred.size();
      check(key, report);
      if (report.inferred.size() == before)
        continue;
      inferred[key] = report.inferred;
      for (const Key &caller : callers[key])
        if (queued.insert(caller).second)
          pending.push_back(caller);
    }
    RegionCheckReport result;
    for (const Key &key : order)
      result.bodies.push_back(std::move(reports.at(key)));
    return result;
  }

private:
  const HirProgram &hir;
  const MirProgram &program;
  TypeTable types;
  InferredTable inferred;
  std::map<Key, std::vector<Key>> callers;
  std::map<Key, RegionBodyReport> reports;

  // A declaration and an empty function have nothing to check.
  static bool hasBody(const MirBody &body) {
    return std::any_of(body.blocks.begin(), body.blocks.end(),
                       [](const MirBlock &block) {
                         return !block.instructions.empty() ||
                                block.terminator.value.has_value();
                       });
  }

  std::vector<Key> calleesFirst() {
    std::map<Key, std::vector<Key>> callees;
    std::vector<Key> all;
    for (const MirBodyAddress &address : enumerateMirBodyAddresses(program)) {
      const MirBody *body = findMirBody(program, address);
      if (!body || !hasBody(*body))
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
    if (key.first == MirBodyKind::Constructor)
      return true;
    if (key.first != MirBodyKind::Function)
      return false;
    const MirFunctionInstance *function =
        program.findFunctionInstance(key.second);
    return function && !function->virtualMethod && !function->pureVirtual &&
           !function->overrideMethod &&
           function->linkage == LanguageLinkage::Gti;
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

  std::optional<SourceSpan> sourceOf(const MirBody &body,
                                     MirInstructionId id) const {
    if (!body.sourceDebug.tables || id == 0)
      return std::nullopt;
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.id != id)
          continue;
        const auto find = [&](const std::vector<SourceDebugAnchor> &anchors,
                              std::size_t wanted) -> std::optional<SourceSpan> {
          for (const SourceDebugAnchor &anchor : anchors)
            if (wanted != 0 && anchor.id == wanted)
              return anchor.source;
          return std::nullopt;
        };
        if (auto value =
                find(body.sourceDebug.tables->values, instruction.hirValue))
          return value;
        return find(body.sourceDebug.tables->statements,
                    instruction.hirStatement);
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
    const GeneratedBody generated =
        generateBody(hir, program, types, address, inferred);
    report.generateMicroseconds += since(start);
    const Problem &problem = generated.problem;
    report.points = problem.pointCount;
    report.regions = problem.regions.size();
    report.flows = problem.flows.size();
    report.loans = problem.loans.size();
    report.accesses = problem.accesses.size();
    report.unsupported = generated.unsupported;
    if (problem.blocks.empty())
      return;

    start = Clock::now();
    const Solution solution = solve(problem);
    report.solveMicroseconds += since(start);
    report.nodeVisits += solution.nodeVisits;
    start = Clock::now();
    report.verification = verifySolution(problem, solution);
    report.verifyMicroseconds += since(start);

    for (const Conflict &conflict : solution.conflicts) {
      const FlowOrigin &access = generated.accesses[conflict.access];
      report.errors.push_back(
          {.message = std::string(access.what) + " (i" +
                      std::to_string(access.instruction) +
                      ") conflicts with a borrow made at i" +
                      std::to_string(generated.loans[conflict.loan]),
           .instruction = access.instruction,
           .source = sourceOf(body, access.instruction
                                        ? access.instruction
                                        : generated.loans[conflict.loan]),
           .path = explain(generated, conflict.path)});
    }
    for (const MissingRelation &missing : solution.missing)
      infer(key, generated, missing, report);
    // What the callers provide can also prove what only `return` needs, such
    // as a parameter kept in the receiver and returned with it.
    const std::set<std::pair<Region, Region>> proven =
        closure(generated, report);
    for (const MissingRelation &missing : solution.missing)
      if (!proven.contains({missing.longer, missing.shorter}))
        relationError(body, generated, missing, report);

    // A body with an unsupported part is not judged: its errors can come from
    // what stands in for that part.
    report.verdict = !report.unsupported.empty() || report.verification
                         ? RegionVerdict::Unsupported
                     : report.errors.empty() ? RegionVerdict::Accepted
                                             : RegionVerdict::Rejected;
  }

  // LC-7: records a relation the callers must provide, if the signature
  // leaves the shorter lifetime unwritten. A slot of a type argument is the
  // callers' choice, so they can also be asked for `static`.
  void infer(const Key &key, const GeneratedBody &generated,
             const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    if (longer == generated.positionOf.end() || !publishes(key))
      return;
    std::pair relation{longer->second, staticSlotPosition};
    if (missing.shorter == staticRegion) {
      if (longer->second < generated.signature->names.size())
        return;
    } else {
      if (shorter == generated.positionOf.end() ||
          !generated.signature->unwritten[shorter->second])
        return;
      relation.second = shorter->second;
    }
    if (std::find(report.inferred.begin(), report.inferred.end(), relation) ==
        report.inferred.end())
      report.inferred.push_back(relation);
  }

  // The missing relations that follow from the declared and inferred ones.
  static std::set<std::pair<Region, Region>>
  closure(const GeneratedBody &generated, const RegionBodyReport &report) {
    std::set<std::pair<Region, Region>> proven;
    if (report.inferred.empty())
      return proven;
    std::map<std::size_t, Region> regionAt{{staticSlotPosition, staticRegion}};
    for (const auto &[region, position] : generated.positionOf)
      regionAt.emplace(position, region);
    std::map<Region, std::vector<Region>> shorter;
    for (const auto &[longer, shorterOne] : generated.problem.known)
      shorter[longer].push_back(shorterOne);
    for (const auto &[longer, shorterOne] : report.inferred)
      shorter[regionAt.at(longer)].push_back(regionAt.at(shorterOne));
    for (const auto &[start, unused] : shorter) {
      std::vector<Region> work{start};
      while (!work.empty()) {
        const Region region = work.back();
        work.pop_back();
        if (const auto next = shorter.find(region); next != shorter.end())
          for (const Region target : next->second)
            if (proven.emplace(start, target).second)
              work.push_back(target);
      }
    }
    return proven;
  }

  void relationError(const MirBody &body, const GeneratedBody &generated,
                     const MissingRelation &missing, RegionBodyReport &report) {
    const auto longer = generated.positionOf.find(missing.longer);
    const auto shorter = generated.positionOf.find(missing.shorter);
    const auto name = [&](Region region, auto position) -> std::string {
      if (region == staticRegion)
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
    report.errors.push_back({.message = name(missing.longer, longer) +
                                        " must outlive " +
                                        name(missing.shorter, shorter) +
                                        ", and the signature does not say so",
                             .instruction = at,
                             .source = sourceOf(body, at),
                             .path = explain(generated, missing.path)});
  }
};

} // namespace

RegionCheckReport checkRegions(const HirProgram &hir, const MirProgram &mir,
                               RegionSchemeProvider &schemes) {
  const auto start = Clock::now();
  RegionCheckReport report = ProgramCheck(hir, mir, schemes).run();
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

std::string formatRegionReport(const RegionCheckReport &report,
                               bool everyBody) {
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
  out << "region-check total: bodies=" << report.bodies.size()
      << " accepted=" << counts[0] << " rejected=" << counts[1]
      << " unsupported=" << counts[2] << " checks=" << total.rounds
      << " instructions=" << total.instructions << " points=" << total.points
      << " regions=" << total.regions << " flows=" << total.flows
      << " loans=" << total.loans << " accesses=" << total.accesses
      << " visits=" << total.nodeVisits
      << " generate-us=" << total.generateMicroseconds
      << " solve-us=" << total.solveMicroseconds
      << " verify-us=" << total.verifyMicroseconds << '\n';
  for (const auto &[reason, count] : reasons)
    out << "region-check unsupported: " << reason << ": " << count
        << " bodies\n";
  return out.str();
}

void printRegionCheck(
    FrontendOptions options,
    const std::function<FrontendResult(const FrontendOptions &)> &analyze) {
  const char *requested = std::getenv("GTI_REGION_CHECK");
  if (!requested)
    return;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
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
  // One analysis can lower a program again; the last MIR counts.
  RegionCheckReport report;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  const FrontendResult result = analyze(options);
  std::cerr << formatRegionReport(report, std::string_view(requested) == "all");
}

} // namespace lang
