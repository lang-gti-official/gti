// The control-flow-sensitive solver of RFC 0021 LC-5.
//
// A node is "what region r holds from one step to the next": it starts where
// a flow changes r, or where r becomes needed at the start of a block. Loans
// move between nodes along control flow and across flows, 64 at a time as
// bits. Work is proportional to the nodes the 64 reach, so a loan that lives
// in one expression costs that expression only.
//
// Going forward is enough for a region whose loans arrive with a new value.
// A writable region can also receive loans through an alias after it was
// related to another region, so its loans go backward to where the relation
// was made. That may pretend a loan is held before the borrow. The scope
// check repairs it: a loan counts at an access only if some path from the
// borrow to the access holds it at every step.

#include "problem.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <unordered_map>
#include <unordered_set>

namespace lang::regions {
namespace {

using Node = std::uint32_t;
inline constexpr std::uint32_t none = ~std::uint32_t{0};
using Ranges = std::vector<PointRange>;

// The range that contains `point`, or none.
std::uint32_t rangeAt(const Ranges &ranges, Point point) {
  auto after = std::upper_bound(
      ranges.begin(), ranges.end(), point,
      [](Point value, const PointRange &range) { return value < range.first; });
  if (after == ranges.begin())
    return none;
  --after;
  return after->last < point
             ? none
             : static_cast<std::uint32_t>(after - ranges.begin());
}

void normalize(Ranges &ranges, const std::vector<std::uint32_t> &blockOf) {
  std::sort(ranges.begin(), ranges.end(),
            [](const PointRange &a, const PointRange &b) {
              return a.first != b.first ? a.first < b.first : a.last < b.last;
            });
  std::size_t kept = 0;
  for (const PointRange range : ranges) {
    if (kept != 0) {
      PointRange &last = ranges[kept - 1];
      if (range.first <= last.last ||
          (range.first == last.last + 1 &&
           blockOf[range.first] == blockOf[last.last])) {
        last.last = std::max(last.last, range.last);
        continue;
      }
    }
    ranges[kept++] = range;
  }
  ranges.resize(kept);
}

class Solver {
public:
  explicit Solver(const Problem &problem) : problem(problem) {}

  Solution run() {
    indexBlocks();
    findNeeds();
    indexEvents();
    solveLoans();
    solveCallers();
    return std::move(result);
  }

private:
  const Problem &problem;
  Solution result;

  std::vector<std::uint32_t> blockOf;
  std::vector<std::vector<std::uint32_t>> predecessors;
  Ranges wholeBlocks;
  // Per variable, where an observed region is needed.
  std::vector<Ranges> usedOrDropped;
  std::vector<bool> observed;

  // Events: the points at which a flow or a borrow mentions a region, sorted
  // by region and point.
  std::vector<Region> eventRegion;
  std::vector<Point> eventPoint;
  std::vector<std::uint32_t> firstEvent;
  // Range nodes follow the event nodes.
  std::vector<Node> firstRange;
  Node nodeCount = 0;
  std::vector<Region> rangeRegion;
  // Flows by the event of their longer side.
  std::vector<FlowIndex> flowOrder;
  std::vector<std::uint32_t> firstFlow;
  std::vector<Node> flowTarget;
  std::vector<Node> loanNode;

  std::vector<std::uint64_t> held;
  std::vector<bool> queued;
  std::vector<Node> touched;
  std::vector<Node> work;

  std::vector<std::uint32_t> accessOrder;

  void indexBlocks() {
    blockOf.assign(problem.pointCount, 0);
    predecessors.resize(problem.blocks.size());
    for (std::uint32_t b = 0; b < problem.blocks.size(); ++b) {
      const Block &block = problem.blocks[b];
      for (Point p = block.first; p <= block.last; ++p)
        blockOf[p] = b;
      wholeBlocks.push_back({block.first, block.last});
      for (const std::uint32_t next : block.successors)
        predecessors[next].push_back(b);
    }
  }

