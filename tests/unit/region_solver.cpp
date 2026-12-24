// The RFC 0021 borrow solver and its independent verifier on hand-written and
// random constraint graphs, without MIR.
#include "../../src/compiler/regions/problem.h"
#include "unit_test.h"

#include <algorithm>

#include <iostream>
#include <random>
#include <set>
#include <string>

namespace {
using namespace lang::regions;
using Kind = Projection::Kind;

// Straight-line and branching bodies, one block per size given.
struct Builder {
  Problem problem;
  Builder(std::vector<unsigned> sizes,
          std::vector<std::pair<unsigned, unsigned>> edges) {
    for (const unsigned size : sizes) {
      problem.blocks.push_back(
          {problem.pointCount, problem.pointCount + size - 1, {}});
      problem.pointCount += size;
    }
    for (const auto &[from, to] : edges)
      problem.blocks[from].successors.push_back(to);
    problem.regions.push_back({.universal = true});
  }
  Region caller() {
    problem.regions.push_back({.universal = true});
    return static_cast<Region>(problem.regions.size() - 1);
  }
  Region temporary() {
    problem.regions.push_back({});
    return static_cast<Region>(problem.regions.size() - 1);
  }
  Region variable(std::vector<Point> uses, std::vector<Point> definitions,
                  bool writable = false) {
    const auto region = static_cast<Region>(problem.regions.size());
    problem.regions.push_back(
        {.variable = static_cast<VariableIndex>(problem.variables.size()),
         .writable = writable});
    problem.variables.push_back({.regions = {region},
                                 .uses = std::move(uses),
                                 .definitions = std::move(definitions)});
    return region;
  }
  LoanIndex borrow(Region region, Point at, std::uint32_t root,
                   bool exclusive = false) {
    problem.loans.push_back({.region = region,
                             .issued = at,
                             .place = {.root = root},
                             .exclusive = exclusive});
    return static_cast<LoanIndex>(problem.loans.size() - 1);
  }
  void access(Point at, std::uint32_t root,
              AccessKind kind = AccessKind::Write) {
    problem.accesses.push_back(
        {.at = at, .place = {.root = root}, .kind = kind});
  }
  void flow(Point at, Region longer, Region shorter) {
    problem.flows.push_back({at, longer, shorter});
  }
  // Conflicts found, or -1 when the verifier disagrees.
  int conflicts() const { return count(&Solution::conflicts); }
  int missing() const { return count(&Solution::missing); }
  template <class T> int count(T member) const {
    const Solution solution = solve(problem);
    if (const auto wrong = verifySolution(problem, solution)) {
      std::cerr << "verifier: " << *wrong << '\n';
      return -1;
    }
    return static_cast<int>((solution.*member).size());
  }
};

int failures = 0;
void expect(const char *what, int actual, int wanted) {
  if (actual == wanted)
    return;
  std::cerr << what << ": " << actual << ", expected " << wanted << '\n';
  ++failures;
}

// A slow, dense form of the same rules: every (region, point) by itself.
struct Reference {
  const Problem &p;
  std::vector<std::vector<Point>> next, before;
  std::vector<std::vector<bool>> need;

  explicit Reference(const Problem &problem) : p(problem) {
    next.resize(p.pointCount);
    before.resize(p.pointCount);
    for (const Block &b : p.blocks) {
      for (Point q = b.first; q < b.last; ++q)
        next[q].push_back(q + 1);
      for (const auto s : b.successors)
        next[b.last].push_back(p.blocks[s].first);
    }
    for (Point q = 0; q < p.pointCount; ++q)
      for (const Point r : next[q])
        before[r].push_back(q);
    const auto live = [&](const std::vector<Point> &uses,
                          const std::vector<Point> &a,
                          const std::vector<Point> &b) {
      std::vector<bool> at(p.pointCount, false);
      std::set<Point> kill(a.begin(), a.end());
      kill.insert(b.begin(), b.end());
      for (const Point u : uses)
        at[u] = true;
      for (bool grew = true; grew;) {
        grew = false;
        for (Point q = 0; q < p.pointCount; ++q)
          if (!at[q] && !kill.contains(q))
            for (const Point r : next[q])
              if (at[r])
                at[q] = grew = true;
      }
      return at;
    };
    need.assign(p.regions.size(), std::vector<bool>(p.pointCount, false));
    for (const Variable &v : p.variables) {
      const auto used = live(v.uses, v.definitions, {});
      const auto dropped = live(v.drops, v.definitions, v.moves);
      for (const Region r : v.regions)
        need[r] = used;
      for (const Region r : v.observed)
        for (Point q = 0; q < p.pointCount; ++q)
          need[r][q] = need[r][q] || dropped[q];
    }
    for (Region r = 0; r < p.regions.size(); ++r)
      if (p.regions[r].universal)
        need[r].assign(p.pointCount, true);
  }

