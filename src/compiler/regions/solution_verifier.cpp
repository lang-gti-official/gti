// Checks a borrow-check solution without the solver (RFC 0021, "The check,
// per body").
//
// The solver finds a least answer; this file only confirms that the answer is
// closed: every need, borrow, flow and step of control flow it should account
// for is in it, and every loan it finds held at a conflicting access was
// reported or has a proof that it cannot get there. An answer that is closed
// accepts nothing it should reject. Only problem.h is shared with the solver:
// which accesses touch a borrowed place is decided here once more.

#include "problem.h"

#include <algorithm>
#include <map>
#include <set>
#include <span>

namespace lang::regions {
namespace {

using Step = Projection::Kind;

// Two steps from the same storage.
enum class Meeting {
  // They lead to memory that is never the same.
  Apart,
  // They can lead to the same place, so the next steps decide.
  Together,
  // They lead to the same memory, seen in two ways. What follows on one side
  // says nothing about the other.
  Mixed,
};

Meeting meet(const Projection &one, const Projection &other) {
  const bool same = one.id == other.id;
  switch (one.kind) {
  case Step::Part:
    return other.kind == Step::Part && !same ? Meeting::Apart
                                             : Meeting::Together;
  case Step::ConstantElement:
    return other.kind == Step::ConstantElement && !same ? Meeting::Apart
                                                        : Meeting::Together;
  case Step::UnionMember:
    return other.kind == Step::UnionMember && !same ? Meeting::Mixed
                                                    : Meeting::Together;
  case Step::Element:
  case Step::SharedReference:
  case Step::MutableReference:
  case Step::Owner:
  case Step::Raw:
    return Meeting::Together;
  }
  return Meeting::Together;
}

// Whether an access to a place also touches what lies one step further.
bool reaches(AccessKind access, Step step) {
  switch (step) {
  case Step::Part:
  case Step::UnionMember:
  case Step::ConstantElement:
  case Step::Element:
    // The step stays inside the storage.
    return true;
  case Step::Owner:
    // What a place owns goes where the place goes.
    return true;
  case Step::MutableReference:
    // Reading or taking the only reference uses what it refers to. Replacing
    // or ending it leaves that alone.
    return access == AccessKind::Read || access == AccessKind::Exclusive;
  case Step::SharedReference:
  case Step::Raw:
    return false;
  }
  return true;
}

// Whether the access touches the borrowed place. `borrowed` and `accessed`
// start at the same storage.
bool touches(std::span<const Projection> borrowed, AccessKind access,
             std::span<const Projection> accessed) {
  while (!borrowed.empty() && !accessed.empty()) {
    const Meeting met = meet(borrowed.front(), accessed.front());
    if (met == Meeting::Apart)
      return false;
    if (met == Meeting::Mixed)
      break;
    borrowed = borrowed.subspan(1);
    accessed = accessed.subspan(1);
  }
  return std::ranges::all_of(borrowed, [&](const Projection &step) {
    return reaches(access, step.kind);
  });
}

class Checker {
public:
  Checker(const Problem &problem, const Solution &solution)
      : problem(problem), solution(solution) {}

  std::optional<std::string> run() {
    prepare();
    checkNeeds();
    if (error)
      return error;
    std::vector<bool> solved(problem.loans.size(), false);
    std::vector<bool> callerSolved(problem.regions.size(), false);
    for (const Conflict &conflict : solution.conflicts)
      reported.insert({conflict.loan, conflict.access});
    for (const Dismissal &dismissal : solution.dismissals)
      dismissed[{dismissal.loan, dismissal.access}] = dismissal.scope;
    for (const MissingRelation &missing : solution.missing)
      missingPairs.insert({missing.longer, missing.shorter});
    for (const Batch &batch : solution.batches) {
      // Check identities before using any source as an index. Each source
      // has one bit in one batch, even when it has many holdings.
      if (batch.sources.empty() || batch.sources.size() > 64)
        return "invalid batch size";
      for (const auto source : batch.sources) {
        if (batch.callers) {
          if (source >= callerSolved.size() || source == staticRegion ||
              !problem.regions[source].universal || callerSolved[source])
            return "invalid or repeated caller";
          callerSolved[source] = true;
        } else {
          if (source >= solved.size() || solved[source])
            return "invalid or repeated loan";
          solved[source] = true;
        }
      }
      for (const Holding &h : batch.holdings)
        if (h.region >= problem.regions.size() || h.loans == 0 ||
            (batch.sources.size() < 64 && (h.loans >> batch.sources.size())))
          return "invalid batch holding";
      load(batch);
      if (error)
        return error;
      checkClosed(batch);
      if (batch.callers)
        checkCallerSources(batch);
      else
        checkLoans(batch);
      if (error)
        return error;
    }
    checkUnsolvedLoans(solved);
    checkUnsolvedCallers(callerSolved);
    return error;
  }

private:
  const Problem &problem;
  const Solution &solution;
  std::optional<std::string> error;