  // Backward liveness of one variable from `ends`, stopping after `kills`.
  Ranges liveFrom(const std::vector<Point> &ends, std::vector<Point> kills,
                  std::vector<std::uint32_t> &seen, std::uint32_t mark) {
    Ranges live;
    if (ends.empty())
      return live;
    std::sort(kills.begin(), kills.end());
    std::vector<std::uint32_t> pending;
    // Live on entry to `last`; returns whether the block's entry is live.
    const auto walk = [&](std::uint32_t b, Point last) {
      const Point first = problem.blocks[b].first;
      const auto kill = std::lower_bound(kills.begin(), kills.end(), last);
      if (kill != kills.begin() && *(kill - 1) >= first) {
        live.push_back({*(kill - 1) + 1, last});
        return false;
      }
      live.push_back({first, last});
      return true;
    };
    const auto enter = [&](std::uint32_t b) {
      for (const std::uint32_t before : predecessors[b])
        if (seen[before] != mark) {
          seen[before] = mark;
          pending.push_back(before);
        }
    };
    for (const Point end : ends)
      if (walk(blockOf[end], end))
        enter(blockOf[end]);
    while (!pending.empty()) {
      const std::uint32_t b = pending.back();
      pending.pop_back();
      const Point last = problem.blocks[b].last;
      if (std::binary_search(kills.begin(), kills.end(), last))
        continue;
      if (walk(b, last))
        enter(b);
    }
    normalize(live, blockOf);
    return live;
  }

  // Forward from each value of the variable to the moves that take it.
  Ranges presentIn(const Variable &variable, std::vector<std::uint32_t> &seen,
                   std::uint32_t mark) {
    std::vector<Point> definitions = variable.definitions;
    std::sort(definitions.begin(), definitions.end());
    std::vector<Point> moves;
    for (const Point move : variable.moves)
      if (!std::binary_search(definitions.begin(), definitions.end(), move))
        moves.push_back(move);
    std::sort(moves.begin(), moves.end());
    Ranges present;
    std::vector<std::uint32_t> pending;
    const auto enter = [&](std::uint32_t b) {
      if (seen[b] != mark) {
        seen[b] = mark;
        pending.push_back(b);
      }
    };
    const auto leave = [&](std::uint32_t b) {
      for (const std::uint32_t after : problem.blocks[b].successors)
        enter(after);
    };
    const auto walk = [&](std::uint32_t b, Point first) {
      const Point last = problem.blocks[b].last;
      const auto move = std::lower_bound(moves.begin(), moves.end(), first);
      if (move != moves.end() && *move <= last) {
        present.push_back({first, *move});
        return;
      }
      present.push_back({first, last});
      leave(b);
    };
    enter(problem.entry);
    for (const Point made : definitions)
      if (const std::uint32_t b = blockOf[made]; made == problem.blocks[b].last)
        leave(b);
      else
        walk(b, made + 1);
    while (!pending.empty()) {
      const std::uint32_t b = pending.back();
      pending.pop_back();
      walk(b, problem.blocks[b].first);
    }
    normalize(present, blockOf);
    return present;
  }

  static Ranges common(const Ranges &one, const Ranges &other) {
    Ranges both;
    for (std::size_t i = 0, j = 0; i < one.size() && j < other.size();) {
      const Point first = std::max(one[i].first, other[j].first);
      const Point last = std::min(one[i].last, other[j].last);
      if (first <= last)
        both.push_back({first, last});
      ++(one[i].last < other[j].last ? i : j);
    }
    return both;
  }

  void findNeeds() {
    const std::size_t count = problem.variables.size();
    std::vector<std::uint32_t> seen(problem.blocks.size(), 0);
    std::uint32_t mark = 0;
    result.used.resize(count);
    result.dropped.resize(count);
    result.present.resize(count);
    usedOrDropped.resize(count);
    observed.assign(problem.regions.size(), false);
    for (std::size_t v = 0; v < count; ++v) {
      const Variable &variable = problem.variables[v];
      result.used[v] =
          liveFrom(variable.uses, variable.definitions, seen, ++mark);
      if (variable.observed.empty() || variable.drops.empty())
        continue;
      for (const Region region : variable.observed)
        observed[region] = true;
      std::vector<Point> kills = variable.definitions;
      kills.insert(kills.end(), variable.moves.begin(), variable.moves.end());
      result.dropped[v] =
          liveFrom(variable.drops, std::move(kills), seen, ++mark);
      if (!variable.moves.empty()) {
        result.present[v] = presentIn(variable, seen, ++mark);
        result.dropped[v] = common(result.dropped[v], result.present[v]);
      }
      usedOrDropped[v] = result.used[v];
      usedOrDropped[v].insert(usedOrDropped[v].end(), result.dropped[v].begin(),
                              result.dropped[v].end());
      normalize(usedOrDropped[v], blockOf);
    }
  }