  using State = std::set<std::pair<Region, Point>>;
  State close(State start) const {
    std::vector<std::pair<Region, Point>> work(start.begin(), start.end());
    const auto add = [&](Region r, Point q) {
      if (start.insert({r, q}).second)
        work.push_back({r, q});
    };
    std::set<std::pair<Region, Point>> mentioned;
    for (const Flow &f : p.flows) {
      mentioned.insert({f.longer, f.at});
      mentioned.insert({f.shorter, f.at});
    }
    for (const Loan &l : p.loans)
      mentioned.insert({l.region, l.issued});
    while (!work.empty()) {
      const auto [r, q] = work.back();
      work.pop_back();
      for (const Flow &f : p.flows)
        if (f.at == q && f.longer == r)
          add(f.shorter, q);
      for (const Point after : next[q])
        if (need[r][after])
          add(r, after);
      if (p.regions[r].writable && !p.regions[r].universal && need[r][q])
        for (const Point b : before[q])
          if (need[r][b] || mentioned.contains({r, b}))
            add(r, b);
    }
    return start;
  }

  std::set<std::pair<LoanIndex, std::uint32_t>> conflictPairs() const {
    std::set<std::pair<LoanIndex, std::uint32_t>> found;
    for (LoanIndex l = 0; l < p.loans.size(); ++l) {
      const State state = close({{p.loans[l].region, p.loans[l].issued}});
      const auto held = [&](Point q) {
        for (Region r = 0; r < p.regions.size(); ++r)
          if (need[r][q] && state.contains({r, q}))
            return true;
        return false;
      };
      std::set<Point> scope;
      std::vector<Point> work{p.loans[l].issued};
      bool first = true;
      while (!work.empty()) {
        const Point q = work.back();
        work.pop_back();
        bool retired = false;
        for (const auto &[loan, at] : p.retired)
          retired |= loan == l && at == q;
        if (retired && !first)
          continue;
        first = false;
        for (const Point n : next[q])
          if (held(n) && scope.insert(n).second)
            work.push_back(n);
      }
      for (std::uint32_t a = 0; a < p.accesses.size(); ++a)
        if (scope.contains(p.accesses[a].at) &&
            conflicts(p.loans[l], p.accesses[a]))
          found.insert({l, a});
    }
    return found;
  }

