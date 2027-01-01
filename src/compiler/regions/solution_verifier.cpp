// Checks a borrow-check solution without the solver (RFC 0021, "The check,
// per body").
//
// The solver finds a least answer; this file only confirms that the answer is
// closed: every need, borrow, flow and step of control flow it should account
// for is in it, and every loan it finds held at a conflicting access was
// reported or has a proof that it cannot get there. An answer that is closed
// accepts nothing it should reject. Only problem.h is shared with the solver.

#include "problem.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace lang::regions {
namespace {

class Checker {
public:
  Checker(const Problem &problem, const Solution &solution)
      : problem(problem), solution(solution) {}

  std::optional<std::string> run() {
    if (solution.invalidOpening)
      return "could not index a restored slot";
    prepare();
    if (error)
      return error;
    checkNeeds();
    if (error)
      return error;
    if (!problem.openings.empty())
      checkOpenings();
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
    if (!problem.openings.empty() &&
        std::ranges::find(solved, false) != solved.end())
      return "missing a loan at a restored slot";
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
  // Index each required transfer independently of the solver. A protection
  // carries the same bits as an ordinary flow, without adding a relation.
  struct Transfer {
    Point at;
    Region target;
  };
  std::vector<std::vector<Transfer>> flowsFrom;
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
    for (const Flow &flow : problem.flows) {
      flowsFrom[flow.longer].push_back({flow.at, flow.shorter});
      mentioned.insert({flow.longer, flow.at});
      mentioned.insert({flow.shorter, flow.at});
    }
    for (auto &flows : flowsFrom)
      std::sort(flows.begin(), flows.end(),
                [](Transfer a, Transfer b) { return a.at < b.at; });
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

  void checkOpenings() {
    std::set<std::pair<Point, std::uint32_t>> positions;
    std::set<Region> opened, results;
    for (const OpenedSlot &slot : problem.openings) {
      if (slot.at >= problem.pointCount || !slot.opaque ||
          slot.opaque >= problem.regions.size() ||
          slot.result >= problem.regions.size() ||
          !positions.emplace(slot.at, slot.position).second ||
          !opened.insert(slot.opaque).second ||
          !results.insert(slot.result).second)
        return fail("invalid restored slot identity");
      const auto &info = problem.regions[slot.opaque];
      if (info.universal || info.writable || info.variable != noVariable ||
          slot.suppliers.empty() || slot.result == staticRegion ||
          problem.regions[slot.result].universal ||
          problem.regions[slot.result].variable >= problem.variables.size())
        return fail("invalid restored slot shape");
      const Variable &owner =
          problem.variables[problem.regions[slot.result].variable];
      if (std::count(owner.regions.begin(), owner.regions.end(), slot.result) !=
              1 ||
          std::count(owner.definitions.begin(), owner.definitions.end(),
                     slot.at) != 1)
        return fail("restored result not defined by the opening");
      const auto &uses = flowsFrom[slot.opaque];
      if (uses.size() != 1 || uses.front().at != slot.at ||
          uses.front().target != slot.result)
        return fail("missing transfer into the restored result");
    }
    for (auto [a, b] : problem.known)
      if (opened.contains(a) || opened.contains(b))
        return fail("restored slot used as a known relation");
    for (const Loan &loan : problem.loans)
      if (opened.contains(loan.region))
        return fail("loan introduced into a restored slot");
    for (const Flow &flow : problem.flows)
      if (opened.contains(flow.shorter))
        return fail("outlives relation into a restored slot");
    // Reconstruct the transient inputs independently from the original
    // flows and issues. A protection never counts as an input.
    const auto available = [&](Region r, Point at) {
      const RegionInfo &info = problem.regions[r];
      return (info.universal || info.variable < problem.variables.size()) &&
             needed(r, at);
    };
    std::map<Region, std::set<Point>> events;
    for (const auto &loan : problem.loans)
      events[loan.region].insert(loan.issued);
    std::set<Region> ungrounded;
    std::set<Region> evaluated;
    for (const auto &slot : problem.openings)
      evaluated.insert(slot.evaluated.begin(), slot.evaluated.end());
    for (const auto &flow : problem.flows) {
      if (!evaluated.contains(flow.shorter))
        continue;
      events[flow.shorter].insert(flow.at);
      // A conservative superset of liveness does not prove an actual use.
      if (!available(flow.longer, flow.at) ||
          (!problem.regions[flow.longer].universal &&
           std::ranges::count(
               problem.variables[problem.regions[flow.longer].variable].uses,
               flow.at) == 0))
        ungrounded.insert(flow.shorter);
    }
    std::set<Region> changed;
    for (const OpenedSlot &slot : problem.openings) {
      std::set<Region> sources;
      std::set<Region> operands(slot.evaluated.begin(), slot.evaluated.end());
      if (operands.size() != slot.evaluated.size())
        return fail("duplicate evaluated operand");
      for (Region r : operands) {
        if (r >= problem.regions.size() || opened.contains(r) ||
            ungrounded.contains(r) ||
            problem.regions[r].variable != noVariable ||
            problem.regions[r].universal || problem.regions[r].writable ||
            events[r] != std::set<Point>{slot.at} ||
            std::ranges::any_of(
                flowsFrom[r], [&](auto edge) { return edge.at != slot.at; }) ||
            std::ranges::find(slot.suppliers, r) == slot.suppliers.end())
          return fail("invalid transient supplier");
      }
      for (Region source : slot.suppliers) {
        if (source >= problem.regions.size() ||
            (!operands.contains(source) && !available(source, slot.at)) ||
            !sources.insert(source).second || source == slot.result)
          return fail("invalid supplier of a restored slot");
        flowsFrom[source].push_back({slot.at, slot.opaque});
        changed.insert(source);
        mentioned.insert({source, slot.at});
      }
    }
    for (Region source : changed)
      std::sort(flowsFrom[source].begin(), flowsFrom[source].end(),
                [](Transfer a, Transfer b) { return a.at < b.at; });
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
      auto f =
          std::lower_bound(flows.begin(), flows.end(), holding.range.first,
                           [](Transfer edge, Point p) { return edge.at < p; });
      for (; f != flows.end() && f->at <= holding.range.last; ++f)
        if (lacks(f->target, f->at))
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
                !conflicts(problem.loans[loan], problem.accesses[access]) ||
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
      if (loan.exclusive && accessed.contains(loan.place.root))
        return fail("an exclusive borrow was not solved");
      for (const std::uint32_t access : bodyEnds)
        if (conflicts(loan, problem.accesses[access]))
          return fail("a borrow of a local was not solved");
      if (const auto found = changes.find(loan.place.root);
          found != changes.end())
        for (const std::uint32_t access : found->second)
          if (conflicts(loan, problem.accesses[access]))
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
      for (const Transfer f : flowsFrom[caller])
        if ((heldAt(caller, f.at) >> bit & 1) == 0)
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
    // Follow the verifier's own transfer graph, including protections
    // reconstructed from the openings rather than the solver's batches.
    std::set<Region> opaque;
    for (const auto &slot : problem.openings)
      opaque.insert(slot.opaque);
    for (Region caller = 0; caller < problem.regions.size(); ++caller) {
      if (!problem.regions[caller].universal || solved[caller] ||
          caller == staticRegion)
        continue;
      std::set<Region> reached{caller};
      std::vector<Region> pending{caller};
      while (!pending.empty()) {
        const Region region = pending.back();
        pending.pop_back();
        if (!opaque.empty() && opaque.contains(region))
          return fail("a caller protecting a restored slot was not solved");
        if (problem.regions[region].universal && !provides(caller, region))
          return fail("a caller lifetime was not solved");
        for (const Transfer f : flowsFrom[region])
          if (reached.insert(f.target).second)
            pending.push_back(f.target);
      }
    }
  }
};

} // namespace

std::optional<std::string> verifySolution(const Problem &problem,
                                          const Solution &solution) {
  return Checker(problem, solution).run();
}

// Independently walk backwards from every use to all reaching definitions.
// Crossing the opening keeps a literal usable, but a read on the far side
// belongs to an earlier invocation, even when it names the very same slot.
bool verifyStorage(const Problem &p, const StorageInventory &inventory) {
  using K = StorageEffect::Kind;
  if (p.entry >= p.blocks.size() || inventory.effects.size() != p.pointCount)
    return false;
  std::map<Region, Point> opened;
  std::set<Point> operations;
  for (const auto &s : p.openings) {
    if (s.opaque == staticRegion || s.opaque >= p.regions.size() ||
        s.at >= p.pointCount || !opened.emplace(s.opaque, s.at).second)
      return false;
    operations.insert(s.at);
  }
  std::vector<std::vector<Point>> before(p.pointCount);
  std::vector<bool> reached(p.blocks.size());
  const auto start = p.blocks[p.entry].first;
  std::vector<std::uint32_t> visit{p.entry};
  while (!visit.empty()) {
    auto b = visit.back();
    visit.pop_back();
    if (reached[b])
      continue;
    reached[b] = true;
    const auto &block = p.blocks[b];
    for (Point at = block.first; at < block.last; ++at)
      before[at + 1].push_back(at);
    for (auto s : block.successors) {
      before[p.blocks[s].first].push_back(block.last);
      visit.push_back(s);
    }
  }
  for (Point at = 0; at < p.pointCount; ++at) {
    const auto &row = inventory.effects[at];
    if (!row || (operations.contains(at) && !row->empty()))
      return false;
    std::set<Carrier> written;
    for (const auto &e : *row) {
      if (e.kind == K::Close) {
        if (e.value != 0 || row->size() != 1 || !opened.contains(e.source))
          return false;
        continue;
      }
      if (e.value >= inventory.carriers)
        return false;
      if (e.kind != K::Store && !written.insert(e.value).second)
        return false;
      if (e.kind == K::Read || e.kind == K::Store) {
        if (!opened.contains(e.source))
          return false;
      } else if (e.kind == K::Copy) {
        if (e.source >= inventory.carriers)
          return false;
      } else if ((e.kind != K::Kill && e.kind != K::Static) || e.source != 0)
        return false;
    }
  }
  // Check both that the operation dominates the use and that nothing
  // revoked it since. Entry also has a predecessor outside this body.
  auto active = [&](Point use, Region slot) {
    std::set<Point> seen;
    std::vector<Point> todo{use};
    while (!todo.empty()) {
      Point at = todo.back();
      todo.pop_back();
      if (!seen.insert(at).second)
        continue;
      if (at == start)
        return false;
      for (Point prior : before[at]) {
        if (prior == opened.at(slot))
          continue;
        for (const auto &e : *inventory.effects[prior])
          if (e.kind == K::Close && e.source == slot)
            return false;
        todo.push_back(prior);
      }
    }
    return true;
  };
  auto authorized = [&](Point use, Region slot, Carrier value) {
    using Demand = std::tuple<Point, Carrier, bool>;
    std::set<Demand> seen;
    std::vector<Demand> todo{{use, value, false}};
    while (!todo.empty()) {
      auto [at, id, stale] = todo.back();
      todo.pop_back();
      if (!seen.emplace(at, id, stale).second)
        continue;
      if (at == start)
        return false;
      for (Point prior : before[at]) {
        const auto &effects = *inventory.effects[prior];
        auto i = std::find_if(
            effects.begin(), effects.end(), [&](const StorageEffect &e) {
              return e.kind != K::Store && e.kind != K::Close && e.value == id;
            });
        if (i == effects.end()) {
          todo.emplace_back(prior, id, stale || prior == opened.at(slot));
        } else if (i->kind == K::Copy) {
          todo.emplace_back(prior, i->source, stale);
        } else if (i->kind != K::Static &&
                   (i->kind != K::Read || i->source != slot || stale)) {
          return false;
        }
      }
    }
    return true;
  };
  for (std::size_t b = 0; b < p.blocks.size(); ++b) {
    if (!reached[b])
      continue;
    for (Point at = p.blocks[b].first; at <= p.blocks[b].last; ++at)
      for (const auto &e : *inventory.effects[at]) {
        if ((e.kind == K::Read || e.kind == K::Store || e.kind == K::Close) &&
            !active(at, e.source))
          return false;
        if (e.kind == K::Store && !authorized(at, e.source, e.value))
          return false;
      }
  }
  return true;
}

// Independent replay. Trace backwards from incoming edges at block
// granularity, then saturate a pair of sets of bounds. Check each borrowed
// place separately, including loans that have no conflicting access.
bool verifyFreshOpenings(const Problem &p, const Solution &s,
                         const ReentryInventory &facts) {
  if (p.openings.empty() || s.invalidOpening ||
      facts.loans.size() != p.loans.size() || !facts.requirements)
    return false;
  for (auto [a, b] : *facts.requirements)
    if (a >= p.regions.size() || b >= p.regions.size())
      return false;
  using Index = std::size_t;
  std::vector<std::vector<Index>> previous(p.blocks.size());
  for (Index i = 0; i < p.blocks.size(); ++i)
    for (Index successor : p.blocks[i].successors)
      previous.at(successor).push_back(i);
  std::vector<std::vector<const Holding *>> carried(p.loans.size());
  for (auto &batch : s.batches) {
    if (batch.callers)
      continue;
    for (Index bit = 0; bit < batch.sources.size(); ++bit)
      for (auto &h : batch.holdings)
        if ((h.loans >> bit) & 1)
          carried[batch.sources[bit]].push_back(&h);
  }
  for (Index l = 0; l < carried.size(); ++l) {
    if (!facts.loans[l] || carried[l].empty())
      return false;
    const auto &place = *facts.loans[l];
    if (place.place != p.loans[l].place || place.issued != p.loans[l].issued)
      return false;
    for (auto r : place.exposed)
      if (r >= p.regions.size())
        return false;
  }
  for (auto &x : p.openings) {
    Index block = 0;
    while (block < p.blocks.size() && p.blocks[block].last < x.at)
      ++block;
    if (block == p.blocks.size() || x.at < p.blocks[block].first)
      return false;
    std::set<Point> back;
    for (Index pred : previous[block]) {
      std::set<Index> seen{pred};
      std::vector<Index> work{pred};
      while (!work.empty() && !seen.contains(block)) {
        Index i = work.back();
        work.pop_back();
        for (auto b : previous[i])
          if (seen.insert(b).second)
            work.push_back(b);
      }
      if (seen.contains(block))
        back.insert(p.blocks[block].first == x.at ? p.blocks[pred].last
                                                  : x.at - 1);
    }
    if (back.empty())
      continue;
    std::set<Region> upper{x.opaque}, lower{x.opaque};
    for (bool more = true; more;) {
      more = false;
      auto demand = [&](Region a, Region b) {
        if (upper.contains(b))
          more |= upper.insert(a).second;
        if (lower.contains(a))
          more |= lower.insert(b).second;
      };
      for (auto &slot : p.openings)
        demand(slot.result, slot.opaque);
      for (auto [a, b] : *facts.requirements)
        demand(a, b);
      for (auto [a, b] : p.known)
        demand(a, b);
      for (auto &edge : p.flows)
        demand(edge.longer, edge.shorter);
    }
    if (lower.contains(staticRegion))
      return false;
    std::set<Region> live;
    for (Region r = 0; r < p.regions.size(); ++r)
      if (p.regions[r].universal)
        live.insert(r);
    for (Index i = 0; i < p.variables.size(); ++i) {
      auto at = [&](auto &ranges) {
        for (auto interval : ranges)
          if (interval.first <= x.at && x.at <= interval.last)
            return true;
        return false;
      };
      if (at(s.used[i]))
        live.insert(p.variables[i].regions.begin(),
                    p.variables[i].regions.end());
      if (at(s.dropped[i]))
        live.insert(p.variables[i].observed.begin(),
                    p.variables[i].observed.end());
    }
    for (Index i = 0; i < carried.size(); ++i) {
      bool reaches = false;
      for (auto *h : carried[i])
        if (live.contains(h->region)) {
          auto it = back.lower_bound(h->range.first);
          if (it != back.end() && *it <= h->range.last)
            reaches = true;
        }
      if (reaches)
        for (Region r : facts.loans[i]->exposed)
          if (upper.contains(r) && lower.contains(r))
            return false;
    }
    for (auto r : live)
      if (upper.contains(r) && lower.contains(r))
        return false;
  }
  return true;
}

} // namespace lang::regions