  // Where the region is needed.
  const Ranges &needs(Region region) const {
    static const Ranges nowhere;
    const RegionInfo &info = problem.regions[region];
    if (info.universal)
      return wholeBlocks;
    if (info.variable == noVariable)
      return nowhere;
    return observed[region] ? usedOrDropped[info.variable]
                            : result.used[info.variable];
  }

  Node eventAt(Region region, Point point) const {
    const auto begin = eventPoint.begin();
    const auto found = std::lower_bound(begin + firstEvent[region],
                                        begin + firstEvent[region + 1], point);
    assert(found != begin + firstEvent[region + 1] && *found == point);
    return static_cast<Node>(found - begin);
  }

  void indexEvents() {
    std::vector<std::pair<Region, Point>> events;
    events.reserve(problem.flows.size() * 2 + problem.loans.size());
    for (const Flow &flow : problem.flows) {
      events.emplace_back(flow.longer, flow.at);
      events.emplace_back(flow.shorter, flow.at);
    }
    for (const Loan &loan : problem.loans)
      events.emplace_back(loan.region, loan.issued);
    std::sort(events.begin(), events.end());
    events.erase(std::unique(events.begin(), events.end()), events.end());
    const std::size_t regions = problem.regions.size();
    firstEvent.assign(regions + 1, 0);
    eventRegion.reserve(events.size());
    eventPoint.reserve(events.size());
    for (const auto &[region, point] : events) {
      ++firstEvent[region + 1];
      eventRegion.push_back(region);
      eventPoint.push_back(point);
    }
    for (std::size_t r = 0; r < regions; ++r)
      firstEvent[r + 1] += firstEvent[r];

    nodeCount = static_cast<Node>(events.size());
    firstRange.resize(regions);
    for (Region r = 0; r < regions; ++r) {
      firstRange[r] = nodeCount;
      // An observed caller is itself a source even without a flow or loan
      // event: a direct access can query it at any point in the body.
      if (firstEvent[r] == firstEvent[r + 1] &&
          !(problem.regions[r].universal && problem.regions[r].observe))
        continue;
      const std::size_t size = needs(r).size();
      nodeCount += static_cast<Node>(size);
      rangeRegion.insert(rangeRegion.end(), size, r);
    }

    std::vector<Node> source(problem.flows.size());
    flowTarget.resize(problem.flows.size());
    firstFlow.assign(events.size() + 1, 0);
    for (std::size_t f = 0; f < problem.flows.size(); ++f) {
      const Flow &flow = problem.flows[f];
      source[f] = eventAt(flow.longer, flow.at);
      flowTarget[f] = eventAt(flow.shorter, flow.at);
      ++firstFlow[source[f] + 1];
    }
    for (std::size_t e = 0; e < events.size(); ++e)
      firstFlow[e + 1] += firstFlow[e];
    flowOrder.resize(problem.flows.size());
    std::vector<std::uint32_t> next(firstFlow.begin(), firstFlow.end() - 1);
    for (std::size_t f = 0; f < problem.flows.size(); ++f)
      flowOrder[next[source[f]]++] = static_cast<FlowIndex>(f);
    for (const Loan &loan : problem.loans)
      loanNode.push_back(eventAt(loan.region, loan.issued));

    held.assign(nodeCount, 0);
    queued.assign(nodeCount, false);
    accessOrder.resize(problem.accesses.size());
    for (std::uint32_t a = 0; a < accessOrder.size(); ++a)
      accessOrder[a] = a;
    std::stable_sort(accessOrder.begin(), accessOrder.end(),
                     [&](std::uint32_t a, std::uint32_t b) {
                       return problem.accesses[a].at < problem.accesses[b].at;
                     });
  }

  bool isEvent(Node node) const { return node < eventPoint.size(); }
  Region regionOf(Node node) const {
    return isEvent(node) ? eventRegion[node]
                         : rangeRegion[node - eventPoint.size()];
  }

  // The first and last event of `region` within [first, last].
  Node firstEventIn(Region region, Point first, Point last) const {
    const auto begin = eventPoint.begin();
    const auto end = begin + firstEvent[region + 1];
    const auto found = std::lower_bound(begin + firstEvent[region], end, first);
    return found == end || *found > last ? none
                                         : static_cast<Node>(found - begin);
  }
  Node lastEventIn(Region region, Point first, Point last) const {
    const auto begin = eventPoint.begin();
    const auto start = begin + firstEvent[region];
    const auto found =
        std::upper_bound(start, begin + firstEvent[region + 1], last);
    return found == start || *(found - 1) < first
               ? none
               : static_cast<Node>(found - 1 - begin);
  }

