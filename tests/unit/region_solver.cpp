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
  const Projection one{Kind::UnionMember, 1}, two{Kind::UnionMember, 2};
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
  expect("an element of unknown index twice", hit(true, {any}, Write, {any}),
         true);
  expect("another part of an unknown element",
         hit(true, {any, a}, Write, {any, b}), false);
  expect("another union member", hit(false, {one}, Write, {two}), true);
  expect("a part of another union member",
         hit(false, {one, a}, Write, {two, b}), true);
  expect("another part of one union member",
         hit(false, {one, a}, Write, {one, b}), false);
  expect("a union beside it", hit(false, {a, one}, Write, {b, two}), false);
  expect("behind a pointer in a union", hit(false, {one, shared}, Write, {two}),
         false);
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

// The solver and its verifier each have their own rule for which access
// touches a borrowed place. They agree on every short pair of paths.
GTI_UNIT_TEST(region_place_rules_agree) {
  const std::vector<Projection> steps = {
      {Kind::Part, 1},
      {Kind::Part, 2},
      {Kind::UnionMember, 1},
      {Kind::UnionMember, 2},
      {Kind::ConstantElement, 1},
      {Kind::ConstantElement, 2},
      {Kind::Element, 0},
      {Kind::Element, 1},
      {Kind::SharedReference, 0},
      {Kind::MutableReference, 0},
      {Kind::Owner, 0},
      {Kind::Raw, 0},
  };
  std::vector<std::vector<Projection>> paths{{}};
  std::size_t shorter = 0;
  for (std::size_t from = 0, length = 1; length <= 3; ++length) {
    const std::size_t end = paths.size();
    shorter = end;
    for (; from < end; ++from)
      for (const Projection &step : steps) {
        paths.push_back(paths[from]);
        paths.back().push_back(step);
      }
  }
  using enum AccessKind;
  std::size_t compared = 0;
  const auto same = [&](const auto &borrowed, const auto &accessed) {
    for (const bool exclusive : {false, true})
      for (const AccessKind kind : {Read, Write, Exclusive, End, EndBody})
        for (const std::uint32_t root : {1U, 2U}) {
          const Loan loan{.place = {.root = 1, .projections = borrowed},
                          .exclusive = exclusive,
                          .local = root == 1};
          const Access access{.place = {.root = root, .projections = accessed},
                              .kind = kind};
          ++compared;
          if (conflicts(loan, access) != verifierConflicts(loan, access))
            return false;
        }
    return true;
  };
  for (std::size_t one = 0; one < paths.size(); ++one)
    for (std::size_t other = 0; other < shorter; ++other)
      if (!same(paths[one], paths[other]) || !same(paths[other], paths[one])) {
        std::cerr << "the two rules differ on paths " << one << " and " << other
                  << '\n';
        return 1;
      }
  return compared < 1'000'000;
}

// An answer that calls two places separate although they are not is refused,
// whatever made it do so.
GTI_UNIT_TEST(region_verifier_overlap_hidden) {
  const auto refused = [](std::vector<Projection> borrowed,
                          std::vector<Projection> written) {
    Builder body({4}, {});
    const Region kept = body.variable({3}, {0});
    body.borrow(kept, 0, 1);
    body.problem.loans.back().place.projections = std::move(borrowed);
    body.access(2, 1);
    body.problem.accesses.back().place.projections = std::move(written);
    Solution answer = solve(body.problem);
    if (answer.conflicts.empty())
      return -1;
    if (verifySolution(body.problem, answer))
      return -2;
    answer.conflicts.clear();
    return static_cast<int>(verifySolution(body.problem, answer).has_value());
  };
  const Projection a{Kind::Part, 1}, b{Kind::Part, 2};
  const Projection one{Kind::UnionMember, 1}, two{Kind::UnionMember, 2};
  const Projection first{Kind::ConstantElement, 0}, any{Kind::Element, 0};
  expect("a part of the borrowed place", refused({a}, {a, b}), 1);
  expect("the object around it", refused({a, b}, {a}), 1);
  expect("two union members", refused({one, a}, {two, b}), 1);
  expect("an element of unknown index", refused({first}, {any}), 1);
  expect("what it owns", refused({{Kind::Owner, 0}, a}, {}), 1);
  expect("two fields", refused({a}, {b}), -1);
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

// What a type needs of its object is a relation between lifetimes of the
// caller. An answer that keeps quiet about a missing one is refused, and what
// a body may count on has to be in the problem.
GTI_UNIT_TEST(region_verifier_need_of_a_type) {
  Builder body({3}, {});
  const Region longer = body.caller(), shorter = body.caller();
  body.flow(1, longer, shorter);
  const Solution honest = solve(body.problem);
  expect("the need is missing", static_cast<int>(honest.missing.size()), 1);
  expect("it is said", verifySolution(body.problem, honest).has_value(), false);
  Solution quiet = honest;
  quiet.missing.clear();
  expect("nobody says it", verifySolution(body.problem, quiet).has_value(),
         true);
  Problem counted = body.problem;
  counted.known.emplace_back(longer, shorter);
  const Solution allowed = solve(counted);
  expect("the body may count on it", static_cast<int>(allowed.missing.size()),
         0);
  expect("with the need", verifySolution(counted, allowed).has_value(), false);
  expect("without it", verifySolution(body.problem, allowed).has_value(), true);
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