  std::set<std::pair<Region, Region>> missingPairs() const {
    std::set<std::pair<Region, Region>> found;
    for (Region c = 1; c < p.regions.size(); ++c) {
      if (!p.regions[c].universal)
        continue;
      State start;
      for (Point q = 0; q < p.pointCount; ++q)
        start.insert({c, q});
      const State state = close(start);
      std::set<Region> known{c};
      for (bool grew = true; grew;) {
        grew = false;
        for (const auto &[a, b] : p.known)
          if (known.contains(a))
            grew |= known.insert(b).second;
      }
      for (const auto &[r, q] : state)
        if (p.regions[r].universal && !known.contains(r) &&
            !known.contains(staticRegion))
          found.insert({c, r});
    }
    return found;
  }
};

Problem randomProblem(std::mt19937 &random) {
  const auto pick = [&](unsigned limit) {
    return static_cast<std::uint32_t>(random() % limit);
  };
  std::vector<unsigned> sizes;
  const unsigned blocks = 1 + pick(6);
  for (unsigned b = 0; b < blocks; ++b)
    sizes.push_back(1 + pick(5));
  std::vector<std::pair<unsigned, unsigned>> edges;
  for (unsigned b = 0; b < blocks; ++b)
    for (unsigned n = pick(3); n > 0; --n)
      if (const std::pair edge{b, pick(blocks)};
          std::find(edges.begin(), edges.end(), edge) == edges.end())
        edges.push_back(edge);
  Builder b(sizes, edges);
  Problem &p = b.problem;
  const auto points = [&](unsigned limit) {
    std::vector<Point> result;
    for (unsigned n = pick(limit); n > 0; --n)
      result.push_back(pick(p.pointCount));
    return result;
  };
  for (unsigned n = pick(4); n > 0; --n)
    b.caller();
  for (unsigned n = 1 + pick(6); n > 0; --n) {
    const Region first = b.variable(points(4), points(3), pick(2) == 0);
    Variable &variable = p.variables.back();
    if (pick(2) == 0) {
      p.regions.push_back(
          {.variable = p.regions[first].variable, .writable = pick(2) == 0});
      variable.regions.push_back(first + 1);
    }
    if (pick(2) == 0) {
      variable.observed = {variable.regions.back()};
      variable.drops = points(3);
      variable.moves = points(3);
    }
  }
  for (unsigned n = pick(3); n > 0; --n)
    b.temporary();
  const auto regions = static_cast<unsigned>(p.regions.size());
  for (unsigned n = pick(10); n > 0; --n)
    b.flow(pick(p.pointCount), pick(regions), pick(regions));
  for (unsigned n = 1 + pick(pick(20) == 0 ? 90 : 5); n > 0; --n)
    b.borrow(pick(regions), pick(p.pointCount), pick(3), pick(2) == 0);
  for (unsigned n = pick(8); n > 0; --n)
    b.access(pick(p.pointCount), pick(3), static_cast<AccessKind>(pick(4)));
  for (Loan &loan : p.loans)
    loan.local = pick(2) == 0;
  for (unsigned n = pick(3); n > 0; --n)
    p.accesses.push_back({.at = pick(p.pointCount),
                          .place = {},
                          .kind = AccessKind::EndBody,
                          .through = std::nullopt});
  for (unsigned n = pick(3); n > 0; --n)
    p.known.emplace_back(pick(regions), pick(regions));
  std::erase_if(p.known, [&](const auto &pair) {
    return !p.regions[pair.first].universal ||
           !p.regions[pair.second].universal;
  });
  for (unsigned n = pick(3); n > 0; --n)
    p.retired.emplace_back(pick(static_cast<unsigned>(p.loans.size())),
                           pick(p.pointCount));
  return p;
}
} // namespace

GTI_UNIT_TEST(region_solver_rules) {
  {
    // A variable holds a loan of 1: writing 1 conflicts before the last use
    // and not after it.
    Builder b({5}, {});
    const Region v = b.variable({3}, {0});
    b.borrow(v, 0, 1);
    b.access(2, 1);
    b.access(4, 1);
    b.access(2, 2);
    b.access(2, 1, AccessKind::Read);
    expect("write while borrowed", b.conflicts(), 1);
  }
  {
    // LC-5, the RFC's `get`: returned on one path, written on the other.
    Builder b({2, 1, 2}, {{0, 1}, {0, 2}});
    const Region result = b.caller();
    const Region hit = b.variable({1, 2}, {0});
    b.borrow(hit, 0, 1);
    b.flow(2, hit, result);
    b.access(3, 1, AccessKind::Exclusive);
    expect("returned on another path", b.conflicts(), 0);
    b.access(2, 1);
    expect("returned on this path", b.conflicts(), 1);
  }
  {
    // A store in one iteration is held at the top of the next, and before
    // the store in the first iteration it is not held.
    Builder b({1, 3, 1}, {{0, 1}, {1, 1}, {1, 2}});
    const Region caller = b.caller();
    const Region view = b.variable({3}, {2});
    b.borrow(view, 2, 1);
    b.flow(3, view, caller);
    b.access(0, 1);
    expect("write before the loop", b.conflicts(), 0);
    b.access(1, 1);
    expect("write at the top of the loop", b.conflicts(), 1);
  }
  {
    // A complete overwrite releases what the variable held.
    Builder b({6}, {});
    const Region v = b.variable({4}, {0, 2});
    b.borrow(v, 0, 1);
    b.borrow(v, 2, 2);
    b.access(3, 1);
    expect("overwritten", b.conflicts(), 0);
    b.access(3, 2);
    expect("replaced", b.conflicts(), 1);
  }
  {
    // A push through a reference taken earlier reaches the vector: `v` keeps
    // the loan although only `r` was written.
    Builder b({6}, {});
    const Region v = b.variable({5}, {0});
    const Region r = b.variable({3}, {1}, true);
    b.flow(1, v, r);
    b.flow(1, r, v);
    b.borrow(r, 3, 1);
    b.access(4, 1);
    expect("stored through an alias", b.conflicts(), 1);
    // ... but not at a point no path from the borrow reaches.
    b.access(2, 1);
    expect("before the store", b.conflicts(), 1);
    b.problem.regions[r].writable = false;
    expect("the alias must be writable", b.conflicts(), 0);
  }
  {
    // A copy taken before the store does not hold what was stored later.
    Builder b({7}, {});
    const Region v = b.variable({5}, {0});
    const Region copy = b.variable({6}, {1});
    b.flow(1, v, copy);
    b.borrow(v, 2, 1);
    b.access(6, 1);
    expect("copied before the store", b.conflicts(), 0);
    b.flow(3, v, copy);
    expect("copied after the store", b.conflicts(), 1);
  }
  {
    // LC-6: a relation nobody provides, then one through a third lifetime.
    Builder b({3}, {});
    const Region x = b.caller();
    const Region y = b.caller();
    const Region z = b.caller();
    const Region v = b.variable({1}, {0});
    b.flow(0, x, v);
    b.flow(1, v, y);
    expect("unrelated caller lifetimes", b.missing(), 1);
    b.problem.known = {{x, z}, {z, y}};
    expect("related through a third", b.missing(), 0);
    b.problem.known = {{x, staticRegion}};
    expect("outlives static", b.missing(), 0);
    b.problem.known.clear();
    b.flow(1, v, staticRegion);
    expect("static is required", b.missing(), 2);
  }
  {
    // A flow into a caller lifetime on a dead value needs nothing.
    Builder b({4}, {});
    const Region x = b.caller();
    const Region y = b.caller();
    const Region v = b.variable({3}, {0, 2});
    b.flow(0, x, v);
    b.flow(3, v, y);
    expect("overwritten before it reached the caller", b.missing(), 0);
  }
  {
    // LC-8: a pending destructor needs only what it observes, and a moved
    // value has none.
    Builder b({5}, {});
    const Region v = b.variable({}, {0});
    b.borrow(v, 0, 1);
    b.access(2, 1);
    b.problem.variables.back().drops = {4};
    expect("nothing observed", b.conflicts(), 0);
    b.problem.variables.back().observed = {v};
    expect("observed by the destructor", b.conflicts(), 1);
    b.problem.variables.back().moves = {1};
    expect("moved out before", b.conflicts(), 0);
  }
  {
    // A borrow through a reference stops mattering when it is replaced.
    Builder b({5}, {});
    const Region v = b.variable({4}, {0});
    const LoanIndex loan = b.borrow(v, 0, 1, true);
    b.access(3, 1, AccessKind::Read);
    expect("held", b.conflicts(), 1);
    b.problem.retired.emplace_back(loan, 1);
    expect("retired", b.conflicts(), 0);
  }
  return failures;
}