  // The points on entry to which `region` holds what `node` holds, including
  // an event's own point.
  PointRange extent(Node node) const {
    const Region region = regionOf(node);
    const Ranges &ranges = needs(region);
    if (isEvent(node)) {
      const Point first = eventPoint[node];
      if (first == problem.blocks[blockOf[first]].last)
        return {first, first};
      const std::uint32_t range = rangeAt(ranges, first + 1);
      if (range == none)
        return {first, first};
      const Node next = firstEventIn(region, first + 1, ranges[range].last);
      return {first, next == none ? ranges[range].last : eventPoint[next]};
    }
    const PointRange range = ranges[node - firstRange[region]];
    const Node next = firstEventIn(region, range.first, range.last);
    return {range.first, next == none ? range.last : eventPoint[next]};
  }

  // Calls `visit(target, flow)` for each node that must hold what `node`
  // holds; `flow` is none for a step along control flow.
  template <class Visit> void forEachStep(Node node, Visit visit) const {
    const Region region = regionOf(node);
    if (isEvent(node))
      for (std::uint32_t f = firstFlow[node]; f < firstFlow[node + 1]; ++f)
        visit(flowTarget[flowOrder[f]], flowOrder[f]);
    const RegionInfo &info = problem.regions[region];
    if (!info.universal && info.variable == noVariable)
      return;
    const Ranges &ranges = needs(region);

    const PointRange covered = extent(node);
    const std::uint32_t b = blockOf[covered.first];
    const Node next = firstEventIn(
        region, covered.first + (isEvent(node) ? 1 : 0), covered.last);
    if (next != none)
      visit(next, none);
    else if (covered.last == problem.blocks[b].last)
      for (const std::uint32_t after : problem.blocks[b].successors) {
        const std::uint32_t range =
            rangeAt(ranges, problem.blocks[after].first);
        if (range != none)
          visit(firstRange[region] + range, none);
      }

    if (!info.writable || info.universal)
      return;
    // Backward: the node that held the region on the way here.
    const std::uint32_t here = rangeAt(ranges, covered.first);
    if (here == none)
      return;
    const Point start = ranges[here].first;
    const Point block = problem.blocks[b].first;
    if (isEvent(node)) {
      if (covered.first != block) {
        const Node before = lastEventIn(
            region, start == block ? block : start - 1, covered.first - 1);
        if (before != none) {
          visit(before, none);
          return;
        }
      }
      // The value was made without a relation, or came from another block.
      visit(firstRange[region] + here, none);
      return;
    }
    if (start != block)
      return;
    for (const std::uint32_t before : predecessors[b]) {
      const Block &other = problem.blocks[before];
      const std::uint32_t range = rangeAt(ranges, other.last);
      Point from = other.last;
      if (range != none)
        from = std::max(other.first + 1, ranges[range].first) - 1;
      const Node event = lastEventIn(region, from, other.last);
      if (event != none)
        visit(event, none);
      else if (range != none)
        visit(firstRange[region] + range, none);
    }
  }

  void add(Node node, std::uint64_t loans) {
    if ((loans & ~held[node]) == 0)
      return;
    if (held[node] == 0)
      touched.push_back(node);
    held[node] |= loans;
    if (!queued[node]) {
      queued[node] = true;
      work.push_back(node);
    }
  }

  void propagate() {
    while (!work.empty()) {
      const Node node = work.back();
      work.pop_back();
      queued[node] = false;
      ++result.nodeVisits;
      const std::uint64_t loans = held[node];
      forEachStep(node, [&](Node target, FlowIndex) { add(target, loans); });
    }
  }

  void finish(Batch &batch) {
    std::sort(touched.begin(), touched.end());
    batch.holdings.reserve(touched.size());
    for (const Node node : touched) {
      batch.holdings.push_back({regionOf(node), extent(node), held[node]});
      held[node] = 0;
    }
    touched.clear();
  }

  // The part of a holding at which the region is needed.
  PointRange neededPart(const Holding &holding) const {
    PointRange range = holding.range;
    if (rangeAt(needs(holding.region), range.first) == none)
      ++range.first;
    return range;
  }

