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
      auto dropped = live(v.drops, v.definitions, v.moves);
      // After a move there is no value to destroy.
      std::vector<bool> present(p.pointCount, false);
      present[p.blocks[p.entry].first] = true;
      const std::set<Point> made(v.definitions.begin(), v.definitions.end());
      const std::set<Point> moved(v.moves.begin(), v.moves.end());
      for (bool grew = true; grew;) {
        grew = false;
        for (Point q = 0; q < p.pointCount; ++q)
          if (made.contains(q) || (present[q] && !moved.contains(q)))
            for (const Point r : next[q])
              if (!present[r])
                present[r] = grew = true;
      }
      for (Point q = 0; q < p.pointCount; ++q)
        if (!v.moves.empty() && !present[q])
          dropped[q] = false;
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
    // The drop finds nothing; the move itself is a use where a body has one.
    b.problem.variables.back().moves = {3};
    expect("moved out after", b.conflicts(), 0);
    b.problem.variables.back().uses = {3};
    expect("used by the later move", b.conflicts(), 1);
  }
  {
    // Moved on one path only: a write there is allowed, one after the paths
    // meet is not.
    Builder b({1, 3, 1, 3}, {{0, 1}, {0, 2}, {1, 3}, {2, 3}});
    const Region v = b.variable({}, {0});
    b.borrow(v, 0, 1);
    b.problem.variables.back().drops = {7};
    b.problem.variables.back().observed = {v};
    b.problem.variables.back().moves = {1};
    b.access(3, 1);
    expect("where it was moved", b.conflicts(), 0);
    b.access(4, 1);
    expect("where it was not", b.conflicts(), 1);
    b.access(5, 1);
    expect("where the paths meet", b.conflicts(), 2);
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

// A loan that moves one variable further in each pass round a loop, so the
// answer needs as many passes as there are variables.
GTI_UNIT_TEST(region_solver_needs_several_passes) {
  // 0 | 1: use a; 2: a = b; 3: b = c; 4: write x; 5: c = &x | 6
  Builder b({1, 5, 1}, {{0, 1}, {1, 1}, {1, 2}});
  const Region x = b.variable({1}, {0, 2}, false);
  const Region y = b.variable({2}, {0, 3}, false);
  const Region z = b.variable({3}, {0, 5}, false);
  b.flow(2, y, x);
  b.flow(3, z, y);
  b.borrow(z, 5, 1);
  b.access(1, 1);
  expect("three passes", b.conflicts(), 1);
  b.problem.accesses.clear();
  b.access(4, 1);
  // At the write only the loans of earlier passes are held.
  expect("held by the variable it reached", b.conflicts(), 1);
  b.problem.accesses.clear();
  b.access(6, 1);
  expect("nothing needs it after the loop", b.conflicts(), 0);
  return failures;
}

// first -> link -> last, where `link` ends before anything is stored through
// `last`. The store still reaches `first`, and no other body's variable.
GTI_UNIT_TEST(region_solver_ended_link) {
  Builder b({8}, {});
  const Region first = b.variable({7}, {0}, true);
  const Region link = b.variable({2}, {1}, true);
  const Region last = b.variable({4}, {2}, true);
  const auto same = [&](Point at, Region one, Region other) {
    b.flow(at, one, other);
    b.flow(at, other, one);
  };
  same(1, first, link);
  same(2, link, last);
  b.borrow(last, 4, 1);
  b.access(6, 1);
  expect("through an ended link", b.conflicts(), 1);
  // The same between caller lifetimes, with the link in the middle.
  const Region in = b.caller();
  const Region out = b.caller();
  b.flow(4, in, last);
  b.flow(7, first, out);
  expect("a relation through an ended link", b.missing(), 1);
  b.problem.flows.erase(b.problem.flows.begin() + 2,
                        b.problem.flows.begin() + 4);
  expect("not without the link", b.conflicts(), 0);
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

// The numbers of blocks, flows, loans and accesses are not part of the
// question.
GTI_UNIT_TEST(region_solver_order) {
  std::mt19937 random(11);
  unsigned interesting = 0;
  for (unsigned round = 0; round < 5000; ++round) {
    const Problem problem = randomProblem(random);
    const auto shuffled = [&](std::size_t count) {
      std::vector<std::uint32_t> order(count);
      for (std::uint32_t i = 0; i < count; ++i)
        order[i] = i;
      std::shuffle(order.begin(), order.end(), random);
      return order;
    };
    Problem other = problem;
    std::vector<std::uint32_t> newBlock(problem.blocks.size());
    std::vector<Point> moved(problem.pointCount);
    other.blocks.clear();
    Point next = 0;
    for (const std::uint32_t old : shuffled(problem.blocks.size())) {
      const Block &block = problem.blocks[old];
      newBlock[old] = static_cast<std::uint32_t>(other.blocks.size());
      other.blocks.push_back(
          {next, next + block.last - block.first, block.successors});
      for (Point p = block.first; p <= block.last; ++p)
        moved[p] = next++;
    }
    for (Block &block : other.blocks)
      for (std::uint32_t &after : block.successors)
        after = newBlock[after];
    other.entry = newBlock[problem.entry];
    const auto move = [&](std::vector<Point> &points) {
      for (Point &p : points)
        p = moved[p];
    };
    for (Variable &variable : other.variables) {
      move(variable.uses);
      move(variable.drops);
      move(variable.definitions);
      move(variable.moves);
    }
    other.flows.clear();
    for (const std::uint32_t i : shuffled(problem.flows.size())) {
      other.flows.push_back(problem.flows[i]);
      other.flows.back().at = moved[other.flows.back().at];
    }
    const std::vector<std::uint32_t> loans = shuffled(problem.loans.size());
    std::vector<LoanIndex> newLoan(loans.size());
    other.loans.clear();
    for (const std::uint32_t i : loans) {
      newLoan[i] = static_cast<LoanIndex>(other.loans.size());
      other.loans.push_back(problem.loans[i]);
      other.loans.back().issued = moved[other.loans.back().issued];
    }
    const std::vector<std::uint32_t> accesses =
        shuffled(problem.accesses.size());
    other.accesses.clear();
    for (const std::uint32_t i : accesses) {
      other.accesses.push_back(problem.accesses[i]);
      Access &access = other.accesses.back();
      access.at = moved[access.at];
      if (access.through)
        access.through = newLoan[*access.through];
    }
    for (auto &[loan, point] : other.retired) {
      loan = newLoan[loan];
      point = moved[point];
    }
    const Solution one = solve(problem);
    const Solution two = solve(other);
    std::set<std::pair<LoanIndex, std::uint32_t>> first, second;
    for (const Conflict &conflict : one.conflicts)
      first.insert({conflict.loan, conflict.access});
    for (const Conflict &conflict : two.conflicts)
      second.insert({loans[conflict.loan], accesses[conflict.access]});
    std::set<std::pair<Region, Region>> asked, askedAgain;
    for (const MissingRelation &relation : one.missing)
      asked.insert({relation.longer, relation.shorter});
    for (const MissingRelation &relation : two.missing)
      askedAgain.insert({relation.longer, relation.shorter});
    if (first != second || asked != askedAgain || verifySolution(other, two)) {
      std::cerr << "round " << round << ": the order changed the answer\n";
      return 1;
    }
    interesting += !first.empty();
  }
  return interesting < 500;
}

// One named case for each kind of damage. The body is
//   0: a = &x; 1: b = a; 2: write x; 3: use b, return it; 4
// with a caller lifetime `r` that receives `b`.
struct Damage {
  Problem problem;
  Region a, b, r;
  Solution solution;
  Damage() {
    Builder body({5}, {});
    r = body.caller();
    a = body.variable({1}, {0});
    b = body.variable({3}, {1});
    body.borrow(a, 0, 1);
    body.flow(1, a, b);
    body.flow(3, b, r);
    body.access(2, 1);
    body.access(4, 1);
    problem = std::move(body.problem);
    solution = solve(problem);
    expect("the write and the later one", conflictCount(solution), 2);
    expect("undamaged", verifySolution(problem, solution).has_value(), false);
  }
  static int conflictCount(const Solution &solution) {
    return static_cast<int>(solution.conflicts.size());
  }
  // The damaged answer has lost an error, and the verifier says so.
  void rejected(const char *what, const Solution &damaged) {
    expect(what, verifySolution(problem, damaged).has_value(), true);
  }
};

GTI_UNIT_TEST(region_verifier_loan_removed) {
  Damage body;
  for (const Region region : {body.a, body.b, body.r}) {
    Solution damaged = body.solution;
    for (Batch &batch : damaged.batches)
      std::erase_if(batch.holdings, [&](const Holding &holding) {
        return holding.region == region;
      });
    damaged.conflicts.clear();
    body.rejected("a region without its loan", damaged);
  }
  return failures;
}

GTI_UNIT_TEST(region_verifier_constraint_dropped) {
  Damage body;
  for (std::size_t i = 0; i < body.problem.flows.size(); ++i) {
    Problem less = body.problem;
    less.flows.erase(less.flows.begin() + static_cast<std::ptrdiff_t>(i));
    const Solution damaged = solve(less);
    expect("it hides an error", Damage::conflictCount(damaged) < 2, true);
    body.rejected("a flow the solver did not see", damaged);
  }
  return failures;
}

GTI_UNIT_TEST(region_verifier_need_shortened) {
  Damage body;
  Problem less = body.problem;
  // `b` is needed until 3; the solver is told 1.
  less.variables[1].uses = {1};
  less.flows.pop_back();
  body.rejected("a need that ends early", solve(less));
  Solution damaged = body.solution;
  for (PointRange &range : damaged.used[1])
    range.last = range.first;
  body.rejected("a need cut short", damaged);
  return failures;
}

GTI_UNIT_TEST(region_verifier_caller_not_needed) {
  Damage body;
  Problem less = body.problem;
  less.regions[body.r].universal = false;
  const Solution damaged = solve(less);
  expect("it hides an error", Damage::conflictCount(damaged), 1);
  body.rejected("a caller lifetime that was let go", damaged);
  return failures;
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
    // Forgetting that a value may still be there.
    for (std::size_t v = 0; v < solution.present.size(); ++v)
      if (!solution.present[v].empty()) {
        Solution damaged = solution;
        damaged.present[v].erase(damaged.present[v].begin());
        if (!verifySolution(problem, damaged)) {
          std::cerr << "a forgotten value was accepted\n";
          return 1;
        }
        // One that ends early, where only the step to the next point shows it.
        damaged = solution;
        if (PointRange &range = damaged.present[v].back();
            range.first < range.last) {
          --range.last;
          if (!verifySolution(problem, damaged)) {
            std::cerr << "a value that ended early was accepted\n";
            return 1;
          }
        }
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

// Only point 1 is adjacent to the join at 2. Both 1 and 3 reach it.
GTI_UNIT_TEST(region_solution_join_ranges) {
  Builder b({1, 1, 1, 1}, {{0, 1}, {0, 3}, {1, 2}, {3, 2}});
  const Region ref = b.variable({2}, {0}, true);
  b.borrow(ref, 1, 1);
  b.access(2, 1);
  const Solution valid = solve(b.problem);
  if (verifySolution(b.problem, valid) || valid.batches.size() != 1)
    return 1;
  Solution lost = valid;
  lost.used[0] = {{1, 2}};
  expect("join cannot skip need on other predecessor",
         verifySolution(b.problem, lost).has_value(), true);
  lost = valid;
  lost.batches[0].holdings = {{ref, {1, 2}, 1}};
  expect("join cannot skip writable backflow on other predecessor",
         verifySolution(b.problem, lost).has_value(), true);
  return failures;
}

// The borrow is held on both arms. A scope reaching point 2 through
// point 1 must also include the write on the other edge, at point 3.
GTI_UNIT_TEST(region_solution_dismissal_ranges) {
  Builder b({1, 1, 1, 1}, {{0, 1}, {1, 2}, {1, 3}});
  b.borrow(b.variable({2, 3}, {}), 0, 1);
  b.access(3, 1);
  Solution answer = solve(b.problem);
  if (verifySolution(b.problem, answer) || answer.conflicts.size() != 1)
    return 1;
  answer.conflicts.clear();
  expect("missing report", verifySolution(b.problem, answer).has_value(), true);
  answer.dismissals = {{0, 0, 0}};
  answer.scopes = {{{1, 1}, {2, 2}}};
  expect("missing successor", verifySolution(b.problem, answer).has_value(),
         true);
  answer.scopes = {{{1, 2}}};
  expect("branch inside dismissal",
         verifySolution(b.problem, answer).has_value(), true);

  if (failures)
    return failures;

  // A write in a disjoint arm is legitimately outside the loan's scope.
  Builder other({1, 1, 2, 1}, {{0, 1}, {0, 3}, {1, 2}});
  other.borrow(other.variable({3, 4}, {}, true), 1, 1);
  other.access(4, 1);
  answer = solve(other.problem);
  if (verifySolution(other.problem, answer) || !answer.conflicts.empty() ||
      answer.dismissals.size() != 1 || answer.scopes.size() != 1)
    return 1;
  const auto damaged = [&](const char *label, std::vector<PointRange> scope) {
    auto copy = answer;
    copy.scopes[0] = std::move(scope);
    expect(label, verifySolution(other.problem, copy).has_value(), true);
  };
  damaged("overlapping scope", {{2, 3}, {3, 3}});
  damaged("inverted scope", {{2, 3}, {5, 4}});
  damaged("point outside the graph", {{2, 3}, {5, 5}});
  auto noNeeds = answer;
  noNeeds.used.clear();
  expect("missing needs", verifySolution(other.problem, noNeeds).has_value(),
         true);
  return failures;
}

// Both kinds of batches must preserve identities across a full 64-bit
// batch and a short tail. No extra bit can stand for a missing source.
GTI_UNIT_TEST(region_solution_batch_identities) {
  Builder b({4}, {});
  const Region target = b.caller();
  for (unsigned i = 0; i < 65; ++i) {
    b.flow(1, b.caller(), target);
    b.borrow(b.variable({3}, {0}), 1, 1);
  }
  b.access(2, 1);
  const Solution valid = solve(b.problem);
  if (verifySolution(b.problem, valid) || valid.batches.size() != 4)
    return 1;
  for (bool callers : {false, true}) {
    const auto tail =
        std::ranges::find_if(valid.batches, [&](const Batch &batch) {
          return batch.callers == callers && batch.sources.size() == 1;
        });
    if (tail == valid.batches.end() || tail->holdings.empty())
      return 1;
    const auto damaged = [&](auto corrupt) {
      Solution copy = valid;
      corrupt(
          copy.batches[static_cast<std::size_t>(tail - valid.batches.begin())]);
      return verifySolution(b.problem, copy).has_value();
    };
    Solution repeated = valid;
    repeated.batches.push_back(*tail);
    expect("repeated batch", verifySolution(b.problem, repeated).has_value(),
           true);
    expect("repeated source",
           damaged([](Batch &a) { a.sources.push_back(a.sources[0]); }), true);
    expect("unknown bit", damaged([](Batch &a) { a.holdings[0].loans |= 2; }),
           true);
    expect("empty batch", damaged([](Batch &a) { a.sources.clear(); }), true);
    expect("oversized batch", damaged([](Batch &a) { a.sources.resize(65); }),
           true);
    expect("empty holding", damaged([](Batch &a) { a.holdings[0].loans = 0; }),
           true);
    expect("holding outside body",
           damaged([](Batch &a) { a.holdings[0].range.last = 4; }), true);
    expect("source out of range",
           damaged([](Batch &a) { a.sources[0] = 1000; }), true);
    expect("region out of range",
           damaged([](Batch &a) { a.holdings[0].region = 1000; }), true);
    if (callers) {
      expect("static caller",
             damaged([](Batch &a) { a.sources[0] = staticRegion; }), true);
      expect("local caller", damaged([&](Batch &a) {
               a.sources[0] = b.problem.variables.front().regions[0];
             }),
             true);
    }
  }
  return failures;
}

// Opening an opaque slot transfers its suppliers' loans, even when the
// supplier itself ends immediately. The result's last use bounds the read.
GTI_UNIT_TEST(region_opening_protection) {
  Builder b({8}, {});
  const Region source = b.variable({2}, {0});
  const Region x = b.temporary();
  const Region result = b.variable({3}, {2});
  const Region local = b.variable({6}, {3});
  b.borrow(source, 0, 1);
  b.problem.openings.push_back({2, 0, x, result, {source}});
  b.flow(2, x, result);
  b.flow(3, result, local);
  b.access(4, 1);
  b.access(7, 1);
  expect("lost loan of restored value", b.conflicts(), 1);
  const auto solution = solve(b.problem);
  if (solution.conflicts.size() != 1 || solution.conflicts[0].access != 0 ||
      solution.conflicts[0].protections.size() != 1 ||
      solution.conflicts[0].protections.front().at != 2 ||
      solution.conflicts[0].protections.front().supplier != source ||
      solution.conflicts[0].protections.front().opaque != x ||
      solution.conflicts[0].protections.front().beforeFlow != 0 ||
      solution.conflicts[0].path != std::vector<FlowIndex>{0, 1})
    return 1;
  auto omitted = b.problem;
  omitted.openings.clear();
  if (!verifySolution(b.problem, solve(omitted)))
    return 1;
  auto &v = b.problem.variables.back();
  v.uses = {3};
  expect("dead result", b.conflicts(), 0);
  v.observed = {local};
  v.drops = {6};
  expect("observing destruction", b.conflicts(), 1);
  return failures;
}

// No local loan exists. A conditional supplier set must not manufacture an
// outlives relation between its two signature lifetimes.
GTI_UNIT_TEST(region_opening_callers) {
  Builder b({6}, {});
  const Region left = b.caller(), right = b.caller(), target = b.caller();
  const Region x = b.temporary(), result = b.variable({4}, {2});
  b.problem.openings.push_back({2, 0, x, result, {left, right}});
  b.flow(2, x, result);
  b.flow(4, result, target);
  expect("both origins", b.missing(), 2);
  for (Region origin : {left, right}) {
    auto omitted = b.problem;
    omitted.openings.front().suppliers = {origin};
    if (!verifySolution(b.problem, solve(omitted)))
      return 1;
    auto broken = solve(b.problem);
    if (broken.batches.size() != 1 || !broken.batches.front().callers)
      return 1;
    std::erase_if(broken.batches.front().holdings,
                  [x](const Holding &h) { return h.region == x; });
    if (!verifySolution(b.problem, broken))
      return 1;
    b.problem.known = {{origin, target}};
    expect("one unknown origin", b.missing(), 1);
    const auto solution = solve(b.problem);
    if (solution.missing.size() != 1 || solution.missing[0].longer == origin ||
        solution.missing[0].protections.size() != 1 ||
        solution.missing[0].path != std::vector<FlowIndex>{0, 1})
      return 1;
    b.problem.known.clear();
  }
  b.problem.known = {{left, target}, {right, target}};
  expect("common lifetime", b.missing(), 0);
  return failures;
}

GTI_UNIT_TEST(region_opening_distinct_slots) {
  Builder b({8}, {});
  const Region a = b.caller(), c = b.caller();
  const Region x = b.temporary(), y = b.temporary(), z = b.temporary();
  const Region r = b.variable({3}, {1}), s = b.variable({5}, {1});
  const Region t = b.variable({6}, {3});
  b.problem.openings = {
      {1, 0, x, r, {a}}, {1, 1, y, s, {c}}, {3, 0, z, t, {r}}};
  b.flow(1, x, r);
  b.flow(1, y, s);
  b.flow(3, z, t);
  b.flow(5, s, c);
  b.flow(6, t, a);
  expect("separate suppliers", b.missing(), 0);
  b.flow(6, t, c);
  expect("nested origin", b.missing(), 1);
  return failures;
}

// A parent may reach the operation after another loan has already
// propagated. Neither batching nor flow order can drop it.
GTI_UNIT_TEST(region_opening_parent) {
  Builder b({9}, {});
  const Region outer = b.variable({1}, {0});
  const Region source = b.variable({3}, {1});
  const Region x = b.temporary(), result = b.variable({6}, {3});
  b.problem.openings.push_back({3, 0, x, result, {source}});
  b.flow(3, x, result);
  b.flow(1, outer, source);
  for (unsigned root = 1; root <= 65; ++root) {
    b.borrow(root == 65 ? outer : source, root == 65 ? 0 : 1, root);
    b.access(5, root, AccessKind::End);
  }
  expect("parent or reborrow lost", b.conflicts(), 65);
  auto solution = solve(b.problem);
  if (solution.batches.size() != 2)
    return 1;
  for (auto &batch : solution.batches) {
    auto saved = batch;
    std::erase_if(batch.holdings,
                  [&](const Holding &h) { return h.region == x; });
    if (!verifySolution(b.problem, solution))
      return 1;
    batch = std::move(saved);
  }
  return failures;
}

// The two suppliers protect the same read through a join. Both origins are
// required even if only one is reachable on each incoming edge.
GTI_UNIT_TEST(region_opening_join) {
  Builder b({1, 2, 2, 4}, {{0, 1}, {0, 2}, {1, 3}, {2, 3}});
  const Region source = b.variable({5}, {1, 3});
  const Region x = b.temporary(), result = b.variable({8}, {5});
  b.borrow(source, 1, 1);
  b.borrow(source, 3, 2);
  b.problem.openings.push_back({5, 0, x, result, {source}});
  b.flow(5, x, result);
  b.access(7, 1);
  b.access(7, 2);
  expect("both incoming loans", b.conflicts(), 2);
  return failures;
}

GTI_UNIT_TEST(region_opening_shape) {
  Builder b({5}, {});
  const Region a = b.caller(), x = b.temporary(), result = b.variable({4}, {1});
  b.problem.openings = {{1, 0, x, result, {a}}};
  b.flow(1, x, result);
  b.flow(4, result, a);
  const auto proof = solve(b.problem);
  if (verifySolution(b.problem, proof) || !proof.missing.empty())
    return 1;
  const auto invalid = [&](auto mutate) {
    Problem p = b.problem;
    mutate(p);
    return verifySolution(p, proof).has_value();
  };
  if (!invalid([](Problem &p) { p.openings.front().suppliers.clear(); }) ||
      !invalid([](Problem &p) { p.openings.front().at = p.pointCount; }) ||
      !invalid([](Problem &p) { p.openings.front().opaque = 999; }) ||
      !invalid([](Problem &p) { p.openings.front().suppliers = {999}; }) ||
      !invalid([&](Problem &p) { p.openings.front().suppliers = {a, a}; }) ||
      !invalid([&](Problem &p) { p.openings.front().suppliers = {result}; }) ||
      !invalid([&](Problem &p) { p.openings.front().suppliers = {x}; }) ||
      !invalid([&](Problem &p) { p.regions[x].writable = true; }) ||
      !invalid([&](Problem &p) { p.regions[x].universal = true; }) ||
      !invalid([&](Problem &p) { p.known.push_back({a, x}); }) ||
      !invalid([&](Problem &p) { p.flows.push_back({1, a, x}); }) ||
      !invalid([](Problem &p) { p.flows.front().at = 2; }) ||
      !invalid([](Problem &p) { p.flows.erase(p.flows.begin()); }) ||
      !invalid([](Problem &p) { p.openings.push_back(p.openings.front()); }))
    return 1;
  return 0;
}

// A result must be defined by the opening itself. A previous value occupying
// the same storage cannot stand in for the newly restored slot.
GTI_UNIT_TEST(region_opening_fresh_result) {
  Builder b({6}, {});
  const Region a = b.caller(), x = b.temporary(), r = b.variable({4}, {0});
  b.problem.openings = {{2, 0, x, r, {a}}};
  b.flow(2, x, r);
  b.flow(4, r, a);
  if (!verifySolution(b.problem, solve(b.problem))) {
    std::cerr << "stale result accepted\n";
    return 1;
  }
  b.problem.variables.front().definitions = {2};
  auto proof = solve(b.problem);
  if (verifySolution(b.problem, proof))
    return 1;
  b.problem.regions[r].universal = true;
  if (!verifySolution(b.problem, proof))
    return 1;
  b.problem.regions[r].universal = false;
  b.problem.regions[r].variable = 999;
  if (!verifySolution(b.problem, proof) || !solve(b.problem).invalidOpening)
    return 1;
  b.problem.regions[r].variable = 0;
  b.problem.regions[a] = {.variable = 999};
  if (!verifySolution(b.problem, proof) || !solve(b.problem).invalidOpening)
    return 1;
  b.problem.regions[a] = {.universal = true};
  b.problem.variables.front().regions.clear();
  if (!verifySolution(b.problem, proof))
    return 1;
  return 0;
}

// A direct loan arrives first. A second supplier loan reaches the same node
// after several steps within the same batch and must propagate again.
GTI_UNIT_TEST(region_opening_late_parent) {
  Builder b({8}, {});
  const Region supplier = b.variable({2}, {0}), parent = b.variable({1}, {0});
  const Region middle = b.temporary(), x = b.temporary(),
               out = b.variable({6}, {2});
  b.borrow(supplier, 0, 1);
  b.borrow(parent, 0, 2);
  b.problem.openings = {{2, 0, x, out, {supplier}}};
  b.flow(2, x, out);
  b.flow(1, middle, supplier);
  b.flow(1, parent, middle);
  b.access(5, 1);
  b.access(5, 2);
  expect("late supplier", b.conflicts(), 2);
  auto proof = solve(b.problem);
  if (proof.batches.size() != 1 || proof.conflicts.size() != 2)
    return 1;
  for (const Conflict &c : proof.conflicts)
    if (c.protections.size() != 1 ||
        c.protections.front().beforeFlow != (c.loan == 0 ? 0 : 2) ||
        c.protections.front().supplier != supplier ||
        c.protections.front().opaque != x || c.protections.front().at != 2)
      return 1;
  return failures;
}
namespace {
using Effect = StorageEffect::Kind;
StorageInventory inventoryFor(const Problem &p) {
  StorageInventory inventory{3, {}};
  inventory.effects.resize(p.pointCount, std::vector<StorageEffect>{});
  return inventory;
}
void checkOrigins(const char *what, const Builder &b,
                  const StorageInventory &inventory, bool expected) {
  if (verifySolution(b.problem, solve(b.problem))) {
    std::cerr << what << ": malformed problem\n";
    ++failures;
    return;
  }
  expect(what, proveStorage(b.problem, inventory), expected);
  expect(what, verifyStorage(b.problem, inventory), expected);
}
Region openSlot(Builder &b, Point at, unsigned index = 0) {
  Region x = b.temporary(), r = b.variable({b.problem.pointCount - 1}, {at});
  b.problem.openings.push_back({at, index, x, r, {b.caller()}});
  b.flow(at, x, r);
  return x;
}
} // namespace

GTI_UNIT_TEST(region_opening_stores) {
  Builder b({9}, {});
  Region x = openSlot(b, 1), y = openSlot(b, 1, 1);
  auto i = inventoryFor(b.problem);
  auto &e = i.effects;
  e[2] = {{Effect::Read, 0, x}, {Effect::Read, 1, y}};
  e[3] = {{Effect::Store, 0, x}, {Effect::Copy, 2, 0}};
  e[4] = {{Effect::Store, 0, x}, {Effect::Store, 2, x}};
  checkOrigins("read and write back without consuming", b, i, true);
  e[4] = {{Effect::Store, 0, y}};
  checkOrigins("other slot", b, i, false);
  e[4] = {{Effect::Copy, 0, 1}, {Effect::Copy, 1, 0}};
  e[5] = {{Effect::Store, 1, x}, {Effect::Store, 0, y}};
  checkOrigins("simultaneous swap", b, i, true);
  e[4] = {{Effect::Copy, 1, 0}, {Effect::Copy, 0, 1}};
  checkOrigins("reverse swap", b, i, true);
  e[6] = {{Effect::Kill, 1}};
  e[7] = {{Effect::Store, 1, x}, {Effect::Static, 1}};
  checkOrigins("move then same-point overwrite", b, i, false);
  e[6] = {{Effect::Static, 1}};
  checkOrigins("static", b, i, true);
  e[6] = {{Effect::Close, 0, x}};
  checkOrigins("owner ended", b, i, false);
  e[6] = {{Effect::Unsupported}};
  checkOrigins("unknown alias", b, i, false);
  e[6].reset();
  checkOrigins("missing effect inventory", b, i, false);
  return failures;
}

GTI_UNIT_TEST(region_opening_reaching_sources) {
  for (bool reverse : {true, false}) {
    Builder b({2, 1, 1, 2}, {{0, 1}, {0, 2}, {1, 3}, {2, 3}});
    if (reverse)
      std::reverse(b.problem.blocks[0].successors.begin(),
                   b.problem.blocks[0].successors.end());
    auto x = openSlot(b, 1);
    auto i = inventoryFor(b.problem);
    auto &e = i.effects;
    e[2] = {{Effect::Read, 0, x}};
    e[4] = {{Effect::Store, 0, x}};
    checkOrigins("no assignment on failure edge", b, i, false);
    e[3] = {{Effect::Static, 0}};
    checkOrigins("static and same", b, i, true);
    e[3] = {{Effect::Kill, 0}};
    checkOrigins("other source", b, i, false);
    e[3] = {{Effect::Close, 0, x}};
    e[0] = {{Effect::Static, 0}};
    checkOrigins("revoked on one edge", b, i, false);
  }
  return failures;
}

GTI_UNIT_TEST(region_opening_epochs) {
  Builder b({1, 4, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 1);
  auto i = inventoryFor(b.problem);
  auto &e = i.effects;
  e[0] = {{Effect::Static, 0}};
  e[2] = {{Effect::Store, 0, x}};
  e[3] = {{Effect::Read, 1, x}};
  e[4] = {{Effect::Copy, 0, 1}};
  checkOrigins("earlier invocation escaped in local", b, i, false);
  e[4] = {{Effect::Static, 0}};
  checkOrigins("strong update before backedge", b, i, true);
  e[4] = {{Effect::Copy, 0, 1}};
  e[2] = {{Effect::Read, 0, x}};
  e[3] = {{Effect::Store, 0, x}, {Effect::Copy, 1, 0}};
  checkOrigins("read from this invocation", b, i, true);
  return failures;
}

// An erased handle can keep a place reachable at the next opening even
// without any ordinary access that would conflict with its loan.
GTI_UNIT_TEST(region_opening_hidden_loan) {
  Builder b({1, 3, 2}, {{0, 1}, {1, 1}, {1, 2}});
  openSlot(b, 1);
  Region handle = b.variable({3}, {0});
  b.borrow(handle, 0, 7);
  auto result = solve(b.problem);
  if (verifySolution(b.problem, result))
    return 1;
  std::erase_if(result.batches,
                [](const Batch &batch) { return !batch.callers; });
  if (!verifySolution(b.problem, result)) {
    std::cerr << "missing incoming loan passed verification\n";
    return 1;
  }
  return 0;
}

namespace {
ReentryInventory covered(const Problem &p) {
  ReentryInventory facts;
  facts.requirements.emplace();
  for (auto &loan : p.loans)
    facts.loans.push_back(BorrowedPlace{loan.issued, loan.place, {}});
  return facts;
}
void checkEpoch(const char *why, const Builder &b,
                const ReentryInventory &facts, bool want) {
  auto s = solve(b.problem);
  if (auto err = verifySolution(b.problem, s)) {
    std::cerr << why << ": malformed trial: " << *err << '\n';
    ++failures;
    return;
  }
  expect(why, proveFreshOpenings(b.problem, s, facts), want);
  expect(why, verifyFreshOpenings(b.problem, s, facts), want);
}
} // namespace

GTI_UNIT_TEST(region_opening_between_iterations) {
  // The only backedge is through a separate cleanup block.
  Builder b({1, 4, 2, 1}, {{0, 1}, {1, 2}, {2, 1}, {1, 3}});
  Region x = openSlot(b, 1);
  Region result = b.problem.openings.front().result;
  Region seen = b.variable({2}, {0, 4});
  b.flow(4, result, seen);
  auto facts = covered(b.problem);
  checkEpoch("one-way shortened read", b, facts, true);
  auto mid = b.temporary();
  facts.requirements->push_back({seen, mid});
  facts.requirements->push_back({mid, x});
  checkEpoch("transitive equality through store demand", b, facts, false);
  b.problem.variables.back().uses.clear();
  checkEpoch("dies before backedge", b, facts, true);
  b.problem.variables.back().uses = {1};
  checkEpoch("use on entry", b, facts, false);
  b.problem.variables.back().uses.clear();
  b.problem.variables.back().drops = {2};
  checkEpoch("nonobserving cleanup", b, facts, true);
  b.problem.variables.back().observed = {seen};
  checkEpoch("observing cleanup", b, facts, false);
  b.problem.blocks[2].successors.clear();
  checkEpoch("no edge back", b, facts, true);
  return failures;
}

GTI_UNIT_TEST(region_opening_erased_handle) {
  Builder b({1, 4, 2}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 2);
  Region handle = b.variable({3}, {0});
  for (unsigned i = 0; i < 65; ++i)
    b.borrow(handle, 0, 10 + i);
  auto facts = covered(b.problem);
  checkEpoch("no matching place", b, facts, true);
  facts.loans.back()->exposed = {x};
  checkEpoch("loan in second batch", b, facts, false);
  facts.loans.back()->exposed.clear();
  facts.loans[0]->exposed = {b.problem.openings[0].result};
  checkEpoch("result identity", b, facts, false);
  b.problem.variables.back().definitions = {0, 1};
  checkEpoch("strong update before opening", b, facts, true);
  b.problem.variables.back().definitions = {0, 2};
  b.problem.variables.back().uses = {2, 3};
  checkEpoch("old use at opening despite same point kill", b, facts, false);
  b.problem.variables.back().uses = {3};
  checkEpoch("fresh value only", b, facts, true);
  facts.loans.back().reset();
  checkEpoch("missing inventory", b, facts, false);
  facts = covered(b.problem);
  std::swap(facts.loans.front(), facts.loans.back());
  checkEpoch("wrong loan", b, facts, false);
  facts = covered(b.problem);
  facts.requirements.reset();
  checkEpoch("missing requirements", b, facts, false);
  return failures;
}

GTI_UNIT_TEST(region_opening_sibling_slots) {
  Builder b({1, 4, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 1), y = openSlot(b, 1, 1);
  auto first = b.problem.openings[0];
  Region live = b.variable({3}, {0});
  auto facts = covered(b.problem);
  *facts.requirements = {{x, live}, {live, y}};
  checkEpoch("independent slots", b, facts, true);
  facts.requirements->push_back({y, x});
  checkEpoch("transitive cycle through sibling", b, facts, false);
  *facts.requirements = {{x, first.suppliers.front()}};
  checkEpoch("protection never establishes equality", b, facts, true);
  facts.requirements->push_back({first.suppliers.front(), x});
  checkEpoch("caller always live", b, facts, false);
  return failures;
}

GTI_UNIT_TEST(region_opening_batch_shape) {
  Builder b({2, 3, 1}, {{0, 1}, {1, 1}, {1, 2}});
  openSlot(b, 2);
  Region handle = b.variable({3}, {0});
  b.borrow(handle, 0, 1);
  auto s = solve(b.problem);
  if (verifySolution(b.problem, s) || s.batches.size() != 2 ||
      s.batches[0].callers || !s.batches[1].callers ||
      s.batches[0].holdings.empty())
    return 1;
  auto malformed = [&](auto corrupt) {
    auto damaged = s;
    corrupt(damaged.batches[0]);
    return verifySolution(b.problem, damaged).has_value();
  };
  if (!malformed([](Batch &a) {
        a.sources.push_back(0);
        a.holdings[0].loans |= 2;
      }) ||
      !malformed([](Batch &a) { a.holdings[0].loans |= 2; }) ||
      !malformed([](Batch &a) { a.sources[0] = 99; }) ||
      !malformed([](Batch &a) { a.holdings[0].region = 99; }))
    return 1;
  return 0;
}

// A new loan and an old use of the same variable can share an event.
// The incoming edge has the previous holding, before fresh issuance.
GTI_UNIT_TEST(region_opening_event_boundary) {
  Builder b({1, 4, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 2);
  Region ref = b.variable({2}, {1, 2});
  b.borrow(ref, 2, 1);
  auto facts = covered(b.problem);
  facts.loans[0]->exposed = {x};
  checkEpoch("new loan at opening", b, facts, true);
  // The new handle could now reach its use on the next execution.
  b.problem.variables.back().definitions = {2};
  checkEpoch("previous execution", b, facts, false);
  // Neither the activation nor the acquisition requires an ordinary access.
  b.problem.loans[0].issued = 0;
  facts.loans[0]->issued = 0;
  b.problem.variables.back().definitions = {0};
  b.problem.variables.back().uses.clear();
  b.problem.variables.back().drops = {2};
  checkEpoch("unobserved drop", b, facts, true);
  b.problem.variables.back().observed = {ref};
  checkEpoch("earlier handle needed by cleanup", b, facts, false);
  return failures;
}

// Loan 64 and loan 65 straddle the solver's batch boundary. Incomplete
// replay must not turn a missing holding into proof of an expired handle.
GTI_UNIT_TEST(region_opening_incoming_batch) {
  Builder b({2, 1, 2, 1}, {{0, 1}, {1, 2}, {2, 1}, {2, 3}});
  Region x = openSlot(b, 2);
  Region holder = b.variable({4}, {1});
  Region source = b.variable({1}, {0});
  Region bridge = b.temporary();
  b.flow(1, bridge, holder);
  b.flow(1, source, bridge);
  for (unsigned i = 0; i < 65; ++i)
    b.borrow(source, 0, i + 1);
  auto facts = covered(b.problem);
  for (LoanIndex i : {63u, 64u}) {
    facts.loans[i]->exposed = {x};
    checkEpoch("borrowed through a holder", b, facts, false);
    facts.loans[i]->exposed.clear();
  }
  auto proof = solve(b.problem);
  if (verifySolution(b.problem, proof))
    return 1;
  for (auto &batch : proof.batches) {
    if (batch.callers)
      continue;
    auto saved = batch;
    std::erase_if(batch.holdings, [&](const Holding &h) {
      return h.region == holder && h.range.first <= 4 && h.range.last >= 4;
    });
    if (!verifySolution(b.problem, proof))
      return 1;
    batch = std::move(saved);
  }
  return failures;
}

GTI_UNIT_TEST(region_opening_batch_callers) {
  Builder b({5}, {});
  openSlot(b, 1);
  Region a = b.caller(), c = b.caller();
  b.flow(3, a, c);
  auto s = solve(b.problem);
  if (verifySolution(b.problem, s) || s.batches.size() != 1 ||
      !s.batches[0].callers)
    return 1;
  for (Region bad : {staticRegion, b.problem.openings.front().result,
                     static_cast<Region>(b.problem.regions.size())}) {
    auto damaged = s;
    damaged.batches[0].sources[0] = bad;
    expect("invalid caller source",
           verifySolution(b.problem, damaged).has_value(), true);
  }
  auto duplicate = s;
  duplicate.batches.push_back(s.batches[0]);
  expect("cannot repeat caller",
         verifySolution(b.problem, duplicate).has_value(), true);
  return failures;
}

GTI_UNIT_TEST(region_opening_rigid_static) {
  Builder empty({1}, {});
  checkEpoch("requires an actual opening", empty, covered(empty.problem),
             false);
  Builder b({1, 3, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 1);
  auto facts = covered(b.problem);
  Region intermediate = b.temporary();
  *facts.requirements = {{x, intermediate}, {intermediate, staticRegion}};
  checkEpoch("cannot reach static", b, facts, false);
  return failures;
}

// A reborrow made while evaluating the operand has no liveness range.
// Its loan reaches the nested result via protection at the same point.
GTI_UNIT_TEST(region_opening_operand) {
  Builder b({7}, {});
  Region source = b.variable({2}, {0}), arg = b.temporary();
  Region x = openSlot(b, 2);
  auto &slot = b.problem.openings.front();
  slot.suppliers = {arg};
  slot.evaluated = {arg};
  b.flow(2, source, arg);
  b.borrow(source, 0, 10);
  b.borrow(arg, 2, 11);
  b.access(3, 10);
  b.access(3, 11);
  expect("operand protects parents and own loan", b.conflicts(), 2);
  b.problem.accesses.clear();
  const Region from = b.caller(), to = b.caller();
  b.flow(2, from, arg);
  b.flow(5, slot.result, to);
  expect("operand carries caller", b.missing(), 1);
  auto result = solve(b.problem);
  if (result.invalidOpening)
    return 1;
  for (std::size_t i = 0; i < result.batches.size(); ++i) {
    auto lost = result;
    auto &holds = lost.batches[i].holdings;
    if (!std::erase_if(holds,
                       [&](const Holding &h) { return h.region == x; }) ||
        !verifySolution(b.problem, lost))
      return 1;
  }
  return failures;
}

// Control comes back with no handle. A value evaluated inside the
// operation has neither a live-in requirement nor a range on the latch.
GTI_UNIT_TEST(region_opening_local_evaluation) {
  Builder b({1, 4, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region operand = b.temporary();
  Region owner = b.variable({2}, {1});
  openSlot(b, 2);
  auto &slot = b.problem.openings[0];
  slot.evaluated = slot.suppliers = {operand};
  b.problem.variables.back().uses = {3};
  b.flow(2, owner, operand);
  b.borrow(owner, 1, 4);
  b.access(4, 4);
  auto s = solve(b.problem);
  if (verifySolution(b.problem, s) || !s.conflicts.empty())
    return 1;
  bool seen = false;
  for (auto &batch : s.batches)
    for (auto &h : batch.holdings)
      if (h.region == operand) {
        seen = true;
        if (h.range.first != 2 || h.range.last != 2)
          return 1;
      }
  if (!seen)
    return 1;
  unsigned attempt = 0;
  auto bad = [&](auto change) {
    Problem p = b.problem;
    change(p);
    ++attempt;
    bool refused = solve(p).invalidOpening;
    const auto error = verifySolution(p, s);
    if (!refused || !error)
      std::cerr << "case " << attempt << " solver " << refused << " verifier "
                << error.value_or("accepted") << "\n";
    return refused && error.has_value();
  };
  if (!bad([](auto &p) { p.openings[0].evaluated.clear(); }) ||
      !bad([&](auto &p) { p.openings[0].evaluated = {owner}; }) ||
      !bad([&](auto &p) { p.openings[0].evaluated.push_back(operand); }) ||
      !bad([](auto &p) { p.flows.pop_back(); }) ||
      !bad([](auto &p) { p.flows.back().at = 1; }) ||
      !bad([&](auto &p) { p.flows.push_back({4, operand, owner}); }) ||
      !bad([&](auto &p) { p.flows.push_back({2, operand, operand}); }) ||
      !bad([](auto &p) { p.variables[0].uses.clear(); }))
    return 1;
  return failures;
}

// Even without a new signature relation, every erased supplier's caller
// origin must reach its opened slot. Unrelated callers may stay unsolved.
GTI_UNIT_TEST(region_opening_caller_protection) {
  Builder b({5}, {});
  Region opaque = openSlot(b, 2);
  auto &slot = b.problem.openings.front();
  Region input = slot.suppliers.front();
  Region via = b.variable({2}, {1});
  b.flow(1, input, via);
  slot.suppliers = {via};
  b.caller();
  auto s = solve(b.problem);
  if (verifySolution(b.problem, s) || !s.missing.empty())
    return 1;
  bool reached = false;
  for (auto &batch : s.batches) {
    if (!batch.callers)
      continue;
    for (auto &holding : batch.holdings)
      if (holding.region == opaque)
        for (std::size_t i = 0; i < batch.sources.size(); ++i)
          if (batch.sources[i] == input && ((holding.loans >> i) & 1))
            reached = true;
  }
  expect("indirect caller origin retained", reached, true);
  s.batches.clear();
  expect("omitted caller origin rejected",
         verifySolution(b.problem, s).has_value(), true);
  return failures;
}

// Every evaluated supplier contributes independently, across both local-loan
// and caller-origin batch boundaries. Removing one origin cannot be hidden by
// retaining the other 64 suppliers.
GTI_UNIT_TEST(region_opening_many_operands) {
  Builder b({6}, {});
  const Region opaque = openSlot(b, 2);
  const Region result = b.problem.openings.front().result;
  b.problem.openings.front().suppliers.clear();
  std::vector<Region> callers;
  for (unsigned i = 0; i < 65; ++i) {
    Region source = b.variable({2}, {0});
    Region operand = b.temporary(), caller = b.caller();
    callers.push_back(caller);
    b.borrow(source, 0, i + 1);
    b.flow(0, caller, source);
    b.flow(2, source, operand);
    b.problem.openings.front().suppliers.push_back(operand);
    b.problem.openings.front().evaluated.push_back(operand);
    b.access(4, i + 1, AccessKind::End);
  }
  auto proof = solve(b.problem);
  if (verifySolution(b.problem, proof) || proof.invalidOpening ||
      proof.conflicts.size() != 65 || !proof.missing.empty())
    return 1;
  for (bool callerBatch : {false, true}) {
    for (unsigned i : {0u, 63u, 64u}) {
      auto damaged = proof;
      bool removed = false;
      for (auto &batch : damaged.batches) {
        if (batch.callers != callerBatch)
          continue;
        auto it = std::find(batch.sources.begin(), batch.sources.end(),
                            callerBatch ? callers[i] : i);
        if (it == batch.sources.end())
          continue;
        const auto bit = std::uint64_t{1} << (it - batch.sources.begin());
        for (auto &h : batch.holdings)
          if (h.region == opaque || h.region == result) {
            removed |= (h.loans & bit) != 0;
            h.loans &= ~bit;
          }
        std::erase_if(batch.holdings,
                      [](const Holding &h) { return h.loans == 0; });
      }
      if (!removed || !verifySolution(b.problem, damaged))
        return 1;
    }
  }
  return 0;
}

// Grounded transient-to-transient chains remain unsupported until both
// validators model their event-local dependency graph.
GTI_UNIT_TEST(region_opening_operand_chain) {
  Builder b({1, 4, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region source = b.variable({2}, {1});
  Region intermediate = b.temporary(), operand = b.temporary();
  openSlot(b, 2);
  b.problem.openings.front().evaluated =
      b.problem.openings.front().suppliers = {operand};
  b.borrow(source, 1, 1);
  b.flow(2, source, operand);
  auto proof = solve(b.problem);
  if (verifySolution(b.problem, proof) || proof.invalidOpening)
    return 1;
  auto reject = [&](const Problem &p) {
    return solve(p).invalidOpening && verifySolution(p, proof).has_value();
  };
  auto chained = b.problem;
  chained.flows.back().shorter = intermediate;
  chained.flows.push_back({2, intermediate, operand});
  if (!reject(chained))
    return 1;
  for (Point at : {1u, 3u, 4u}) {
    auto incoming = b.problem;
    incoming.flows.back().at = at;
    if (!reject(incoming))
      return 1;
    auto outgoing = b.problem;
    outgoing.flows.push_back({at, operand, source});
    if (!reject(outgoing))
      return 1;
  }
  return 0;
}

GTI_UNIT_TEST(region_opening_storage_cycles) {
  // Copy propagation around a loop cannot invent a seed.
  Builder b({1, 3, 1}, {{0, 1}, {1, 1}, {1, 2}});
  Region x = openSlot(b, 1);
  auto i = inventoryFor(b.problem);
  i.effects[2] = {{Effect::Copy, 0, 1}, {Effect::Copy, 1, 0}};
  i.effects[3] = {{Effect::Store, 0, x}};
  checkOrigins("copy cycle without provenance", b, i, false);
  i.effects[0] = {{Effect::Static, 0}, {Effect::Static, 1}};
  checkOrigins("copy cycle seeded with static", b, i, true);
  for (bool reverse : {false, true}) {
    Builder join({2, 1, 1, 2}, {{0, 1}, {0, 2}, {1, 3}, {2, 3}});
    Region first = openSlot(join, 1), other = openSlot(join, 1, 1);
    if (reverse)
      std::reverse(join.problem.blocks[0].successors.begin(),
                   join.problem.blocks[0].successors.end());
    auto paths = inventoryFor(join.problem);
    paths.effects[0] = {{Effect::Static, 0}};
    paths.effects[4] = {{Effect::Store, 0, first}};
    checkOrigins("static through both paths", join, paths, true);
    for (Point edge : {2u, 3u})
      for (auto effect : {StorageEffect{Effect::Kill, 0},
                          StorageEffect{Effect::Close, 0, first},
                          StorageEffect{Effect::Read, 0, other}}) {
        paths.effects[edge] = {effect};
        checkOrigins("one path loses the required provenance", join, paths,
                     false);
        paths.effects[edge] = std::vector<StorageEffect>{};
        checkOrigins("restored complete paths", join, paths, true);
      }
  }
  return failures;
}

// No local loan is necessary for a universally live caller to tie two
// dynamic invocations together through a cleanup/continue backedge.
GTI_UNIT_TEST(region_opening_caller_reentry) {
  Builder b({1, 3, 2, 1}, {{0, 1}, {1, 2}, {2, 1}, {1, 3}});
  Region x = openSlot(b, 1), caller = b.caller(), middle = b.temporary();
  auto facts = covered(b.problem);
  if (!b.problem.loans.empty())
    return 1;
  *facts.requirements = {{x, middle}, {middle, caller}};
  checkEpoch("one-way caller shortening", b, facts, true);
  facts.requirements->push_back({caller, x});
  checkEpoch("caller equality crosses cleanup backedge", b, facts, false);
  *facts.requirements = {{x, middle}, {middle, staticRegion}};
  checkEpoch("static equality is implicit in static outliving all", b, facts,
             false);
  return failures;
}