  // Whether a point starts or ends its block, and where control goes.
  std::vector<std::vector<Point>> next;
  std::vector<std::vector<Point>> before;
  std::vector<std::vector<FlowIndex>> flowsFrom;
  std::set<std::pair<Region, Point>> mentioned;
  std::vector<std::vector<std::uint32_t>> accessesAt;
  std::vector<bool> observed;
  std::set<std::pair<LoanIndex, std::uint32_t>> reported;
  std::map<std::pair<LoanIndex, std::uint32_t>, std::uint32_t> dismissed;
  std::set<std::pair<Region, Region>> missingPairs;

  std::vector<std::vector<const Holding *>> holdingsOf;
  std::vector<Region> loaded;

  void fail(std::string message) {
    if (!error)
      error = std::move(message);
  }

  static bool within(const std::vector<PointRange> &ranges, Point point) {
    std::size_t low = 0;
    std::size_t high = ranges.size();
    while (low < high) {
      const std::size_t middle = (low + high) / 2;
      if (ranges[middle].last < point)
        low = middle + 1;
      else
        high = middle;
    }
    return low < ranges.size() && ranges[low].first <= point;
  }

  void prepare() {
    next.resize(problem.pointCount);
    before.resize(problem.pointCount);
    for (const Block &block : problem.blocks) {
      for (Point p = block.first; p < block.last; ++p) {
        next[p].push_back(p + 1);
        before[p + 1].push_back(p);
      }
      for (const std::uint32_t after : block.successors) {
        next[block.last].push_back(problem.blocks[after].first);
        before[problem.blocks[after].first].push_back(block.last);
      }
    }
    flowsFrom.resize(problem.regions.size());
    for (FlowIndex f = 0; f < problem.flows.size(); ++f) {
      const Flow &flow = problem.flows[f];
      flowsFrom[flow.longer].push_back(f);
      mentioned.insert({flow.longer, flow.at});
      mentioned.insert({flow.shorter, flow.at});
    }
    for (auto &flows : flowsFrom)
      std::sort(flows.begin(), flows.end(), [&](FlowIndex a, FlowIndex b) {
        return problem.flows[a].at < problem.flows[b].at;
      });
    for (const Loan &loan : problem.loans)
      mentioned.insert({loan.region, loan.issued});
    accessesAt.resize(problem.pointCount);
    for (std::uint32_t a = 0; a < problem.accesses.size(); ++a)
      accessesAt[problem.accesses[a].at].push_back(a);
    observed.assign(problem.regions.size(), false);
    for (const Variable &variable : problem.variables)
      for (const Region region : variable.observed)
        observed[region] = true;
    holdingsOf.resize(problem.regions.size());
  }

  // A range only checks incoming edges at its first point. Even a
  // straight-line successor can be the target of another branch.
  bool interiorStep(Point p) const {
    return next[p].size() == 1 && next[p].front() == p + 1 &&
           before[p + 1].size() == 1;
  }