  void solveLoans() {
    std::unordered_map<std::uint32_t, bool> onlyRead;
    bool ends = false;
    for (const Access &access : problem.accesses) {
      if (access.kind == AccessKind::EndBody) {
        ends = true;
        continue;
      }
      auto &read = onlyRead.try_emplace(access.place.root, true).first->second;
      read = read && access.kind == AccessKind::Read;
    }
    std::vector<LoanIndex> order;
    for (LoanIndex l = 0; l < problem.loans.size(); ++l) {
      const auto root = onlyRead.find(problem.loans[l].place.root);
      if (problem.loans[l].observe || (ends && problem.loans[l].local) ||
          (root != onlyRead.end() &&
           (!root->second || problem.loans[l].exclusive)))
        order.push_back(l);
    }
    std::stable_sort(order.begin(), order.end(), [&](LoanIndex a, LoanIndex b) {
      return problem.loans[a].issued < problem.loans[b].issued;
    });
    for (std::size_t start = 0; start < order.size(); start += 64) {
      Batch batch;
      for (std::size_t i = start; i < std::min(start + 64, order.size()); ++i) {
        add(loanNode[order[i]], std::uint64_t{1} << batch.sources.size());
        batch.sources.push_back(order[i]);
      }
      propagate();
      finish(batch);
      findConflicts(batch);
      result.batches.push_back(std::move(batch));
    }
  }

  void findConflicts(const Batch &batch) {
    std::unordered_map<std::uint32_t, std::uint64_t> byRoot;
    for (std::size_t bit = 0; bit < batch.sources.size(); ++bit)
      byRoot[problem.loans[batch.sources[bit]].place.root] |= std::uint64_t{1}
                                                              << bit;
    // Per loan, accesses that conflict and find it held.
    std::vector<std::vector<std::uint32_t>> found(batch.sources.size());
    for (const Holding &holding : batch.holdings) {
      const PointRange range = neededPart(holding);
      auto at = std::lower_bound(
          accessOrder.begin(), accessOrder.end(), range.first,
          [&](std::uint32_t a, Point p) { return problem.accesses[a].at < p; });
      for (; at != accessOrder.end() && problem.accesses[*at].at <= range.last;
           ++at) {
        const Access &access = problem.accesses[*at];
        std::uint64_t candidates = holding.loans;
        if (access.kind != AccessKind::EndBody) {
          const auto root = byRoot.find(access.place.root);
          candidates &= root == byRoot.end() ? 0 : root->second;
        }
        for (std::uint64_t loans = candidates; loans != 0; loans &= loans - 1) {
          const auto bit = static_cast<std::size_t>(std::countr_zero(loans));
          const LoanIndex loan = batch.sources[bit];
          if (access.through != loan && conflicts(problem.loans[loan], access))
            found[bit].push_back(*at);
        }
      }
    }
    for (std::size_t bit = 0; bit < found.size(); ++bit)
      if (!found[bit].empty())
        confirm(batch, bit, found[bit]);
  }