GTI_UNIT_TEST(region_place_conflicts) {
  const auto place = [](std::vector<Projection> path) {
    return Place{.root = 1, .projections = std::move(path)};
  };
  const auto hit = [&](bool exclusive, std::vector<Projection> borrowed,
                       AccessKind kind, std::vector<Projection> accessed) {
    return conflicts(
        {.place = place(std::move(borrowed)), .exclusive = exclusive},
        {.place = place(std::move(accessed)), .kind = kind});
  };
  const Projection a{Kind::Part, 1}, b{Kind::Part, 2};
  const Projection first{Kind::ConstantElement, 0};
  const Projection second{Kind::ConstantElement, 1};
  const Projection any{Kind::Element, 0};
  const Projection shared{Kind::SharedReference, 0};
  const Projection unique{Kind::MutableReference, 0};
  const Projection owner{Kind::Owner, 0};
  using enum AccessKind;
  expect("two reads", hit(false, {a}, Read, {a}), false);
  expect("read of a mut borrow", hit(true, {a}, Read, {a}), true);
  expect("another field", hit(true, {a}, Write, {b}), false);
  expect("a part", hit(false, {a}, Write, {a, b}), true);
  expect("the whole", hit(false, {a, b}, Write, {}), true);
  expect("another element", hit(true, {first}, Write, {second}), false);
  expect("an unknown element", hit(false, {first}, Write, {any}), true);
  expect("a replaced reference", hit(true, {unique}, Write, {}), false);
  expect("a moved mut reference", hit(true, {unique}, Exclusive, {}), true);
  expect("a read mut reference", hit(true, {unique}, Read, {}), true);
  expect("an ended mut reference", hit(true, {unique}, End, {}), false);
  expect("a moved reference", hit(false, {shared}, Exclusive, {}), false);
  expect("a replaced owner", hit(false, {owner}, Write, {}), true);
  const Access exit{.place = {}, .kind = EndBody};
  expect("a local at an exit",
         conflicts({.place = place({a}), .local = true}, exit), true);
  expect("a global at an exit", conflicts({.place = place({a})}, exit), false);
  expect("a referent at an exit",
         conflicts({.place = place({unique}), .exclusive = true, .local = true},
                   exit),
         false);
  expect("an ended owner", hit(false, {owner, a}, End, {}), true);
  return failures;
}