  // A value needed on entry to a point was needed, or made, just before it.
  void checkNeed(const std::vector<PointRange> &live,
                 const std::vector<Point> &needs,
                 const std::vector<Point> &kills,
                 const std::vector<Point> *moreKills,
                 const std::vector<PointRange> *present) {
    const auto gone = [&](Point p) { return present && !within(*present, p); };
    const auto killed = [&](Point p) {
      return std::find(kills.begin(), kills.end(), p) != kills.end() ||
             (moreKills && std::find(moreKills->begin(), moreKills->end(), p) !=
                               moreKills->end());
    };
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (live[i].first > live[i].last || live[i].last >= problem.pointCount ||
          (i != 0 && live[i - 1].last >= live[i].first))
        return fail("a need range is malformed");
      for (Point p = live[i].first; p < live[i].last; ++p)
        if (!interiorStep(p))
          return fail("a need range crosses a block");
      for (const Point p : before[live[i].first])
        if (!within(live, p) && !killed(p) && !gone(p))
          return fail("a need does not reach back to its value");
    }
    for (const Point p : needs)
      if (!within(live, p) && !gone(p))
        return fail("a use is not a need");
  }

  // A value is there from where it is made until a move takes it.
  void checkPresent(const std::vector<PointRange> &present,
                    const Variable &variable) {
    const auto has = [](const std::vector<Point> &points, Point point) {
      return std::find(points.begin(), points.end(), point) != points.end();
    };
    const auto reaches = [&](Point from) {
      for (const Point after : next[from])
        if (!within(present, after))
          fail("a value is lost without a move");
    };
    if (!within(present, problem.blocks[problem.entry].first))
      fail("a value is lost at the start");
    for (const Point made : variable.definitions)
      reaches(made);
    for (const PointRange &range : present)
      for (Point p = range.first; p <= range.last && !error; ++p)
        if (p >= problem.pointCount)
          fail("a present range is malformed");
        else if (!has(variable.moves, p))
          reaches(p);
  }

  void checkNeeds() {
    if (solution.used.size() != problem.variables.size() ||
        solution.dropped.size() != problem.variables.size() ||
        solution.present.size() != problem.variables.size())
      return fail("needs are missing for a variable");
    for (std::size_t v = 0; v < problem.variables.size() && !error; ++v) {
      const Variable &variable = problem.variables[v];
      checkNeed(solution.used[v], variable.uses, variable.definitions, nullptr,
                nullptr);
      if (variable.observed.empty() || variable.drops.empty())
        continue;
      const bool moved = !variable.moves.empty();
      if (moved)
        checkPresent(solution.present[v], variable);
      checkNeed(solution.dropped[v], variable.drops, variable.definitions,
                &variable.moves, moved ? &solution.present[v] : nullptr);
    }
  }

  bool needed(Region region, Point point) const {
    const RegionInfo &info = problem.regions[region];
    if (info.universal)
      return true;
    if (info.variable == noVariable)
      return false;
    return within(solution.used[info.variable], point) ||
           (observed[region] && within(solution.dropped[info.variable], point));
  }

  void load(const Batch &batch) {
    for (const Region region : loaded)
      holdingsOf[region].clear();
    loaded.clear();
    for (const Holding &holding : batch.holdings) {
      if (holding.range.first > holding.range.last ||
          holding.range.last >= problem.pointCount)
        return fail("a holding is malformed");
      if (holdingsOf[holding.region].empty())
        loaded.push_back(holding.region);
      holdingsOf[holding.region].push_back(&holding);
    }
    for (const Region region : loaded)
      std::sort(holdingsOf[region].begin(), holdingsOf[region].end(),
                [](const Holding *a, const Holding *b) {
                  return a->range.first < b->range.first;
                });
  }

  // What the region holds at a point, by any holding that includes it.
  std::uint64_t heldAt(Region region, Point point) const {
    const auto &holdings = holdingsOf[region];
    auto at = std::upper_bound(
        holdings.begin(), holdings.end(), point,
        [](Point p, const Holding *h) { return p < h->range.first; });
    std::uint64_t held = 0;
    // Two holdings share at most the point where one hands over to the next.
    for (int back = 0; back < 3 && at != holdings.begin(); ++back) {
      --at;
      if (point <= (*at)->range.last)
        held |= (*at)->loans;
    }
    return held;
  }