  // Splits a loan's candidate accesses into those a path from the borrow
  // reaches with the loan held throughout, and the rest.
  void confirm(const Batch &batch, std::size_t bit,
               std::vector<std::uint32_t> &accesses) {
    const LoanIndex index = batch.sources[bit];
    Ranges holds;
    for (const Holding &holding : batch.holdings)
      if (holding.loans >> bit & 1) {
        const PointRange range = neededPart(holding);
        if (range.first <= range.last)
          holds.push_back(range);
      }
    normalize(holds, blockOf);
    std::vector<Point> retired;
    for (const auto &[loan, point] : problem.retired)
      if (loan == index)
        retired.push_back(point);
    std::sort(retired.begin(), retired.end());

    Ranges scope;
    std::unordered_set<std::uint32_t> entered;
    std::vector<Point> pending;
    const auto leave = [&](Point from) {
      const std::uint32_t b = blockOf[from];
      if (from != problem.blocks[b].last) {
        pending.push_back(from + 1);
        return;
      }
      for (const std::uint32_t after : problem.blocks[b].successors)
        if (entered.insert(after).second)
          pending.push_back(problem.blocks[after].first);
    };
    leave(problem.loans[index].issued);
    while (!pending.empty()) {
      const Point from = pending.back();
      pending.pop_back();
      const std::uint32_t range = rangeAt(holds, from);
      if (range == none)
        continue;
      Point last = holds[range].last;
      const auto stop = std::lower_bound(retired.begin(), retired.end(), from);
      const bool ends = stop != retired.end() && *stop <= last;
      if (ends)
        last = *stop;
      scope.push_back({from, last});
      if (!ends && last == problem.blocks[blockOf[from]].last)
        leave(last);
    }
    normalize(scope, blockOf);

    std::sort(accesses.begin(), accesses.end());
    accesses.erase(std::unique(accesses.begin(), accesses.end()),
                   accesses.end());
    bool dismissed = false;
    for (const std::uint32_t access : accesses)
      if (rangeAt(scope, problem.accesses[access].at) != none) {
        Conflict conflict{.loan = index, .access = access};
        trace(loanNode[index], conflict.path, conflict.holder, [&](Node node) {
          const Point at = problem.accesses[access].at;
          const PointRange range = extent(node);
          return range.first <= at && at <= range.last &&
                 rangeAt(needs(regionOf(node)), at) != none;
        });
        result.conflicts.push_back(std::move(conflict));
      } else {
        dismissed = true;
        result.dismissals.push_back(
            {index, access, static_cast<std::uint32_t>(result.scopes.size())});
      }
    if (dismissed)
      result.scopes.push_back(std::move(scope));
  }

  // The fewest flows from `start` to a node `wanted` accepts.
  template <class Wanted>
  void trace(Node start, std::vector<FlowIndex> &path, Region &holder,
             Wanted wanted) const {
    struct Step {
      Node before;
      FlowIndex flow;
    };
    // Explaining every error of a very broken body is not worth its cost.
    if (result.conflicts.size() + result.missing.size() >= 64)
      return;
    std::unordered_map<Node, Step> steps{{start, {none, none}}};
    std::vector<Node> now{start};
    std::vector<Node> later;
    while (!now.empty()) {
      for (std::size_t i = 0; i < now.size(); ++i) {
        const Node node = now[i];
        if (wanted(node)) {
          holder = regionOf(node);
          for (Node at = node; at != none; at = steps.at(at).before)
            if (steps.at(at).flow != none)
              path.push_back(steps.at(at).flow);
          std::reverse(path.begin(), path.end());
          return;
        }
        forEachStep(node, [&](Node target, FlowIndex flow) {
          if (steps.try_emplace(target, Step{node, flow}).second)
            (flow == none ? now : later).push_back(target);
        });
      }
      now = std::move(later);
      later.clear();
    }
  }

  void solveCallers() {
    std::vector<Region> callers;
    for (Region r = 0; r < problem.regions.size(); ++r)
      if (problem.regions[r].universal)
        callers.push_back(r);
    const auto known = closeKnown(callers);

    // Ignoring where flows happen can only add relations, so a caller
    // lifetime that needs nothing new this way needs no precise solve.
    std::vector<std::vector<Region>> to(problem.regions.size());
    for (const Flow &flow : problem.flows)
      to[flow.longer].push_back(flow.shorter);
    std::vector<Region> suspects;
    std::vector<std::uint32_t> seen(problem.regions.size(), none);
    for (std::uint32_t c = 0; c < callers.size(); ++c) {
      if (callers[c] == staticRegion)
        continue;
      bool suspect = problem.regions[callers[c]].observe;
      std::vector<Region> pending{callers[c]};
      seen[callers[c]] = c;
      while (!pending.empty() && !suspect) {
        const Region region = pending.back();
        pending.pop_back();
        suspect =
            problem.regions[region].universal && !known[c].contains(region);
        for (const Region next : to[region])
          if (seen[next] != c) {
            seen[next] = c;
            pending.push_back(next);
          }
      }
      if (suspect)
        suspects.push_back(callers[c]);
    }

    for (std::size_t start = 0; start < suspects.size(); start += 64) {
      Batch batch;
      batch.callers = true;
      for (std::size_t s = start; s < std::min(start + 64, suspects.size());
           ++s) {
        const Region region = suspects[s];
        const std::uint64_t bit = std::uint64_t{1} << batch.sources.size();
        batch.sources.push_back(region);
        for (Node e = firstEvent[region]; e < firstEvent[region + 1]; ++e)
          add(e, bit);
        for (std::uint32_t b = 0; b < problem.blocks.size(); ++b)
          add(firstRange[region] + b, bit);
      }
      propagate();
      finish(batch);
      std::unordered_set<std::uint64_t> reported;
      for (const Holding &holding : batch.holdings) {
        if (!problem.regions[holding.region].universal)
          continue;
        for (std::uint64_t bits = holding.loans; bits != 0; bits &= bits - 1) {
          const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
          const Region longer = batch.sources[bit];
          const auto c =
              std::lower_bound(callers.begin(), callers.end(), longer) -
              callers.begin();
          if (known[static_cast<std::size_t>(c)].contains(holding.region) ||
              !reported
                   .insert(static_cast<std::uint64_t>(bit) << 32 |
                           holding.region)
                   .second)
            continue;
          MissingRelation missing{.longer = longer, .shorter = holding.region};
          traceCaller(missing);
          result.missing.push_back(std::move(missing));
        }
      }
      result.batches.push_back(std::move(batch));
    }
  }