GTI_UNIT_TEST(region_solver_random) {
  std::mt19937 random(20261224);
  unsigned interesting = 0;
  for (unsigned round = 0; round < 20000; ++round) {
    const Problem problem = randomProblem(random);
    const Solution solution = solve(problem);
    if (const auto wrong = verifySolution(problem, solution)) {
      std::cerr << "round " << round << ": verifier: " << *wrong << '\n';
      return 1;
    }
    const Reference reference(problem);
    std::set<std::pair<LoanIndex, std::uint32_t>> conflicts;
    for (const Conflict &conflict : solution.conflicts)
      conflicts.insert({conflict.loan, conflict.access});
    std::set<std::pair<Region, Region>> missing;
    for (const MissingRelation &relation : solution.missing)
      missing.insert({relation.longer, relation.shorter});
    if (conflicts != reference.conflictPairs() ||
        missing != reference.missingPairs()) {
      std::cerr << "round " << round << ": conflicts " << conflicts.size()
                << " and " << reference.conflictPairs().size() << ", missing "
                << missing.size() << " and " << reference.missingPairs().size()
                << '\n';
      return 1;
    }
    interesting += !conflicts.empty() && !solution.dismissals.empty();
  }
  // The rounds must exercise both answers for one body.
  return interesting < 100;
}

// The verifier must notice damage that could hide an error.
GTI_UNIT_TEST(region_verifier_rejects_damage) {
  std::mt19937 random(7);
  unsigned hidden = 0;
  unsigned holdings = 0;
  unsigned needs = 0;
  for (unsigned round = 0; round < 4000; ++round) {
    const Problem problem = randomProblem(random);
    const Solution solution = solve(problem);
    for (std::size_t i = 0; i < solution.conflicts.size(); ++i) {
      Solution damaged = solution;
      damaged.conflicts.erase(damaged.conflicts.begin() +
                              static_cast<std::ptrdiff_t>(i));
      if (!verifySolution(problem, damaged)) {
        std::cerr << "a dropped conflict was accepted\n";
        return 1;
      }
      // The same, with a false excuse.
      damaged.dismissals.push_back(
          {solution.conflicts[i].loan, solution.conflicts[i].access,
           static_cast<std::uint32_t>(damaged.scopes.size())});
      damaged.scopes.emplace_back();
      if (!verifySolution(problem, damaged)) {
        std::cerr << "a false dismissal was accepted\n";
        return 1;
      }
      ++hidden;
    }
    for (std::size_t i = 0; i < solution.missing.size(); ++i) {
      Solution damaged = solution;
      damaged.missing.erase(damaged.missing.begin() +
                            static_cast<std::ptrdiff_t>(i));
      if (!verifySolution(problem, damaged)) {
        std::cerr << "a dropped relation was accepted\n";
        return 1;
      }
    }
    // Forgetting that a loan is held, and with it every error it causes.
    for (std::size_t b = 0; b < solution.batches.size(); ++b)
      for (std::size_t h = 0; h < solution.batches[b].holdings.size(); ++h) {
        Solution damaged = solution;
        auto &list = damaged.batches[b].holdings;
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(h));
        damaged.conflicts.clear();
        damaged.missing.clear();
        const auto wrong = verifySolution(problem, damaged);
        if (!wrong &&
            !(solution.conflicts.empty() && solution.missing.empty())) {
          std::cerr << "a forgotten holding was accepted\n";
          return 1;
        }
        holdings += wrong.has_value();
      }
    // Forgetting a whole batch.
    if (!solution.conflicts.empty()) {
      Solution damaged = solution;
      damaged.batches.clear();
      damaged.conflicts.clear();
      if (!verifySolution(problem, damaged))
        return 1;
    }
    // Forgetting a need.
    for (std::size_t v = 0; v < solution.used.size(); ++v)
      if (!solution.used[v].empty()) {
        Solution damaged = solution;
        damaged.used[v].pop_back();
        if (!verifySolution(problem, damaged)) {
          std::cerr << "a forgotten need was accepted\n";
          return 1;
        }
        ++needs;
      }
  }
  return hidden < 1000 || holdings < 1000 || needs < 1000;
}