  void checkClosed(const Batch &batch) {
    for (const Holding &holding : batch.holdings) {
      const Region region = holding.region;
      const auto lacks = [&](Region other, Point point) {
        return (holding.loans & ~heldAt(other, point)) != 0;
      };
      const auto &flows = flowsFrom[region];
      auto f = std::lower_bound(flows.begin(), flows.end(), holding.range.first,
                                [&](FlowIndex index, Point p) {
                                  return problem.flows[index].at < p;
                                });
      for (; f != flows.end() && problem.flows[*f].at <= holding.range.last;
           ++f)
        if (lacks(problem.flows[*f].shorter, problem.flows[*f].at))
          return fail("a flow is not accounted for");
      for (Point p = holding.range.first; p < holding.range.last; ++p)
        if (!interiorStep(p))
          return fail("a holding crosses a block");
      for (const Point p : next[holding.range.last])
        if (needed(region, p) && lacks(region, p))
          return fail("a step of control flow is not accounted for");
      if (problem.regions[region].writable &&
          !problem.regions[region].universal &&
          needed(region, holding.range.first))
        for (const Point p : before[holding.range.first])
          if ((needed(region, p) || mentioned.contains({region, p})) &&
              lacks(region, p))
            return fail("a relation made earlier is not accounted for");
    }
  }