  void traceCaller(MissingRelation &missing) const {
    // Every event of the caller lifetime is a start; keep the shortest.
    std::vector<FlowIndex> best;
    for (Node e = firstEvent[missing.longer];
         e < firstEvent[missing.longer + 1]; ++e) {
      if (firstFlow[e] == firstFlow[e + 1])
        continue;
      std::vector<FlowIndex> path;
      Region holder = 0;
      trace(e, path, holder,
            [&](Node node) { return regionOf(node) == missing.shorter; });
      if (!path.empty() && (best.empty() || path.size() < best.size()))
        best = std::move(path);
      if (best.size() == 1)
        break;
    }
    missing.path = std::move(best);
  }

  std::vector<std::unordered_set<Region>>
  closeKnown(const std::vector<Region> &callers) const {
    std::vector<std::unordered_set<Region>> known(callers.size());
    for (std::size_t c = 0; c < callers.size(); ++c) {
      std::vector<Region> pending{callers[c]};
      known[c].insert(callers[c]);
      while (!pending.empty()) {
        const Region region = pending.back();
        pending.pop_back();
        for (const auto &[longer, shorter] : problem.known)
          if (longer == region && known[c].insert(shorter).second)
            pending.push_back(shorter);
        // What outlives `static` outlives everything.
        if (region == staticRegion)
          for (const Region other : callers)
            if (known[c].insert(other).second)
              pending.push_back(other);
      }
    }
    return known;
  }
};

} // namespace

bool conflicts(const Loan &loan, const Access &access) {
  if (access.kind == AccessKind::EndBody)
    return loan.local && conflicts(loan, {.at = access.at,
                                          .place = {.root = loan.place.root},
                                          .kind = AccessKind::End,
                                          .through = std::nullopt});
  if (loan.place.root != access.place.root ||
      (!loan.exclusive && access.kind == AccessKind::Read))
    return false;
  const auto &borrowed = loan.place.projections;
  const auto &accessed = access.place.projections;
  using Kind = Projection::Kind;
  std::size_t common = std::min(borrowed.size(), accessed.size());
  for (std::size_t i = 0; i < common; ++i) {
    const Projection &a = borrowed[i];
    const Projection &b = accessed[i];
    // Another member of a union: an access to all that the union holds.
    if (a.kind == Kind::UnionMember && b.kind == a.kind && a.id != b.id) {
      common = i;
      break;
    }
    // A constant and a run-time index may name one element.
    if (a.kind == b.kind && a.id != b.id &&
        (a.kind == Kind::Part || a.kind == Kind::ConstantElement))
      return false;
  }
  // The access is to the borrowed place, to a part of it, or to something
  // that contains it. In the last case the rest of the borrowed path decides.
  for (std::size_t i = common; i < borrowed.size(); ++i)
    switch (borrowed[i].kind) {
    case Kind::Part:
    case Kind::UnionMember:
    case Kind::ConstantElement:
    case Kind::Element:
      break;
    case Kind::Owner:
      // What the place owns is overwritten, moved or destroyed with it.
      break;
    case Kind::SharedReference:
    case Kind::Raw:
      // The reference or pointer can be read, replaced, moved or ended
      // without touching what it refers to.
      return false;
    case Kind::MutableReference:
      if (access.kind == AccessKind::Write || access.kind == AccessKind::End)
        return false;
      break;
    }
  return true;
}

Solution solve(const Problem &problem) { return Solver(problem).run(); }

} // namespace lang::regions