  void checkLoans(const Batch &batch) {
    if (batch.sources.size() > 64)
      return fail("a batch is too large");
    for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
      const Loan &loan = problem.loans[batch.sources[bit]];
      if ((heldAt(loan.region, loan.issued) >> bit & 1) == 0)
        return fail("a borrow is not accounted for");
    }
    for (const Holding &holding : batch.holdings)
      for (Point p = holding.range.first; p <= holding.range.last; ++p) {
        if (accessesAt[p].empty() || !needed(holding.region, p))
          continue;
        for (const std::uint32_t access : accessesAt[p])
          for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
            const LoanIndex loan = batch.sources[bit];
            if ((holding.loans >> bit & 1) == 0 ||
                problem.accesses[access].through == loan ||
                !verifierConflicts(problem.loans[loan],
                                   problem.accesses[access]) ||
                reported.contains({loan, access}))
              continue;
            const auto proof = dismissed.find({loan, access});
            if (proof == dismissed.end())
              return fail("a conflict is not reported");
            if (!checkDismissal(batch, bit, access, proof->second))
              return fail("a conflict is dismissed without a proof");
          }
      }
  }

  // The scope contains every point a path from the borrow reaches with the
  // loan held, and not the access.
  bool checkDismissal(const Batch &batch, std::size_t bit, std::uint32_t access,
                      std::uint32_t scopeIndex) {
    const LoanIndex loan = batch.sources[bit];
    if (scopeIndex >= solution.scopes.size())
      return false;
    const auto &scope = solution.scopes[scopeIndex];
    // Binary search and endpoint checks require ordered, bounded ranges.
    // Every interior edge must be linear so no outgoing path is hidden.
    for (std::size_t i = 0; i < scope.size(); ++i) {
      const auto &range = scope[i];
      if (range.first > range.last || range.last >= problem.pointCount ||
          (i && scope[i - 1].last >= range.first))
        return false;
      for (Point p = range.first; p < range.last; ++p)
        if (!interiorStep(p))
          return false;
    }
    if (within(scope, problem.accesses[access].at))
      return false;
    if (closedScopes.contains({loan, scopeIndex}))
      return true;
    const auto held = [&](Point p) {
      for (const Holding &holding : batch.holdings)
        if ((holding.loans >> bit & 1) != 0 && holding.range.first <= p &&
            p <= holding.range.last && needed(holding.region, p))
          return true;
      return false;
    };
    const auto leaves = [&](Point p) {
      for (const Point after : next[p])
        if (!within(scope, after) && held(after))
          return true;
      return false;
    };
    if (leaves(problem.loans[loan].issued))
      return false;
    for (const PointRange &range : scope) {
      bool retired = false;
      for (const auto &[other, point] : problem.retired)
        retired |= other == loan && point == range.last;
      if (!retired && leaves(range.last))
        return false;
    }
    closedScopes.insert({loan, scopeIndex});
    return true;
  }
  std::set<std::pair<LoanIndex, std::uint32_t>> closedScopes;

  // A loan may be left out only if no access can conflict with it.
  void checkUnsolvedLoans(const std::vector<bool> &solved) {
    std::map<std::uint32_t, std::vector<std::uint32_t>> changes;
    std::set<std::uint32_t> accessed;
    std::vector<std::uint32_t> bodyEnds;
    for (std::uint32_t a = 0; a < problem.accesses.size(); ++a) {
      if (problem.accesses[a].kind == AccessKind::EndBody) {
        bodyEnds.push_back(a);
        continue;
      }
      accessed.insert(problem.accesses[a].place.root);
      if (problem.accesses[a].kind != AccessKind::Read)
        changes[problem.accesses[a].place.root].push_back(a);
    }
    for (LoanIndex l = 0; l < problem.loans.size(); ++l) {
      if (solved[l])
        continue;
      const Loan &loan = problem.loans[l];
      if (loan.observe)
        return fail("an observed borrow was not solved");
      if (loan.exclusive && accessed.contains(loan.place.root))
        return fail("an exclusive borrow was not solved");
      for (const std::uint32_t access : bodyEnds)
        if (verifierConflicts(loan, problem.accesses[access]))
          return fail("a borrow of a local was not solved");
      if (const auto found = changes.find(loan.place.root);
          found != changes.end())
        for (const std::uint32_t access : found->second)
          if (verifierConflicts(loan, problem.accesses[access]))
            return fail("a borrow was not solved");
    }
  }

  bool provides(Region longer, Region shorter) const {
    std::set<Region> reached{longer};
    std::vector<Region> pending{longer};
    while (!pending.empty()) {
      const Region region = pending.back();
      pending.pop_back();
      if (region == shorter || region == staticRegion)
        return true;
      for (const auto &[from, to] : problem.known)
        if (from == region && reached.insert(to).second)
          pending.push_back(to);
    }
    return false;
  }

  void checkCallerSources(const Batch &batch) {
    if (batch.sources.size() > 64)
      return fail("a batch is too large");
    for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
      const Region caller = batch.sources[bit];
      if (problem.regions[caller].observe)
        for (const Block &block : problem.blocks)
          if ((heldAt(caller, block.first) >> bit & 1) == 0)
            return fail("an observed caller source is not accounted for");
      for (const FlowIndex f : flowsFrom[caller])
        if ((heldAt(caller, problem.flows[f].at) >> bit & 1) == 0)
          return fail("a caller lifetime is not accounted for");
      for (const Region region : loaded) {
        if (!problem.regions[region].universal)
          continue;
        for (const Holding *holding : holdingsOf[region])
          if ((holding->loans >> bit & 1) != 0) {
            if (!missingPairs.contains({caller, region}) &&
                !provides(caller, region))
              return fail("a missing relation is not reported");
            break;
          }
      }
    }
  }

  void checkUnsolvedCallers(const std::vector<bool> &solved) {
    for (Region caller = 0; caller < problem.regions.size(); ++caller) {
      if (!problem.regions[caller].universal || solved[caller] ||
          caller == staticRegion)
        continue;
      if (problem.regions[caller].observe)
        return fail("an observed caller lifetime was not solved");
      std::set<Region> reached{caller};
      std::vector<Region> pending{caller};
      while (!pending.empty()) {
        const Region region = pending.back();
        pending.pop_back();
        if (problem.regions[region].universal && !provides(caller, region))
          return fail("a caller lifetime was not solved");
        for (const FlowIndex f : flowsFrom[region])
          if (reached.insert(problem.flows[f].shorter).second)
            pending.push_back(problem.flows[f].shorter);
      }
    }
  }
};

} // namespace

bool verifierConflicts(const Loan &loan, const Access &access) {
  if (access.kind == AccessKind::EndBody)
    // All storage of the body ends, whatever the access names.
    return loan.local && touches(loan.place.projections, AccessKind::End, {});
  if (loan.place.root != access.place.root)
    return false;
  // Any number of read-only uses can share a place.
  const bool changes = access.kind != AccessKind::Read;
  return (loan.exclusive || changes) &&
         touches(loan.place.projections, access.kind, access.place.projections);
}

std::optional<std::string> verifySolution(const Problem &problem,
                                          const Solution &solution) {
  return Checker(problem, solution).run();
}

} // namespace lang::regions
