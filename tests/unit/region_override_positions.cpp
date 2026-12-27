// An unavailable base signature cannot discharge a virtual root.
#include "../../src/compiler/regions/body.h"
#include "../../src/compiler/regions/override.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/region_check.h"
#include "gti/region_scheme.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>

GTI_UNIT_TEST(region_check_override_position_safety) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, hooks = 0;
  const auto require = [&](bool ok, const char *what) {
    if (!ok) {
      ++failures;
      std::cerr << "OVERRIDE POSITION FAIL " << what << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    ++hooks;
    TypeTable types(mir, schemes);
    SignatureShape shape;
    shape.receiver = Typed{SemanticType::referenceTo(SemanticType::Int32), {1}};
    shape.parameters.push_back(
        {SemanticType::referenceTo(SemanticType::Int32), {2}});
    shape.unwritten = {true, true};
    shape.input = {true, true};
    shape.declared = {{2, 1}};
    const Typed inner{SemanticType::Int32, {}};
    const auto good = [](const OverrideResult &r) {
      return r.missing.empty() && r.unsupported.empty() && !r.verification;
    };
    const auto refused = [](const OverrideResult &r) {
      return !r.unsupported.empty() && !r.verification;
    };
    require(good(compareOverrideShapes(types, shape, shape, inner)),
            "ordinary receiver and declared relation preserved");
    auto weaker = shape;
    weaker.declared.clear();
    const auto compare = [&](const InferredRelations &required,
                             const InferredRelations &promised) {
      const OverrideRelations relations{required, promised};
      return compareOverrideShapes(types, weaker, weaker, inner, 7, &relations);
    };
    const InferredRelations needs{{1, 0}};
    const auto absent = compare(needs, {});
    require(!absent.missing.empty() && absent.missing.front().method == 7 &&
                absent.unsupported.empty() && !absent.verification,
            "body obligations are proof goals even without declared bounds");
    require(good(compare(needs, needs)) && good(compare({}, needs)) &&
                !compare(needs, {{0, 1}}).missing.empty() &&
                !compare(needs, {}).missing.empty(),
            "each base must independently imply the requirement in order");
    require(!compare({{1, staticSlotPosition}}, needs).missing.empty(),
            "ordinary promises do not guarantee static storage");
    for (const auto bad : {std::size_t{2}, staticSlotPosition}) {
      require(refused(compare({{bad, 0}}, {})) &&
                  refused(compare({}, {{bad, 0}})),
              "invalid source index cannot supply an override relation");
    }
    require(refused(compare({{0, 2}}, {})) && refused(compare({}, {{0, 2}})),
            "invalid destination index cannot supply an override relation");
    const auto stronger = compareOverrideShapes(types, shape, weaker, inner);
    require(!stronger.missing.empty() && stronger.unsupported.empty() &&
                !stronger.verification,
            "ordinary stronger override still rejected");
    for (const Region bad : {boundRegion, Region{3}}) {
      auto own = shape;
      own.receiver->regions[0] = bad;
      require(refused(compareOverrideShapes(types, own, shape, inner)),
              "own receiver position cannot index outside ordinary namespace");
      auto base = shape;
      base.receiver->regions[0] = bad;
      require(refused(compareOverrideShapes(types, shape, base, inner)),
              "base-only receiver position cannot index outside namespace");
      for (bool first : {true, false}) {
        own = shape;
        (first ? own.declared[0].first : own.declared[0].second) = bad;
        require(refused(compareOverrideShapes(types, own, shape, inner)),
                "own malformed declared endpoint refused");
        base = shape;
        (first ? base.declared[0].first : base.declared[0].second) = bad;
        require(refused(compareOverrideShapes(types, shape, base, inner)),
                "base malformed declared endpoint refused");
      }
      require(refused(compareOverrideShapes(types, shape, shape,
                                            Typed{SemanticType::Int32, {bad}})),
              "projected base sentinel or outside position refused");
    }
    auto projectionOwn = shape;
    projectionOwn.parameters.clear();
    projectionOwn.declared.clear();
    auto projectionBase = projectionOwn;
    projectionBase.unwritten = {true, true, true};
    projectionBase.input = {true, true, true};
    projectionBase.receiver->regions = {1, 2, 3};
    require(refused(compareOverrideShapes(types, projectionOwn, projectionBase,
                                          Typed{SemanticType::Int32, {1, 2}})),
            "mixed projection cannot use an unallocated nonreceiver position");
    auto broken = shape;
    broken.receiver->regions.clear();
    require(refused(compareOverrideShapes(types, broken, shape, inner)) &&
                refused(compareOverrideShapes(types, shape, broken, inner)),
            "reference receiver slot is required on either side");
    broken = shape;
    broken.receiver.reset();
    require(refused(compareOverrideShapes(types, broken, shape, inner)),
            "missing receiver is unavailable");
    broken = shape;
    broken.parameters[0].regions[0] = 3;
    require(refused(compareOverrideShapes(types, broken, shape, inner)),
            "ordinary parameter outside namespace refused before renaming");
    broken = shape;
    broken.parameters[0].regions[0] = boundRegion;
    require(refused(compareOverrideShapes(types, broken, shape, inner)),
            "mixed bound parameter relation does not emit sentinel flow");
    auto boundValue = shape;
    boundValue.declared.clear();
    boundValue.parameters[0].regions[0] = boundRegion;
    auto staticValue = boundValue;
    staticValue.parameters[0].regions[0] = staticRegion;
    require(
        refused(compareOverrideShapes(types, boundValue, staticValue, inner)),
        "static source cannot justify a bound Value destination");
    require(
        refused(compareOverrideShapes(types, boundValue, boundValue, inner)),
        "equal bound Value positions still lack callable context");
    MirFunctionInstance missingOwner;
    missingOwner.declaration = 1;
    missingOwner.virtualRoots = {2};
    require(refused(compareOverride(mir, types, missingOwner)),
            "open virtual roots require an actual owner");
    missingOwner.owner = 999999;
    require(refused(compareOverride(mir, types, missingOwner)),
            "unresolved owner cannot discharge open virtual roots");
    missingOwner.virtualRoots = {1};
    require(good(compareOverride(mir, types, missingOwner)),
            "no inherited virtual root needs no comparison");
    auto result = shape;
    result.result = Typed{SemanticType::referenceTo(SemanticType::Int32), {2}};
    broken = result;
    broken.result->regions[0] = boundRegion;
    require(refused(compareOverrideShapes(types, broken, result, inner)),
            "mixed bound result relation does not emit sentinel flow");
    broken.result->regions[0] = 3;
    require(refused(compareOverrideShapes(types, broken, result, inner)),
            "ordinary result outside namespace refused before renaming");
    SignatureShape fixed;
    fixed.receiver =
        Typed{SemanticType::referenceTo(SemanticType::Int32), {staticRegion}};
    require(good(compareOverrideShapes(types, fixed, fixed, inner)),
            "static receiver remains an ordinary valid position");
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "override-position-safety.gti",
      "int main() { return 0; }");
  for (const auto &d : result.diagnostics)
    require(d.severity != DiagnosticSeverity::Error,
            "well-formed test frontend");
  require(hooks == 1, "one actual primitive type environment");
  return static_cast<int>(failures);
}

// A concrete implementation hidden behind a declaration needs body evidence.
GTI_UNIT_TEST(region_check_override_omitted_target) {
  using namespace lang;
  unsigned failures = 0, targets = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    const auto expect = [&](const HirProgram &source, const MirProgram &program,
                            RegionVerdict expected) {
      regions::DispatchContracts proofs;
      for (const auto &method : mir.functionInstances())
        if (method.virtualMethod && !method.pureVirtual)
          proofs[method.id] = {};
      regions::TypeTable table(program, schemes);
      const auto joined =
          regions::projectDispatchRequirements(source, program, table, proofs);
      if (joined.has_value() != (expected == RegionVerdict::Accepted)) {
        std::cerr << "unexpected coverage for dispatch contract join\n";
        ++failures;
      }
      const auto report = checkRegions(source, program, schemes);
      unsigned found = 0;
      for (const auto &body : report.bodies) {
        if (body.name != "send" && body.name != "middle" &&
            body.name != "sibling")
          continue;
        ++found;
        const auto want =
            body.name == "sibling" ? RegionVerdict::Accepted : expected;
        if (body.verdict != want || body.verification ||
            (want == RegionVerdict::Unsupported &&
             !body.unsupported.contains(
                 "virtual dispatch without a verified implementation"))) {
          std::cerr << body.name << " unexpected dispatch verdict "
                    << int(body.verdict) << " expected " << int(want) << '\n';
          ++failures;
        }
      }
      if (found != 3) {
        std::cerr << "expected three callers, got " << found << '\n';
        ++failures;
      }
    };
    expect(hir, mir, RegionVerdict::Accepted);
    for (const auto &instance : hir.classInstances()) {
      if (!instance.source || instance.source->name().lexeme != "Leaf")
        continue;
      for (const auto &row : instance.virtualDispatch) {
        ++targets;
        auto other = mir;
        auto *target = const_cast<MirFunctionInstance *>(
            other.findFunctionInstance(row.target));
        target->body = {};
        target->definitionKind = MirDefinitionKind::Declaration;
        expect(hir, other, RegionVerdict::Unsupported);

        auto omitted = hir;
        auto *source = const_cast<HirFunctionInstance *>(
            omitted.findFunctionInstance(row.target));
        source->bodyOmitted = true;
        expect(omitted, mir, RegionVerdict::Unsupported);

        auto partial = mir;
        auto *owner = const_cast<MirClassInstance *>(
            partial.findClassInstance(instance.id));
        owner->virtualDispatch.clear();
        owner->bases.clear();
        expect(hir, partial, RegionVerdict::Unsupported);

        auto lost = hir;
        for (auto &item :
             const_cast<std::vector<HirClassInstance> &>(lost.classInstances()))
          if (item.id == instance.id)
            item.virtualDispatch.clear();
        expect(lost, mir, RegionVerdict::Unsupported);
        owner->bases = instance.bases;
        expect(lost, partial, RegionVerdict::Unsupported);
      }
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "override-omitted-target.gti",
      R"(
interface Base { int get(int& value); };
struct Impl : public Base { Impl() = default; int get(int& value) override { return value; } };
struct Leaf : public Impl { Leaf() = default; int get(int& value) override { return value + 1; } };
struct Other : public Base { Other() = default; int get(int& value) override { return value; } };
int send(Base& value, int& x) { return value.get(x); }
int middle(Impl& value, int& x) { return value.get(x); }
int sibling(Other& value, int& x) { return value.get(x); }
int main() { Leaf value{}; Other other{}; int x = 2; return send(value, x) + middle(value, x) + sibling(other, x); }
)");
  for (const auto &d : result.diagnostics)
    if (d.severity == DiagnosticSeverity::Error)
      ++failures;
  return static_cast<int>(failures + (targets != 1));
}

// A shared override must satisfy each root even if the other permits its need.
GTI_UNIT_TEST(region_check_override_independent_promises) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, compared = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    DispatchContracts contracts;
    for (const auto &base : mir.functionInstances())
      if (auto row = types.interfaceRelations(base.id))
        contracts.emplace(base.id, std::move(*row));
    require(contracts.size() == 2,
            "expected two instantiated interface methods");
    if (contracts.size() != 2)
      return;
    const auto *left = mir.findFunctionInstance(contracts.begin()->first);
    const auto *right = mir.findFunctionInstance(contracts.rbegin()->first);
    if (!left || !right || !right->owner || !left->owner)
      return;
    const auto *receiver = mir.findClassInstance(*right->owner);
    if (!receiver)
      return;
    // The two methods have the same parameter list but distinct schemes.
    // In particular a cache keyed by body must never accept a sibling's
    // declaration under this instance, even when the owner type is right.
    require(left->declaration != right->declaration &&
                left->parameterTypes == right->parameterTypes,
            "two erased-identical signatures come from distinct declarations");
    TypeTable mismatched(mir, schemes);
    require(
        !mismatched.signature({SchemeOwner::Kind::Function, left->declaration},
                              MirBodyKind::Function, right->id, &receiver->type,
                              right->typeArguments, right->parameterTypes,
                              &right->returnType),
        "a mismatched cold lookup cannot seed a dispatch proof");
    require(
        mismatched.interfaceRelations(right->id) == contracts.at(right->id),
        "a rejected cold request must leave the canonical lookup available");
    TypeTable cached(mir, schemes);
    require(cached.interfaceRelations(right->id).has_value(),
            "ordinary projection primes this exact instance");
    require(!cached.signature({SchemeOwner::Kind::Function, left->declaration},
                              MirBodyKind::Function, right->id, &receiver->type,
                              right->typeArguments, right->parameterTypes,
                              &right->returnType),
            "a mismatched warm lookup cannot reuse a dispatch proof");
    const auto *other = mir.findClassInstance(*left->owner);
    if (!other)
      return;
    const auto lookup = [&](const SemanticType &object,
                            const std::vector<SemanticType> &arguments,
                            const std::vector<SemanticType> &parameters,
                            const SemanticType &result) {
      return cached.signature({SchemeOwner::Kind::Function, right->declaration},
                              MirBodyKind::Function, right->id, &object,
                              arguments, parameters, &result);
    };
    require(!lookup(other->type, right->typeArguments, right->parameterTypes,
                    right->returnType) &&
                !lookup(receiver->type, {SemanticType::Int32},
                        right->parameterTypes, right->returnType) &&
                !lookup(receiver->type, right->typeArguments, {},
                        right->returnType) &&
                !lookup(receiver->type, right->typeArguments,
                        right->parameterTypes, SemanticType::Int32),
            "a cached dispatch row requires the original instance inputs");
    require(cached.interfaceRelations(right->id) == contracts.at(right->id),
            "a rejected sibling lookup cannot damage the original projection");
    for (const auto &impl : mir.functionInstances()) {
      if (!impl.overrideMethod || impl.virtualRoots.size() != 2 || !impl.owner)
        continue;
      const auto *owner = mir.findClassInstance(*impl.owner);
      if (!owner)
        continue;
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, impl.declaration},
          MirBodyKind::Function, impl.id, &owner->type, impl.typeArguments,
          impl.parameterTypes, &impl.returnType);
      if (!shape || shape->parameters.size() != 2 ||
          shape->parameters[1].regions.size() != 2)
        continue;
      ++compared;
      const auto &slots = shape->parameters[1].regions;
      contracts[impl.id] = {{slots[0] - 1, slots[1] - 1}};
      const auto projected =
          projectOverrideRequirements(mir, types, impl, contracts.at(impl.id));
      require(projected && projected->size() == 2,
              "project the implementation onto both concrete roots");
      const auto empty = projectOverrideRequirements(mir, types, impl, {});
      require(empty && empty->size() == 2 &&
                  std::ranges::all_of(
                      *empty,
                      [](const auto &entry) { return entry.second.empty(); }),
              "no invented transfers for a passive implementation");
      require(!projectOverrideRequirements(mir, types, impl,
                                           {{shape->unwritten.size(), 0}}),
              "invalid positions cannot yield an empty projection");
      if (projected) {
        for (const auto &[id, row] : *projected) {
          const auto *base = mir.findFunctionInstance(id);
          const auto *declaring = base && base->owner
                                      ? mir.findClassInstance(*base->owner)
                                      : nullptr;
          if (!declaring) {
            require(false, "missing projected method owner");
            continue;
          }
          const auto *sig = types.signature(
              {SchemeOwner::Kind::Function, base->declaration},
              MirBodyKind::Function, id, &declaring->type, base->typeArguments,
              base->parameterTypes, &base->returnType);
          if (!sig || sig->parameters.size() != 2 ||
              sig->parameters[1].regions.size() != 2) {
            require(false, "missing pair slots");
            continue;
          }
          const auto &pair = sig->parameters[1].regions;
          require(row == InferredRelations{{pair[0] - 1, pair[1] - 1}},
                  "transfer direction and both base slot numbers must match");
        }
      }
      const auto proved = compareOverride(mir, types, impl, &contracts);
      require(proved.missing.empty() && proved.unsupported.empty() &&
                  !proved.verification,
              "both independent promises suffice");
      for (const auto &[id, row] : contracts) {
        if (id == impl.id)
          continue;
        auto weaker = contracts;
        weaker.at(id).clear();
        const auto denial = compareOverride(mir, types, impl, &weaker);
        require(denial.unsupported.empty() && !denial.verification &&
                    denial.missing.size() == 1 &&
                    denial.missing.front().method == id,
                "only the weakened interface must lack the obligation");
        weaker.erase(id);
        require(!compareOverride(mir, types, impl, &weaker).unsupported.empty(),
                "one root cannot discharge a missing sibling");
      }
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "override-two-roots.gti", R"(
class Pair {
  int& first;
  int& second;
public:
  Pair(int& a, int& b) : first(a), second(b) {}
};
interface Left<T> { void put(mut T& out, T input) mut; };
interface Right<T> { void put(mut T& out, T input) mut; };
class Both<T> : public Left<T>, public Right<T> {
public:
  Both() = default;
  void put(mut T& out, T input) mut override {}
};
int main() {
  int seed = 1;
  mut Pair p{seed, seed};
  mut Both<Pair> both{};
  { mut Left<Pair>& left = both; left.put(p, Pair(seed, seed)); }
  { mut Right<Pair>& right = both; right.put(p, Pair(seed, seed)); }
  return 0;
}
)");
  for (const auto &d : result.diagnostics)
    require(d.severity != DiagnosticSeverity::Error, d.message.c_str());
  require(compared == 1, "expected one override implementing both roots");
  return static_cast<int>(failures);
}

// Map a real swap onto differently numbered base positions. Collapsing both
// base arguments into one implementation slot has no unique inverse.
GTI_UNIT_TEST(region_check_override_transfer) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0, matched = 0, collapsed = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    const auto shapeOf = [&](const MirFunctionInstance &method) {
      const auto *owner =
          method.owner ? mir.findClassInstance(*method.owner) : nullptr;
      return owner ? types.signature(
                         {SchemeOwner::Kind::Function, method.declaration},
                         MirBodyKind::Function, method.id, &owner->type,
                         method.typeArguments, method.parameterTypes,
                         &method.returnType)
                   : nullptr;
    };
    const auto lanes = [](const SignatureShape *s) {
      return s && s->receiver && !s->receiver->regions.empty() &&
             s->parameters.size() == 2 &&
             s->parameters[0].regions.size() == 2 &&
             s->parameters[1].regions.size() == 2;
    };
    for (const auto &method : mir.functionInstances()) {
      if (!method.overrideMethod)
        continue;
      const auto *own = shapeOf(method);
      const auto *fn = hir.findFunctionInstance(method.id);
      if (!fn || !lanes(own)) {
        require(false, "implementation shape");
        continue;
      }
      ++matched;
      const auto a = own->parameters[0].regions[1],
                 b = own->parameters[1].regions[1];
      if (a == b) {
        ++collapsed;
        require(!projectOverrideRequirements(mir, types, method, {}),
                "collapsed inverse cannot be used");
        continue;
      }
      const auto writes =
          findWrites(fn->body, {SchemeOwner::Kind::Function, fn->declaration},
                     hir, schemes);
      const auto body =
          generateBody(hir, mir, types, {MirBodyKind::Function, method.id}, {},
                       {}, &fn->body, writes);
      const auto solution = solve(body.problem);
      require(!verifySolution(body.problem, solution) &&
                  solution.conflicts.empty() && body.unsupported.empty() &&
                  body.withoutNeeds.empty(),
              "complete swap constraints");
      InferredRelations needs;
      for (const auto &m : solution.missing) {
        if (!body.positionOf.contains(m.longer) ||
            !body.positionOf.contains(m.shorter)) {
          require(false, "unmapped body need");
          continue;
        }
        needs.emplace_back(body.positionOf.at(m.longer),
                           body.positionOf.at(m.shorter));
      }
      require(std::ranges::is_permutation(
                  needs, InferredRelations{{a - 1, b - 1}, {b - 1, a - 1}}),
              "two inferred transfers");
      const auto projected =
          projectOverrideRequirements(mir, types, method, needs);
      if (!projected || projected->size() != 1) {
        require(false, "one projected root");
        continue;
      }
      const auto &[id, row] = *projected->begin();
      const auto *base = mir.findFunctionInstance(id);
      const auto *sig = base ? shapeOf(*base) : nullptr;
      if (!lanes(sig)) {
        require(false, "base shape");
        continue;
      }
      const auto x = sig->parameters[0].regions[1],
                 y = sig->parameters[1].regions[1];
      require(x != y && (a != x || b != y) &&
                  std::ranges::is_permutation(
                      row, InferredRelations{{x - 1, y - 1}, {y - 1, x - 1}}),
              "reordered base transfers");
      const auto one =
          projectOverrideRequirements(mir, types, method, {{a - 1, b - 1}});
      require(one && one->at(id) == InferredRelations{{x - 1, y - 1}},
              "direction in base coordinates");
      const auto fixed = projectOverrideRequirements(
          mir, types, method, {{a - 1, staticSlotPosition}});
      require(fixed && fixed->at(id) ==
                           InferredRelations{{x - 1, staticSlotPosition}},
              "static endpoint");
      // The final receiver slot belongs to H, after the two base slots.
      const auto hidden = own->receiver->regions.back();
      require(own->receiver->regions.size() == 4 && hidden != staticRegion &&
                  !projectOverrideRequirements(mir, types, method,
                                               {{hidden - 1, a - 1}}),
              "unmapped private receiver");
      DispatchContracts reduced{{id, {{x - 1, y - 1}}}, {method.id, needs}};
      require(!compareOverride(mir, types, method, &reduced).missing.empty(),
              "one transfer cannot justify a swap");
    }
  };
  const auto result = Frontend(options).analyze("transfer.gti", R"(
struct View { int& value; View(int& a) : value(a) {} };
interface Exchange<X,Y> { void exchange(mut X& a, mut Y& b) mut; };
class Swapper<H> : public Exchange<View,View> {
public:
  H hidden;
  Swapper(H h) : hidden(h) {}
  void exchange(mut View& a, mut View& b) mut override {
    View saved = a; a = b; b = saved;
  }
};
class Duplicate<T> : public Exchange<T,T> {
public:
  Duplicate() = default;
  void exchange(mut T& a, mut T& b) mut override {}
};
int main() {
  int n = 1;
  mut View a{n}; mut View b{n};
  mut Swapper<View> object{View(n)};
  mut Duplicate<View> other{};
  { mut Exchange<View,View>& swap = object; swap.exchange(a,b); }
  { mut Exchange<View,View>& noop = other; noop.exchange(a,b); }
  return 0;
}
)");
  // The incumbent checker rejects both directions of this swap.
  int oldRejections = 0;
  for (const auto &d : result.diagnostics)
    if (d.severity == DiagnosticSeverity::Error) {
      require(d.code == "GTI-S2017" &&
                  d.message.starts_with("An override cannot keep"),
              d.message.c_str());
      ++oldRejections;
    }
  require(oldRejections == 2, "expected incumbent retention diagnostics");
  require(matched == 2 && collapsed == 1,
          "one collapsed and one distinct implementation");
  return failures;
}

// A real intermediate override cannot stand in for an unavailable root.
GTI_UNIT_TEST(region_check_override_projection_requires_root_and_middle) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, inspected = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << why << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++inspected;
    HirClassInstanceId rootOwner = 0, middleOwner = 0, leafOwner = 0;
    for (const auto &instance : hir.classInstances()) {
      if (!instance.source)
        continue;
      const auto name = instance.source->name().lexeme;
      if (name == "Root")
        rootOwner = instance.id;
      if (name == "Middle")
        middleOwner = instance.id;
      if (name == "Leaf")
        leafOwner = instance.id;
    }
    const MirFunctionInstance *root = nullptr, *middle = nullptr,
                              *leaf = nullptr;
    for (const auto &method : mir.functionInstances()) {
      if (method.parameterTypes.size() != 2 || !method.owner)
        continue;
      if (*method.owner == rootOwner)
        root = &method;
      if (*method.owner == middleOwner)
        middle = &method;
      if (*method.owner == leafOwner)
        leaf = &method;
    }
    require(root && middle && leaf, "all three actual methods are represented");
    if (!root || !middle || !leaf)
      return;
    require(std::ranges::find(middle->virtualRoots, root->declaration) !=
                middle->virtualRoots.end(),
            "middle really implements root");
    require(std::ranges::find(leaf->virtualRoots, root->declaration) !=
                leaf->virtualRoots.end(),
            "leaf retains the root obligation");
    TypeTable types(mir, schemes);
    const auto positions = [&](const MirFunctionInstance &method) {
      const auto *owner = mir.findClassInstance(*method.owner);
      if (!owner) {
        require(false, "missing owner");
        return InferredRelations{};
      }
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, method.declaration},
          MirBodyKind::Function, method.id, &owner->type, method.typeArguments,
          method.parameterTypes, &method.returnType);
      // Unlike an ordinary argument borrow the receiver is fixed by
      // the caller. Its static requirement must reach each ancestor.
      InferredRelations answer;
      if (!shape || !shape->receiver || shape->receiver->regions.empty() ||
          shape->receiver->regions.front() == staticRegion ||
          shape->receiver->regions.front() == boundRegion) {
        require(false, "expected an ordinary receiver slot");
        return answer;
      }
      answer.emplace_back(shape->receiver->regions.front() - 1,
                          staticSlotPosition);
      return answer;
    };
    const auto required = positions(*leaf);
    if (required.empty())
      return;
    const auto rootNeeds = positions(*root), middleNeeds = positions(*middle);
    const auto full = projectOverrideRequirements(mir, types, *leaf, required);
    require(full && full->size() == 2 && full->contains(root->id) &&
                full->contains(middle->id) && !full->contains(leaf->id),
            "complete projection names root and middle, never self");
    if (full && full->contains(root->id) && full->contains(middle->id)) {
      require(full->at(root->id) == rootNeeds,
              "root uses its own zero-based slots");
      require(full->at(middle->id) == middleNeeds,
              "middle uses its own zero-based slots");
    }
    // Mutate an owned MIR copy, retaining the real intermediate and all of its
    // virtualRoots. Only root membership in this hierarchy is made unavailable.
    // Do not pass a function borrowed from original MIR to the copied program.
    auto missing = mir;
    auto *lostRoot = const_cast<MirFunctionInstance *>(
        missing.findFunctionInstance(root->id));
    if (!lostRoot) {
      require(false, "missing root copy");
      return;
    }
    lostRoot->owner.reset();
    const auto *keptMiddle = missing.findFunctionInstance(middle->id);
    const auto *copiedLeaf = missing.findFunctionInstance(leaf->id);
    require(keptMiddle && keptMiddle->owner == middle->owner &&
                keptMiddle->virtualRoots == middle->virtualRoots,
            "negative retains the actual intermediate evidence");
    TypeTable missingTypes(missing, schemes);
    require(copiedLeaf && !projectOverrideRequirements(missing, missingTypes,
                                                       *copiedLeaf, required),
            "middle cannot discharge unavailable root projection");
    // Re-run original after negative: no cached partial projection is usable.
    TypeTable restoredTypes(mir, schemes);
    require(projectOverrideRequirements(mir, restoredTypes, *leaf, required) ==
                full,
            "complete hierarchy still produces both projections");
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "override-three-level-projection.gti",
      R"(
interface Root { int get(int& a, int& b); };
struct Middle : public Root {
  Middle() = default;
  int get(int& a, int& b) override { return a + b; }
};
struct Leaf : public Middle {
  Leaf() = default;
  int get(int& a, int& b) override { return a + b; }
};
int viaRoot(Root& object, int& a, int& b) { return object.get(a,b); }
int viaMiddle(Middle& object, int& a, int& b) { return object.get(a,b); }
int main() { Leaf object{}; int a=1; int b=2;
  return viaRoot(object,a,b) + viaMiddle(object,a,b); }
)");
  for (const auto &diagnostic : result.diagnostics)
    require(diagnostic.severity != DiagnosticSeverity::Error,
            diagnostic.message.c_str());
  require(result.mirValid && inspected == 1, "one verified real hierarchy");
  return static_cast<int>(failures);
}

// Complete siblings contribute a
// union at the interface; a known-empty row is different from missing proof.
GTI_UNIT_TEST(region_check_dispatch_requirement_sibling_union) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, inspected = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << why << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++inspected;
    HirClassInstanceId rootOwner = 0, leftOwner = 0, rightOwner = 0;
    for (const auto &instance : hir.classInstances()) {
      if (!instance.source)
        continue;
      const auto name = instance.source->name().lexeme;
      if (name == "Root")
        rootOwner = instance.id;
      if (name == "Left")
        leftOwner = instance.id;
      if (name == "Right")
        rightOwner = instance.id;
    }
    const MirFunctionInstance *root = nullptr, *left = nullptr,
                              *right = nullptr;
    for (const auto &method : mir.functionInstances()) {
      if (!method.owner || method.parameterTypes.size() != 2)
        continue;
      if (*method.owner == rootOwner)
        root = &method;
      if (*method.owner == leftOwner)
        left = &method;
      if (*method.owner == rightOwner)
        right = &method;
    }
    require(root && left && right, "actual root and both sibling instances");
    if (!root || !left || !right)
      return;
    TypeTable types(mir, schemes);
    const auto needs = [&](const MirFunctionInstance &method, bool reverse) {
      const auto *owner = mir.findClassInstance(*method.owner);
      if (!owner) {
        require(false, "missing owner");
        return InferredRelations{};
      }
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, method.declaration},
          MirBodyKind::Function, method.id, &owner->type, method.typeArguments,
          method.parameterTypes, &method.returnType);
      InferredRelations result;
      require(shape && shape->parameters.size() == 2 &&
                  shape->parameters[0].regions.size() == 2 &&
                  shape->parameters[1].regions.size() == 2,
              "outer mutable reference plus independent inner View slots");
      if (!shape || shape->parameters.size() != 2 ||
          shape->parameters[0].regions.size() != 2 ||
          shape->parameters[1].regions.size() != 2)
        return result;
      const auto a = shape->parameters[0].regions[1];
      const auto b = shape->parameters[1].regions[1];
      require(a != staticRegion && b != staticRegion && a != b,
              "inner slots must be ordinary and distinct");
      if (a == staticRegion || b == staticRegion || a == b)
        return result;
      result.emplace_back(static_cast<std::size_t>((reverse ? b : a) - 1),
                          static_cast<std::size_t>((reverse ? a : b) - 1));
      return result;
    };
    const auto leftNeeds = needs(*left, false),
               rightNeeds = needs(*right, true);
    auto rootNeeds = needs(*root, false);
    const auto rootReverse = needs(*root, true);
    if (leftNeeds.empty() || rightNeeds.empty() || rootNeeds.empty() ||
        rootReverse.empty())
      return;
    rootNeeds.insert(rootNeeds.end(), rootReverse.begin(), rootReverse.end());
    std::ranges::sort(rootNeeds);
    DispatchContracts verified{{left->id, leftNeeds}, {right->id, rightNeeds}};
    const auto projected =
        projectDispatchRequirements(hir, mir, types, verified);
    require(projected && projected->contains(root->id) &&
                projected->contains(left->id) && projected->contains(right->id),
            "root and both sibling contracts are retained");
    if (projected && projected->contains(root->id) &&
        projected->contains(left->id) && projected->contains(right->id)) {
      require(projected->at(root->id) == rootNeeds,
              "root unions both independent directions");
      require(projected->at(left->id) == leftNeeds &&
                  projected->at(right->id) == rightNeeds,
              "siblings retain only their own requirements");
    }
    auto copy = mir;
    require(!projectDispatchRequirements(hir, copy, types, verified),
            "table belongs to the original program");
    auto stale = verified;
    stale[root->id] = {};
    require(!projectDispatchRequirements(hir, mir, types, stale),
            "a pure method cannot supply a body proof");
    // Keep MIR internally consistent. The discrepancy must be caught
    // against HIR, not by the root/target ABI comparison inside MIR.
    for (const auto &method : copy.functionInstances())
      if (method.virtualMethod)
        ++const_cast<MirFunctionInstance &>(method).returnBorrowParameter;
    TypeTable changed(copy, schemes);
    require(!projectDispatchRequirements(hir, copy, changed, verified),
            "same parameter types do not establish the return contract");
    // Empty is affirmative verification evidence and contributes no relation.
    verified[right->id].clear();
    TypeTable emptyTypes(mir, schemes);
    const auto empty =
        projectDispatchRequirements(hir, mir, emptyTypes, verified);
    require(empty && empty->contains(root->id) && empty->contains(right->id) &&
                empty->at(root->id) == needs(*root, false) &&
                empty->at(right->id).empty(),
            "verified empty sibling remains present");
    // Removing either proof must refuse, including when the remaining proof
    // is empty. Neither one sibling nor absence can authorize an empty family.
    verified.erase(left->id);
    TypeTable missingLeft(mir, schemes);
    require(!projectDispatchRequirements(hir, mir, missingLeft, verified),
            "empty right proof does not excuse missing left proof");
    verified = {{left->id, leftNeeds}};
    TypeTable missingRight(mir, schemes);
    require(!projectDispatchRequirements(hir, mir, missingRight, verified),
            "nonempty left proof does not excuse missing right proof");
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "dispatch-sibling-union.gti", R"(
struct View { int& value; View(int& value) : value(value) {} };
interface Root { void mix(mut View& a, mut View& b) mut; };
struct Left : public Root {
  Left() = default;
  void mix(mut View& a, mut View& b) mut override {}
};
struct Right : public Root {
  Right() = default;
  void mix(mut View& a, mut View& b) mut override {}
};
void send(mut Root& object, mut View& a, mut View& b) { object.mix(a,b); }
int main() { int x=1; int y=2; mut View a{x}; mut View b{y};
  mut Left left{}; mut Right right{}; send(left,a,b); send(right,a,b); return 0; }
)");
  for (const auto &diagnostic : result.diagnostics)
    require(diagnostic.severity != DiagnosticSeverity::Error,
            diagnostic.message.c_str());
  require(result.mirValid && inspected == 1, "one verified sibling hierarchy");
  return static_cast<int>(failures);
}

// Generic root instances keep separate contracts; inspection-only ancestry is
// not proof.
GTI_UNIT_TEST(region_check_dispatch_generic_root_inventory) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, inspected = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << why << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++inspected;
    HirClassInstanceId leftId = 0, rightId = 0, passiveId = 0;
    for (const auto &owner : hir.classInstances()) {
      if (!owner.source)
        continue;
      const auto name = owner.source->name().lexeme;
      if (name == "Left")
        leftId = owner.id;
      if (name == "Right")
        rightId = owner.id;
      if (name == "Passive")
        passiveId = owner.id;
    }
    const auto *left = mir.findClassInstance(leftId);
    const auto *right = mir.findClassInstance(rightId);
    const auto *passive = mir.findClassInstance(passiveId);
    require(left && right && passive && left->virtualDispatch.size() == 1 &&
                right->virtualDispatch.size() == 1 && passive->bases.empty() &&
                passive->virtualDispatch.empty(),
            "actual concrete owner inventory");
    if (!left || !right || !passive || left->virtualDispatch.size() != 1 ||
        right->virtualDispatch.size() != 1)
      return;
    const auto l = left->virtualDispatch.front(),
               r = right->virtualDispatch.front();
    const auto *rootL = mir.findFunctionInstance(l.root);
    const auto *rootR = mir.findFunctionInstance(r.root);
    const auto *rootOwnerL = mir.findClassInstance(l.rootOwner);
    const auto *rootOwnerR = mir.findClassInstance(r.rootOwner);
    require(rootL && rootR && rootOwnerL && rootOwnerR && l.root != r.root &&
                l.rootOwner != r.rootOwner &&
                rootL->declaration == rootR->declaration &&
                rootOwnerL->type != rootOwnerR->type,
            "one generic declaration has two distinct concrete roots");
    if (!rootL || !rootR)
      return;
    TypeTable types(mir, schemes);
    const auto receiverNeed = [&](HirFunctionInstanceId id) {
      InferredRelations need;
      const auto *method = mir.findFunctionInstance(id);
      if (!method || !method->owner)
        return need;
      const auto *owner = mir.findClassInstance(*method->owner);
      if (!owner)
        return need;
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, method->declaration},
          MirBodyKind::Function, id, &owner->type, method->typeArguments,
          method->parameterTypes, &method->returnType);
      if (shape && shape->receiver && !shape->receiver->regions.empty()) {
        const auto slot = shape->receiver->regions.front();
        if (slot != staticRegion && slot != boundRegion)
          need.emplace_back(slot - 1, staticSlotPosition);
      }
      return need;
    };
    const auto leftNeed = receiverNeed(l.target),
               rootNeed = receiverNeed(l.root);
    require(!leftNeed.empty() && !rootNeed.empty(), "ordinary receiver slots");
    if (leftNeed.empty() || rootNeed.empty())
      return;
    // Supply the projector's body-contract premise explicitly; this is a
    // contract-transfer unit test, not a claim these bodies infer it.
    const DispatchContracts bodies{{l.target, leftNeed}, {r.target, {}}};
    const auto full = projectDispatchRequirements(hir, mir, types, bodies);
    require(full && full->size() == 4 && full->contains(l.root) &&
                full->contains(r.root) && full->contains(l.target) &&
                full->contains(r.target),
            "all concrete methods have rows");
    if (full && full->contains(l.root) && full->contains(r.root) &&
        full->contains(l.target) && full->contains(r.target))
      require(full->at(l.root) == rootNeed && full->at(l.target) == leftNeed &&
                  full->at(r.root).empty() && full->at(r.target).empty(),
              "one generic instance cannot donate or erase the other's need");
    auto missingProof = bodies;
    missingProof.erase(l.target);
    TypeTable missingProofTypes(mir, schemes);
    require(
        !projectDispatchRequirements(hir, mir, missingProofTypes, missingProof),
        "known-empty sibling cannot excuse a missing generic implementation");
    auto missing = mir;
    auto *lost =
        const_cast<MirClassInstance *>(missing.findClassInstance(l.rootOwner));
    require(lost != nullptr, "copied concrete root owner");
    if (!lost)
      return;
    lost->virtualDispatch.clear();
    TypeTable missingTypes(missing, schemes);
    require(!projectDispatchRequirements(hir, missing, missingTypes, bodies),
            "sibling declaration cannot replace a missing concrete root row");
    // Both snapshots agree on this forged row. The sibling generic owner is
    // not a direct base of Left, so independent path verification must refuse.
    auto changedHir = hir;
    auto changedMir = mir;
    HirClassInstance *h = nullptr;
    for (const auto &owner : changedHir.classInstances())
      if (owner.id == leftId)
        h = const_cast<HirClassInstance *>(&owner);
    auto *m =
        const_cast<MirClassInstance *>(changedMir.findClassInstance(leftId));
    require(h && m, "copied changed dispatch owner");
    if (!h || !m)
      return;
    h->virtualDispatch.front().root = r.root;
    h->virtualDispatch.front().rootOwner = r.rootOwner;
    h->virtualDispatch.front().rootPath = {r.rootOwner};
    m->virtualDispatch = h->virtualDispatch;
    TypeTable changedTypes(changedMir, schemes);
    require(!projectDispatchRequirements(changedHir, changedMir, changedTypes,
                                         bodies),
            "matching declarations and snapshots cannot repair a wrong generic "
            "path");
    // This otherwise coherent derived class has no local virtual member.
    // Only MIR gains its ancestry; the independent HIR inventory remains empty.
    auto extra = mir;
    auto *derived =
        const_cast<MirClassInstance *>(extra.findClassInstance(passiveId));
    require(derived != nullptr, "copied passive owner");
    if (!derived)
      return;
    derived->bases = {{leftId, left->type, false}};
    derived->virtualDispatch = left->virtualDispatch;
    for (auto &row : derived->virtualDispatch) {
      row.rootPath.insert(row.rootPath.begin(), leftId);
      row.targetPath.insert(row.targetPath.begin(), leftId);
    }
    TypeTable extraTypes(extra, schemes);
    require(!projectDispatchRequirements(hir, extra, extraTypes, bodies),
            "MIR-only passive ancestry cannot skip the HIR comparison");
    TypeTable restored(mir, schemes);
    require(projectDispatchRequirements(hir, mir, restored, bodies) == full,
            "malformed copies do not poison the original concrete inventory");
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "dispatch-generic-root-inventory.gti",
      R"(
interface Root<T> { int get(int& value); };
struct Left : public Root<int> {
  Left() = default;
  int get(int& value) override { return value; }
};
struct Right : public Root<bool> {
  Right() = default;
  int get(int& value) override { return value; }
};
struct Passive { Passive() = default; };
int viaLeft(Root<int>& object, int& value) { return object.get(value); }
int viaRight(Root<bool>& object, int& value) { return object.get(value); }
int main() { Left left{}; Right right{}; Passive passive{}; int value=1;
  return viaLeft(left,value) + viaRight(right,value); }
)");
  for (const auto &diagnostic : result.diagnostics)
    require(diagnostic.severity != DiagnosticSeverity::Error,
            diagnostic.message.c_str());
  require(result.mirValid && inspected == 1,
          "one verified generic hierarchy fixture");
  return static_cast<int>(failures);
}

namespace {
int checkDerivedErased(const std::string &source,
                       const lang::regions::InferredRelations &expected,
                       bool captured, bool removeLambda, unsigned families = 1,
                       bool checkHelper = false, bool expired = false) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, inspected = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << why << '\n';
    }
  };
  FrontendOptions options;
  options.overlook = [](const Diagnostic &d) { return d.code == "GTI-S2017"; };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++inspected;
    const auto addresses = enumerateMirBodyAddresses(mir);
    std::vector<std::optional<RegionRelations>> before;
    for (const auto address : addresses) {
      const auto *row = mir.regionRelations(address);
      before.push_back(row ? std::optional<RegionRelations>(*row)
                           : std::nullopt);
    }
    const auto unchanged = [&] {
      for (std::size_t i = 0; i < addresses.size(); ++i) {
        const auto *row = mir.regionRelations(addresses[i]);
        require((row ? std::optional<RegionRelations>(*row) : std::nullopt) ==
                    before[i],
                "derivation must neither publish nor modify any MIR row");
      }
    };
    const auto cold = deriveDispatchRequirements(hir, mir, schemes);
    unchanged();
    const auto warm = deriveDispatchRequirements(hir, mir, schemes);
    unchanged();
    require(cold == warm, "cold and provider-warm derivation agree");
    if (captured) {
      unsigned proved = 0;
      TypeTable types(mir, schemes);
      for (const auto &method : mir.functionInstances()) {
        if (!method.overrideMethod || method.pureVirtual || !method.owner)
          continue;
        const auto *owner = mir.findClassInstance(*method.owner);
        if (!owner)
          continue;
        const auto *shape = types.signature(
            {SchemeOwner::Kind::Function, method.declaration},
            MirBodyKind::Function, method.id, &owner->type,
            method.typeArguments, method.parameterTypes, &method.returnType);
        if (!shape || shape->privateReceiverBinders.empty())
          continue;
        ++proved;
        require(shape->receiver &&
                    shape->receiver->type.kind == SemanticType::Kind::Reference,
                "real captured receiver supplies quantified evidence");
        if (!shape->receiver ||
            shape->receiver->type.kind != SemanticType::Kind::Reference)
          continue;
        const SignatureShape saved = *shape;
        const InferredRelations none;
        const OverrideRelations relations{none, none};
        const auto raw = compareOverrideShapes(types, *shape, *shape,
                                               types.referent(*shape->receiver),
                                               method.id, &relations);
        require(!raw.unsupported.empty() && !raw.verification,
                "raw shape comparison cannot authenticate private receiver "
                "binders");
        const auto baseline =
            projectOverrideRequirements(mir, types, method, none);
        require(baseline.has_value(),
                "real hierarchy accepts valid private-binder evidence");
        const auto repeat =
            projectOverrideRequirements(mir, types, method, none);
        require(repeat == baseline,
                "repeat hierarchy comparison preserves exact result");
        // TypeTable returns const pointers in production; controlled malformed
        // input tests alter only this test-owned cache and restore it each
        // time.
        auto &mutableShape = *const_cast<SignatureShape *>(shape);
        const auto damaged = [&](auto change, const char *why) {
          mutableShape = saved;
          change(mutableShape);
          require(!projectOverrideRequirements(mir, types, method, none), why);
          mutableShape = saved;
          require(projectOverrideRequirements(mir, types, method, none) ==
                      baseline,
                  "restored producer evidence works after a failed comparison");
        };
        damaged(
            [](auto &s) {
              auto &proofs = s.privateReceiverBinders;
              std::swap(proofs.front().identity, proofs.back().identity);
            },
            "distinct valid binder identities cannot exchange slots");
        damaged([](auto &s) { s.privateReceiverBinders.clear(); },
                "absent proof refuses");
        damaged([](auto &s) { s.privateReceiverBinders.front().input = 1; },
                "parameter proof cannot attest receiver");
        damaged([](auto &s) { s.privateReceiverBinders.front().slot = 0; },
                "outer receiver borrow is not a private binder");
        damaged(
            [](auto &s) {
              s.privateReceiverBinders.front().identity = staticRegion;
            },
            "static identity is not quantified");
        damaged(
            [](auto &s) {
              s.privateReceiverBinders.front().identity =
                  s.sourcePositions.size();
            },
            "out-of-range identity refuses before indexing");
        damaged(
            [](auto &s) {
              s.sourcePositions[s.privateReceiverBinders.front().identity] =
                  staticRegion;
            },
            "identity must still map to bound region");
        damaged(
            [](auto &s) {
              s.privateReceiverBinders.push_back(
                  s.privateReceiverBinders.front());
            },
            "extra proof cannot be silently ignored");
        mutableShape = saved;
      }
      require(proved == 1, "one implementation with private receiver binders");
      const auto ordinary = checkRegions(hir, mir, schemes);
      unsigned guarded = 0;
      for (const auto &body : ordinary.bodies)
        if (body.name == "mut_move_function_model::invoke" &&
            body.verdict == RegionVerdict::Unsupported &&
            !body.row.determined &&
            body.unsupported.contains(
                "an override without ordinary receiver and relation positions"))
          ++guarded;
      require(guarded == 1, "comparison cannot admit a captured override");
    }
    require(cold.has_value(), "complete ordinary erased derivation exists");
    if (!cold)
      return;
    HirFunctionInstanceId callerId{};
    unsigned callers = 0;
    for (const auto &method : hir.functionInstances()) {
      if (!method.source || method.source->name().lexeme != "main")
        continue;
      ++callers;
      callerId = method.id;
      auto report = inspectDispatchCaller(hir, mir, schemes, method.id);
      require(report.has_value(), "complete caller proof available");
      if (!report)
        continue;
      const auto verdict =
          expired ? RegionVerdict::Rejected : RegionVerdict::Accepted;
      if (expired) {
        bool anchored = false;
        for (const auto &e : report->errors) {
          if (e.source && e.borrow && e.kind == "destroyed-while-borrowed") {
            const auto use = source.find("owner.view()");
            anchored |= e.borrow->start >= use && e.borrow->start < use + 12;
          }
        }
        require(anchored,
                "expired owner causes a source-anchored borrow conflict");
      }
      if (report->verdict != verdict)
        std::cerr << "caller conflicts " << report->errors.size()
                  << " unsupported " << report->unsupported.size() << "\n";
      require(report->verdict == verdict && !report->row.determined,
              "valid owner reaches caller without a published row");
      if (checkHelper) {
        for (bool swapArguments : {false, true}) {
          auto damaged = mir;
          auto *copy = const_cast<MirFunctionInstance *>(
              damaged.findFunctionInstance(method.id));
          unsigned changes = 0;
          for (auto &block : copy->body.blocks)
            for (auto &call : block.instructions)
              if (!call.tombstone && call.kind == MirInstructionKind::Call &&
                  call.receiver && call.operands.size() == 2 &&
                  call.operands[0].type == call.operands[1].type) {
                if (swapArguments)
                  std::swap(call.operands[0], call.operands[1]);
                else
                  *call.receiver = call.operands[0];
                ++changes;
              }
          require(changes == 1, "one asymmetric forwarding call");
          require(!inspectDispatchCaller(hir, damaged, schemes, method.id),
                  "mismatched MIR staging cannot certify an invocation");
        }
      }
      if (removeLambda && families == 1) {
        for (const auto kind : {IntrinsicKind::PolymorphicStorageReadMut,
                                IntrinsicKind::UniqueOwnerBorrowMut}) {
          auto missing = mir;
          unsigned changed = 0;
          for (const auto &target : mir.functionInstances()) {
            auto *copy = const_cast<MirFunctionInstance *>(
                missing.findFunctionInstance(target.id));
            // Leave the ordinary flows intact. Remove only return-loan
            // evidence from the arm that borrows this storage.
            for (auto &block : copy->body.blocks)
              for (const auto &op : block.instructions)
                if (!op.tombstone && op.intrinsic == kind && op.loan)
                  for (auto &exit : copy->body.blocks)
                    for (const auto &borrow : exit.instructions)
                      if (!borrow.tombstone &&
                          borrow.kind == MirInstructionKind::Borrow &&
                          borrow.operands.size() == 1 &&
                          borrow.operands.front().kind ==
                              MirOperandKind::Loan &&
                          borrow.operands.front().loan == *op.loan &&
                          exit.terminator.returnLoan &&
                          exit.terminator.returnLoan == borrow.loan) {
                        ++changed;
                        exit.terminator.returnLoan.reset();
                      }
          }
          require(
              deriveDispatchRequirements(hir, missing, schemes) == cold,
              "isolated return evidence loss preserves ordinary derivation");
          require(changed != 0, "fixture reaches both physical borrow paths");
          require(!inspectDispatchCaller(hir, missing, schemes, method.id),
                  "an unproved accessor arm cannot certify a caller");
        }
        auto missing = mir;
        unsigned changed = 0;
        for (const auto &target : mir.functionInstances())
          if (target.overrideMethod && !target.pureVirtual && target.owner) {
            auto *owner = const_cast<MirClassInstance *>(
                missing.findClassInstance(*target.owner));
            if (owner && !owner->virtualDispatch.empty()) {
              ++changed;
              owner->virtualDispatch.clear();
            }
          }
        require(changed != 0 &&
                    !inspectDispatchCaller(hir, missing, schemes, method.id),
                "missing virtual dispatch cannot certify a caller");
      }
      unchanged();
    }
    require(callers == 1, "one main caller checked");
    unsigned concrete = 0, pure = 0;
    for (const auto &method : hir.functionInstances()) {
      if (!method.source || method.source->name().lexeme != "invoke")
        continue;
      const auto *actual = mir.findFunctionInstance(method.id);
      if (!actual || !actual->virtualMethod)
        continue;
      actual->pureVirtual ? ++pure : ++concrete;
      const auto found = cold->find(actual->id);
      require(found != cold->end() && !found->second.empty() &&
                  found->second == expected,
              "each concrete and pure invoke has the exact zero-based needs");
    }
    require(concrete == families && pure == families,
            "checked real concrete and pure invoke rows");
    if (removeLambda && families == 1) {
      auto omitted = hir;
      unsigned foreign = 0;
      for (const auto &instance : omitted.functionInstances())
        if (instance.source && instance.source->name().lexeme == "free" &&
            instance.linkage == LanguageLinkage::C) {
          ++foreign;
          const_cast<HirFunctionInstance &>(instance).bodyOmitted = true;
        }
      require(foreign == 1, "one transitive foreign declaration");
      require(!deriveDispatchRequirements(omitted, mir, schemes),
              "a hidden C definition cannot stand for a foreign declaration");
    }
    if (checkHelper) {
      unsigned helpers = 0;
      for (const auto &instance : hir.functionInstances()) {
        if (!instance.source || instance.source->name().lexeme != "relay")
          continue;
        ++helpers;
        auto incomplete = hir;
        auto *origin = const_cast<HirFunctionInstance *>(
            incomplete.findFunctionInstance(instance.id));
        origin->bodyOmitted = true;
        require(
            !deriveDispatchRequirements(incomplete, mir, schemes),
            "a MIR helper whose source body was omitted is not a certificate");
        auto missing = mir;
        auto *helper = const_cast<MirFunctionInstance *>(
            missing.findFunctionInstance(instance.id));
        if (!helper) {
          require(false, "helper exists");
          continue;
        }
        TypeTable types(missing, schemes);
        const auto *shape = types.signature(
            {SchemeOwner::Kind::Function, helper->declaration},
            MirBodyKind::Function, helper->id, nullptr, helper->typeArguments,
            helper->parameterTypes, &helper->returnType);
        require(shape != nullptr, "ordinary helper signature");
        if (!shape)
          continue;
        helper->body.blocks.clear();
        helper->definitionKind = MirDefinitionKind::Declaration;
        const MirBodyAddress address{MirBodyKind::Function, helper->id};
        missing.recordRegionRelations(
            address, determinedRegionRelations(numbering(*shape), {}));
        require(regionRelationsForCall(missing.regionRelations(address),
                                       numbering(*shape),
                                       shape->unwritten.size())
                    .has_value(),
                "ordinary helper row is compatible");
        require(
            !deriveDispatchRequirements(hir, missing, schemes),
            "ordinary helper's stored row cannot hide missing dependencies");
        unchanged();
      }
      require(helpers == 1, "one transitive helper");
    }
    if (removeLambda) {
      unsigned removed = 0;
      for (const auto &lambda : mir.lambdaInstances()) {
        if (lambda.parameterTypes.size() != 2 || !lambda.captureTypes.empty())
          continue;
        auto missing = mir;
        auto *target =
            const_cast<MirLambdaInstance *>(missing.findLambda(lambda.id));
        target->body.blocks.clear();
        ++removed;
        require(!deriveDispatchRequirements(hir, missing, schemes),
                "missing reachable lambda cannot certify dispatch");
        TypeTable types(missing, schemes);
        const auto *shape = types.signature(*target);
        require(shape != nullptr, "omitted lambda has a real signature");
        if (!shape)
          continue;
        const MirBodyAddress address{MirBodyKind::Lambda, lambda.id};
        missing.recordRegionRelations(
            address, determinedRegionRelations(numbering(*shape), {}));
        require(regionRelationsForCall(missing.regionRelations(address),
                                       numbering(*shape),
                                       shape->unwritten.size())
                    .has_value(),
                "control has a compatible stored row");
        require(!deriveDispatchRequirements(hir, missing, schemes),
                "numbering alone cannot attest to an omitted lambda's "
                "dependencies");
        require(!inspectDispatchCaller(hir, missing, schemes, callerId),
                "a compatible stored row cannot replace a reachable lambda in "
                "a caller proof");
        unchanged();
      }
      require(removed == families, "omit each reachable lambda separately");
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "derive-erased-dispatch.gti", source,
      {root / "prelude.gti"}, {}, {root});
  // The ordinary checker refuses each erased call. Inspect its separate
  // diagnostic lowering without accepting or executing the program.
  require(inspected == 1, "one diagnostic MIR inspection");
  unsigned errors = 0;
  for (const auto &d : result.diagnostics)
    if (d.severity == DiagnosticSeverity::Error) {
      ++errors;
      if (d.code != "GTI-S2017")
        std::cerr << d.code << " " << d.message << '\n';
      require(d.code == "GTI-S2017", "only original erased-call refusals");
    }
  require(errors == families, "retain every ordinary refusal");
  if (!expired) {
    auto twin = source;
    const std::string owner = "  std::string owner{\"text\"};\n";
    twin.erase(twin.find(owner), owner.size());
    twin.insert(twin.find("    mut List in{};"), "  " + owner);
    failures += checkDerivedErased(twin, expected, captured, false, families,
                                   false, true);
  }
  return static_cast<int>(failures);
}
} // namespace

GTI_UNIT_TEST(region_check_derive_erased_swap_requirements) {
  return checkDerivedErased(R"fixture(
// #1092: The owner outlives both lists.
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
  std::string owner{"text"};
  mut List out{};
  {
    mut List in{};
    in.push_back(owner.view());
    exchange(out, in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)fixture",
                            {{2, 4}, {4, 2}}, false, true);
}

GTI_UNIT_TEST(region_check_derive_erased_push_requirements) {
  return checkDerivedErased(R"fixture(
// #1092: The owner outlives both lists.
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
void relay(mut List& a,mut List& b) { a.push_back(b[0u64]); }
int main() {
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { relay(a,b); unsafe { free(nullptr); } }};
  std::string owner{"text"};
  mut List out{};
  {
    mut List in{};
    in.push_back(owner.view());
    exchange(out, in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)fixture",
                            {{4, 2}}, false, false, 1, true);
}

GTI_UNIT_TEST(region_check_derive_nested_dispatch_requirements) {
  return checkDerivedErased(R"fixture(
// Two distinct erased signatures. The outer obligation needs the inner join.
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { mut std::move_only_function<int(mut List&,mut List&) mut> inner{
            [](mut List& x,mut List& y)->int {
              x.push_back(y[0u64]); unsafe { free(nullptr); } return 1;
            }};
        int done = inner(a,b); }};
  std::string owner{"text"};
  mut List out{};
  {
    mut List in{};
    in.push_back(owner.view());
    exchange(out, in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)fixture",
                            {{4, 2}}, false, true, 2);
}

GTI_UNIT_TEST(region_check_derive_erased_captured_requirements) {
  return checkDerivedErased(R"fixture(
// #1092: The owner outlives both lists.
import std.functional;
import std.string;
import std.utility;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  std::function<int(mut List&, mut List&)> first{[](mut List& a, mut List& b) -> int { a.swap(b); unsafe { free(nullptr); } return 1; }};
  mut std::move_only_function<int(mut List&, mut List&) mut> call{[first = std::move(first)](mut List& a, mut List& b) -> int { return first(a, b); }};
  std::string owner{"text"};
  mut List out{};
  {
    mut List in{};
    in.push_back(owner.view());
    int done = call(out, in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)fixture",
                            {{2, 4}, {4, 2}}, true, false, 2);
}

GTI_UNIT_TEST(region_check_dispatch_retained_owner) {
  using namespace lang;
  using namespace lang::regions;
  int inspected = 0;
  int observed = 0;
  FrontendOptions options;
  options.overlook = [](const Diagnostic &d) {
    return d.code == "GTI-S2017" || d.code == "GTI-S2018";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &method : hir.functionInstances()) {
      if (!method.source || method.source->name().lexeme != "main")
        continue;
      ++inspected;
      const auto report = inspectDispatchCaller(hir, mir, schemes, method.id);
      // This program already fails ordinary allocation checks. The probe
      // must not produce a forwarding certificate for the retained field.
      observed = !report;
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const std::string source = R"fixture(
import std.functional;
class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
};
class Retainer<lifetime a> {
  mut View<a> saved;
public:
  Retainer(View<a> initial) : saved(initial) {}
  int operator()(View<a> value, bool store) mut {
    if (store) { this.saved = value; }
    return this.saved.n;
  }
};
int global = 1;
int main() {
  mut std::move_only_function<int(View<_>, bool) mut> call{
      Retainer(View(global))};
  {
    int local = 2;
    int used = call(View(local), true);
  }
  return call(View(global), false);
}
)fixture";
  const auto analyze = [&](FrontendOptions opts) {
    return Frontend(opts).analyze(std::filesystem::current_path() /
                                      "test-retention.gti",
                                  source, {root / "prelude.gti"}, {}, {root});
  };
  const auto ordinary = analyze({});
  const auto initializer = source.find("{\n      Retainer(View(global))}");
  if (initializer == std::string::npos || ordinary.diagnostics.size() != 1 ||
      ordinary.diagnostics.front().code != "GTI-S2018" ||
      ordinary.diagnostics.front().severity != DiagnosticSeverity::Error ||
      ordinary.diagnostics.front().primary.start != initializer)
    return 1;
  // With the allocation refusal overlooked, MIR reports the retention
  // contract at the initializer itself. Neither path proves forwarding.
  const auto result = analyze(options);
  return inspected != 1 || !observed || result.diagnostics.size() != 1 ||
         result.diagnostics.front().code != "GTI-S2017" ||
         result.diagnostics.front().severity != DiagnosticSeverity::Error ||
         result.diagnostics.front().primary.start != initializer ||
         result.diagnostics.front().primary.end !=
             source.find('}', initializer) + 1;
}

GTI_UNIT_TEST(region_check_written_invocation_evidence) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, hooks = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << "written invocation: " << why << '\n';
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  for (bool split : {false, true}) {
    std::string source = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  mut std::move_only_function<for<lifetime a> void(mut List<a>&, mut List<a>&) mut> exchange{
      [](mut List& a, mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
  std::string owner{"text"};
  mut List out{};
  { mut List in{}; in.push_back(owner.view()); exchange(out, in); }
  return out[0u64] == "text" ? 0 : 1;
}
)";
    if (split) {
      auto at = source.find("for<lifetime a>");
      source.replace(at, std::string("for<lifetime a>").size(),
                     "for<lifetime a, lifetime b>");
      at = source.find("List<a>&) mut");
      source.replace(at, std::string("List<a>").size(), "List<b>");
    }
    FrontendOptions options;
    options.overlook = [](const Diagnostic &d) {
      return d.code == "GTI-S2017";
    };
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      ++hooks;
      unsigned mains = 0;
      for (const auto &f : hir.functionInstances()) {
        if (!f.source || f.source->name().lexeme != "main")
          continue;
        ++mains;
        WrittenInvocations evidence;
        const auto ordinary = inspectDispatchCaller(hir, mir, schemes, f.id);
        const auto observed =
            inspectDispatchCaller(hir, mir, schemes, f.id, &evidence);
        require(bool(ordinary) == bool(observed),
                "observation preserves report availability");
        if (ordinary && observed) {
          const auto sameError = [](const RegionCheckError &a,
                                    const RegionCheckError &b) {
            return a.kind == b.kind && a.message == b.message &&
                   a.instruction == b.instruction && a.source == b.source &&
                   a.borrow == b.borrow && a.path == b.path;
          };
          require(ordinary->verdict == observed->verdict &&
                      ordinary->inferred == observed->inferred &&
                      ordinary->unsupported == observed->unsupported &&
                      ordinary->verification == observed->verification &&
                      std::ranges::equal(ordinary->errors, observed->errors,
                                         sameError),
                  "observation preserves judgment and reasons");
        }
        if (evidence.unsupported)
          std::cerr << "written invocation: " << *evidence.unsupported << '\n';
        require(!evidence.unsupported && evidence.sites.size() == 1,
                "one exact written invocation");
        if (evidence.sites.size() != 1)
          continue;
        const auto &site = evidence.sites.front();
        require(site.arguments.size() == 2 &&
                    site.arguments[0] != site.arguments[1],
                "ordered distinct stages");
        require(site.shape.parameters.size() == 2 &&
                    site.shape.parameters[0].regions.size() == 2 &&
                    site.shape.parameters[1].regions.size() == 2,
                "actual list slot shapes");
        if (site.arguments.size() != 2 || site.shape.parameters.size() != 2 ||
            site.shape.parameters[0].regions.size() != 2 ||
            site.shape.parameters[1].regions.size() != 2)
          continue;
        require((site.shape.parameters[0].regions[1] ==
                 site.shape.parameters[1].regions[1]) == !split,
                "shared identity retained, split identities distinct");
        std::vector<SchemeOutlives> required;
        (void)instantiateSignature(
            site.signature, [](SchemeRegion q) { return q; }, required);
        require(required == site.signature.binder.printable().bounds,
                "complete binder bounds retained together");
        WrittenInvocations warm;
        (void)inspectDispatchCaller(hir, mir, schemes, f.id, &warm);
        require(!warm.unsupported && warm.sites.size() == 1 &&
                    warm.sites.front().signature == site.signature &&
                    warm.sites.front().shape.parameters.size() == 2 &&
                    warm.sites.front().shape.parameters[0].regions ==
                        site.shape.parameters[0].regions &&
                    warm.sites.front().shape.parameters[1].regions ==
                        site.shape.parameters[1].regions,
                "repeat evidence stable");
        for (unsigned mutation = 0; mutation != 8; ++mutation) {
          auto copy = mir;
          auto *body = const_cast<MirFunctionInstance *>(
              copy.findFunctionInstance(f.id));
          for (auto &block : body->body.blocks)
            for (auto &op : block.instructions) {
              if (mutation == 0 && op.id == site.invocation)
                std::swap(op.operands[0], op.operands[1]);
              if (mutation == 1 && op.id == site.receiver)
                op.callSite = 0;
              if (mutation == 2 && op.id == site.arguments[0])
                op.hirValue = 0;
              if (mutation == 3 && op.id == site.invocation)
                op.receiver = op.operands[0];
              if (mutation == 4 && op.id == site.invocation)
                op.tombstone = true;
              if (mutation == 5 && op.id == site.arguments[0])
                op.operands.front().place = site.storage;
              if (mutation == 6 && op.id == site.construction)
                op.constructorTarget.reset();
            }
          if (mutation == 7) {
            MirOperand *first = nullptr, *second = nullptr;
            for (auto &block : body->body.blocks)
              for (auto &op : block.instructions) {
                if (op.id == site.arguments[0])
                  first = &op.operands.at(0);
                if (op.id == site.arguments[1])
                  second = &op.operands.at(0);
              }
            if (first && second)
              std::swap(first->place, second->place);
          }
          WrittenInvocations damaged;
          (void)inspectDispatchCaller(hir, copy, schemes, f.id, &damaged);
          require(damaged.unsupported.has_value() && damaged.sites.empty(),
                  "damaged staging supplies no evidence");
        }
      }
      require(mains == 1, "one main per named fixture");
    };
    const auto result = Frontend(options).analyze(
        std::filesystem::current_path() / "written-invocation.gti", source,
        {root / "prelude.gti"}, {}, {root});
    for (const auto &d : result.diagnostics)
      require(d.severity != DiagnosticSeverity::Error || d.code == "GTI-S2017",
              d.message.c_str());
  }
  require(hooks == 2, "both actual named fixtures inspected");
  return static_cast<int>(failures);
}

// Each forwarding edge must preserve the final argument staging and the
// obligations of the complete erased dispatch family.
namespace {
int checkForwardingCaller(const std::string &source, bool member, bool expired,
                          unsigned expectedErrors,
                          bool independentStore = false, bool direct = false,
                          unsigned terminalCount = 1) {
  using namespace lang;
  using namespace lang::regions;
  int failures = 0, inspected = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      std::cerr << (member ? "member" : "free")
                << (expired ? " expired " : " live ") << why << '\n';
      ++failures;
    }
  };
  FrontendOptions options;
  options.overlook = [](const Diagnostic &d) { return d.code == "GTI-S2017"; };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &main : hir.functionInstances()) {
      if (!main.source || main.source->name().lexeme != "main")
        continue;
      ++inspected;
      const auto report = inspectDispatchCaller(hir, mir, schemes, main.id);
      require(report && !report->row.determined &&
                  report->verdict == (expired ? RegionVerdict::Rejected
                                              : RegionVerdict::Accepted),
              "missing or incorrect comparison verdict");
      if (expired) {
        const auto use =
            source.find(independentStore ? "more.view()" : "owner.view()");
        require(report && std::ranges::any_of(
                              report->errors,
                              [&](const auto &e) {
                                return e.kind == "destroyed-while-borrowed" &&
                                       e.borrow && e.borrow->start >= use &&
                                       e.borrow->start < use + 12;
                              }),
                "lost the conflict at the borrowed owner");
        continue;
      }
      if (independentStore) {
        // Keep earlier terminal sites and all forwarding edges intact.
        for (bool indirect : {false, true}) {
          auto damaged = mir;
          unsigned sites = 0;
          for (const auto &fn : hir.functionInstances()) {
            auto *copy = const_cast<MirFunctionInstance *>(
                damaged.findFunctionInstance(fn.id));
            if (!copy)
              continue;
            for (auto &block : copy->body.blocks)
              for (auto &call : block.instructions) {
                if (call.tombstone || call.kind != MirInstructionKind::Call ||
                    !call.functionTarget || call.operands.size() != 2)
                  continue;
                const auto *target =
                    mir.findFunctionInstance(*call.functionTarget);
                if (!target || !target->pureVirtual || ++sites != terminalCount)
                  continue;
                if (indirect)
                  call.functionPointerFunctionTarget = call.functionTarget;
                else
                  std::swap(call.operands[0], call.operands[1]);
              }
          }
          require(sites == terminalCount, "unexpected terminal dispatch count");
          require(!inspectDispatchCaller(hir, damaged, schemes, main.id),
                  "damaged terminal dispatch certified a caller");
        }
        continue;
      }
      for (const std::string_view name : {"main", "run", "outer", "forward"}) {
        if (direct && name == "outer")
          continue;
        if (name != "main" && (name == "run") != member)
          continue;
        for (bool indirect : {false, true}) {
          auto damaged = mir;
          unsigned changes = 0;
          for (const auto &fn : hir.functionInstances()) {
            if (!fn.source || fn.source->name().lexeme != name)
              continue;
            auto *copy = const_cast<MirFunctionInstance *>(
                damaged.findFunctionInstance(fn.id));
            for (auto &block : copy->body.blocks)
              for (auto &call : block.instructions) {
                auto &args = call.operands;
                if (!call.tombstone && call.kind == MirInstructionKind::Call &&
                    args.size() == (member || name == "forward" ? 2u : 3u) &&
                    args.back().type == args[args.size() - 2].type) {
                  if (indirect)
                    call.functionPointerFunctionTarget = call.functionTarget;
                  else
                    std::swap(args.back(), args[args.size() - 2]);
                  ++changes;
                }
              }
          }
          require(changes == 1, "one forwarding call must be changed");
          require(
              !inspectDispatchCaller(hir, damaged, schemes, main.id),
              "an indirect edge or permuted argument stage certified a caller");
        }
      }
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result =
      Frontend(options).analyze(std::filesystem::current_path() / "forward.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  require(inspected == 1, "expected one main body");
  unsigned errors = 0;
  for (const auto &d : result.diagnostics)
    if (d.severity == DiagnosticSeverity::Error) {
      ++errors;
      require(d.code == "GTI-S2017", "unexpected ordinary diagnostic");
    }
  require(errors == expectedErrors, "preserve the original refusal");
  return failures;
}
int forwardingCaller(bool member, bool expired) {
  const std::string source =
      std::string(R"(
import std.functional;
import std.string;
import std.vector;
using List = std::vector<std::string_view>;
void swap(mut List& a, mut List& b) { a.swap(b); }
)") +
      (member ? R"(
class Runner<X> {
  std::function<void(mut X&, mut X&)> exchange;
public:
  Runner(std::function<void(mut X&, mut X&)> f) : exchange(std::move(f)) {}
  void run(mut X& a, mut X& b) { this.exchange(a, b); }
};
)"
              : R"(
void forward<X>(std::function<void(mut X&, mut X&)>& f,
                mut X& a, mut X& b) { f(a, b); }
void outer<X>(std::function<void(mut X&, mut X&)>& f,
              mut X& a, mut X& b) { forward(f, a, b); }
)") + R"(
int main() {
  std::function<void(mut List&, mut List&)> exchange{swap};
)" + (expired ? "" : "  std::string owner{\"text\"};\n") +
      (member ? "  Runner<List> runner{std::move(exchange)};\n"
              : "  mut List a{}; mut List b{}; exchange(a, b);\n") +
      "  mut List out{};\n  {\n" +
      (expired ? "    std::string owner{\"text\"};\n" : "") +
      "    mut List in{};\n    in.push_back(owner.view());\n" +
      (member ? "    runner.run(out, in);" : "    outer(exchange, out, in);") +
      "\n  }\n  return out[0u64] == \"text\" ? 0 : 1;\n}\n";
  return checkForwardingCaller(source, member, expired, 1);
}

// A writable wrapper requires a separate choice of lifetimes at each call.
// The owner of the contained view must still cover the final read.
int mutableForwardingCaller(bool member, bool expired) {
  const auto source =
      std::string(R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
)") +
      (member ? R"(
class Runner<X> {
  mut std::move_only_function<void(mut X&, mut X&) mut> exchange;
public:
  Runner(std::move_only_function<void(mut X&, mut X&) mut> f)
      : exchange(std::move(f)) {}
  void run(mut X& a, mut X& b) mut { this.exchange(a, b); }
};
)"
              : R"(
void forward<X>(mut std::move_only_function<void(mut X&, mut X&) mut>& f,
                mut X& a, mut X& b) { f(a, b); }
void outer<X>(mut std::move_only_function<void(mut X&, mut X&) mut>& f,
              mut X& a, mut X& b) { forward(f, a, b); }
)") + R"(
int main() {
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
)" + (expired ? "" : "  std::string owner{\"text\"};\n") +
      (member ? "  mut Runner<List> runner{std::move(exchange)};\n" : "") +
      "  mut List out{};\n  {\n" +
      (expired ? "    std::string owner{\"text\"};\n" : "") +
      "    mut List in{};\n    in.push_back(owner.view());\n" +
      (member ? "    runner.run(out, in);" : "    outer(exchange, out, in);") +
      "\n  }\n  return out[0u64] == \"text\" ? 0 : 1;\n}\n";
  return checkForwardingCaller(source, member, expired, member ? 2 : 3);
}
} // namespace

GTI_UNIT_TEST(region_check_dispatch_forwarding_chain) {
  return forwardingCaller(false, false) + forwardingCaller(false, true);
}

GTI_UNIT_TEST(region_check_dispatch_forwarding_member) {
  return forwardingCaller(true, false) + forwardingCaller(true, true);
}

GTI_UNIT_TEST(region_check_dispatch_mutable_forwarding_chain) {
  return mutableForwardingCaller(false, false) +
         mutableForwardingCaller(false, true);
}

GTI_UNIT_TEST(region_check_dispatch_mutable_forwarding_member) {
  return mutableForwardingCaller(true, false) +
         mutableForwardingCaller(true, true);
}

namespace {
// The borrow stored by the helper has no connection to the callable. Even
// when the callable's own lifetimes are bound, this obligation must reach
// the caller's actual destination and source.
int forwardingStore(bool writable, bool expired) {
  std::string source = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
void swap(mut List& a, mut List& b) { a.swap(b); }
)";
  const std::string parameters =
      writable ? "(mut std::move_only_function<void(mut X&, mut X&) mut>& f,"
               : "(std::function<void(mut X&, mut X&)>& f,";
  const auto signature =
      parameters +
      " mut X& a, mut X& b, mut List& dest, std::string_view extra)";
  source += "void forward<X>" + signature + R"( {
  f(a, b);
  dest.push_back(extra);
}
)";
  source += "void outer<X>" + signature + R"( {
  forward(f, a, b, dest, extra);
}
int main() {
)";
  source += writable ? R"(
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
)"
                     : R"(
  std::function<void(mut List&, mut List&)> exchange{swap};
)";
  source += "  std::string owner{\"text\"};\n";
  const std::string more = "  std::string more{\"more\"};\n";
  if (!expired)
    source += more;
  source += R"(
  mut List first{};
  mut List a{};
  mut List b{};
  outer(exchange, a, b, first, owner.view());
  mut List dest{};
  mut List out{};
  {
)";
  if (expired)
    source += more;
  source += R"(
    mut List in{};
    in.push_back(owner.view());
    outer(exchange, out, in, dest, more.view());
  }
  return dest[0u64] == "more" ? 0 : 1;
}
)";
  return checkForwardingCaller(source, false, expired,
                               writable && !expired ? 3 : 1, true);
}
} // namespace

GTI_UNIT_TEST(region_check_dispatch_mutable_store) {
  return forwardingStore(true, false) + forwardingStore(true, true);
}

GTI_UNIT_TEST(region_check_dispatch_shared_store) {
  return forwardingStore(false, false) + forwardingStore(false, true);
}

// A forwarding call with distinct elided list positions has one fixed
// pattern. Both mutable arguments still carry the swap's store obligations.
namespace {
int concreteForwardingCaller(bool writable, bool expired) {
  std::string source = R"(
import std.functional;
import std.string;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
void swap(mut List& a, mut List& b) { a.swap(b); }
)";
  source += writable ? R"(
void forward(mut std::move_only_function<void(mut List&, mut List&) mut>& f,
)"
                     : R"(
void forward(std::function<void(mut List&, mut List&)>& f,
)";
  source += R"(
             mut List& a, mut List& b) { f(a, b); }
int main() {
)";
  source += writable ? R"(
  mut std::move_only_function<void(mut List&, mut List&) mut> exchange{
      [](mut List& a, mut List& b) { a.swap(b); unsafe { free(nullptr); } }};
)"
                     : R"(
  std::function<void(mut List&, mut List&)> exchange{swap};
)";
  const std::string owner = "  std::string owner{\"text\"};\n";
  if (!expired)
    source += owner;
  source += "  mut List out{};\n  {\n";
  if (expired)
    source += owner;
  source += R"(
    mut List in{};
    in.push_back(owner.view());
    forward(exchange, out, in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)";
  return checkForwardingCaller(source, false, expired, writable ? 2 : 1, false,
                               true);
}
} // namespace

GTI_UNIT_TEST(region_check_dispatch_concrete_forwarding) {
  return concreteForwardingCaller(false, false) +
         concreteForwardingCaller(false, true) +
         concreteForwardingCaller(true, false) +
         concreteForwardingCaller(true, true);
}

// A valid projection on one branch cannot certify the other branch.
GTI_UNIT_TEST(region_check_dispatch_terminal_branches) {
  return checkForwardingCaller(R"fixture(
import std.polymorphic;
import std.utility;
import std.functional;
import std.string;
import std.vector;
using List = std::vector<std::string_view>;
interface Target<R, Args...> { R invoke(Args... args); };
class Model<Callable, R, Args...> : public Target<R, Args...> {
  Callable value;
public:
  Model(Callable c) : value(std::move(c)) {}
  R invoke(Args... args) override { return this.value(args...); }
};
bool choose = true;
class Twice<R(Args...)> {
  mut std::inline_polymorphic<Target<R, Args...>, 32, 8> target{};
public:
  Twice<Callable>(Callable c) {
    this.target.replace(Model<Callable, R, Args...>(std::move(c)));
  }
  R operator()(Args... args) {
    if (choose) { return this.target.get().invoke(args...); }
    return this.target.get().invoke(args...);
  }
};
int swap(mut List& a, mut List& b) { a.swap(b); return 1; }
int main() {
  Twice<int(mut List&, mut List&)> exchange{swap};
  std::string owner{"text"};
  mut List a{};
  mut List b{};
  b.push_back(owner.view());
  return exchange(a, b);
}
)fixture",
                               false, false, 1, true, false, 2);
}

// Identical helper patterns at two sites still need two independent stores.
// Damage the edge after generation so the checker cannot rely on its producer.
GTI_UNIT_TEST(region_check_dispatch_store_evidence) {
  using namespace lang;
  using namespace lang::regions;
  GeneratedBody body;
  const InferredRelations needs{{0, 1}, {1, staticSlotPosition}};
  body.problem.regions.resize(5);
  body.problem.pointCount = 6;
  body.storeSpans.emplace(7, InstructionSpan{3, 1, 3, 1, 3});
  body.storeSpans.emplace(9, InstructionSpan{5, 3, 5, 3, 5});
  body.storeInputs.emplace(7, StoreInputs{3, 1, 2});
  body.storeInputs.emplace(9, StoreInputs{5, 3, 2});
  body.stores.emplace(7, StoreSite{3, {1, 2}, 0, 2});
  body.stores.emplace(9, StoreSite{5, {3, 4}, 2, 4});
  body.problem.flows = {
      {3, 1, 2}, {3, 2, staticRegion}, {5, 3, 4}, {5, 4, staticRegion}};
  for (MirInstructionId id : {7u, 7u, 9u, 9u})
    body.flows.push_back(
        {id, "a store in the contextual callee", FlowRole::ContextualStore});
  if (!body.verifiesStore(7, needs) || !body.verifiesStore(9, needs) ||
      body.verifiesStore(8, needs) || body.verifiesStore(9, {{0, 1}}) ||
      body.verifiesStore(9, {{0, 3}, {1, staticSlotPosition}}))
    return 1;
  int failures = 0;
  const auto damage = [&](auto edit) {
    auto copy = body;
    edit(copy);
    if (!copy.verifiesStore(7, needs) || copy.verifiesStore(9, needs))
      ++failures;
  };
  if (!body.coversStoreOrigins())
    ++failures;
  auto extra = body;
  extra.problem.flows.push_back({5, 3, 4});
  extra.flows.push_back(
      {9, "a store in the contextual callee", FlowRole::ContextualStore});
  if (extra.coversStoreOrigins())
    ++failures;
  auto overlap = body;
  overlap.storeSpans.at(9).first = 2;
  if (overlap.coversStoreOrigins())
    ++failures;
  auto duplicate = body;
  duplicate.storeSpans.at(9).point = 3;
  if (duplicate.coversStoreOrigins())
    ++failures;
  damage([](auto &b) { b.storeSpans.erase(9); });
  damage([](auto &b) { b.storeSpans.at(9).end = 4; });
  damage([](auto &b) { b.flows[2].role = FlowRole::Ordinary; });
  damage([](auto &b) { b.storeInputs.erase(9); });
  damage([](auto &b) { b.problem.regions[3].universal = true; });
  damage([](auto &b) { b.stores.at(9) = b.stores.at(7); });
  damage([](auto &b) { b.stores.at(9).positions = {1, 2}; });
  // A coherent but stale copy of both the mapping and its edges must
  // still disagree with the actual point or arguments of the second call.
  damage([](auto &b) {
    b.stores.at(9).point = 3;
    b.problem.flows[2].at = b.problem.flows[3].at = 3;
  });
  damage([](auto &b) {
    b.stores.at(9).positions = {1, 2};
    b.problem.flows[2].longer = 1;
    b.problem.flows[2].shorter = b.problem.flows[3].longer = 2;
  });
  // Copy the generator's inputs too. The outer MIR scheduler must still
  // place this instruction at its own point and in its own allocation span.
  damage([](auto &b) {
    b.storeInputs.at(9).point = b.stores.at(9).point = 3;
    b.problem.flows[2].at = b.problem.flows[3].at = 3;
  });
  damage([](auto &b) {
    b.storeInputs.at(9).base = 1;
    b.stores.at(9).positions = {1, 2};
    b.problem.flows[2].longer = 1;
    b.problem.flows[2].shorter = b.problem.flows[3].longer = 2;
  });
  // A result temporary is fresh and inside this instruction, but is not
  // one of the signature's formal regions.
  damage([](auto &b) {
    b.problem.regions.resize(6);
    b.storeSpans.at(9).end = 6;
    b.storeInputs.at(9).base = 4;
    b.stores.at(9).positions = {4, 5};
    b.problem.flows[2].longer = 4;
    b.problem.flows[2].shorter = b.problem.flows[3].longer = 5;
  });
  damage([](auto &b) { b.storeSpans.at(9).first = 4; });
  damage([](auto &b) { b.storeSpans.at(9).formalFirst = 2; });
  damage([](auto &b) { b.storeSpans.at(9).formalEnd = 4; });
  damage([](auto &b) { b.stores.at(9).first = 5; });
  damage([](auto &b) { b.problem.flows.pop_back(); });
  damage([](auto &b) { b.flows.pop_back(); });
  damage([](auto &b) { b.flows[2].instruction = 7; });
  damage([](auto &b) { b.flows[2].what = "a store in the callee"; });
  damage([](auto &b) { b.problem.flows[2].at = 3; });
  damage([](auto &b) { b.problem.flows[2].longer = 1; });
  damage([](auto &b) { b.problem.flows[3].shorter = 2; });
  return failures;
}

// Callable decisions use only named seeds. A bound cycle stays fresh,
// a fixed join spreads both ways, and each emitted edge keeps its origin.
GTI_UNIT_TEST(region_check_dispatch_deferred_replay) {
  using namespace lang;
  using namespace lang::regions;
  GeneratedBody body;
  body.problem.regions.resize(9);
  body.problem.pointCount = 4;
  body.problem.flows.push_back({0, 8, 1});
  body.flows.emplace_back(10, "existing");
  const std::vector<bool> seeds{false, true, true, true,
                                true,  true, true, true};
  const std::vector<CallableFlow> rows{
      {1, 1, 2, SlotKind::Callable, 11, "cycle"},
      {1, 2, 1, SlotKind::Callable, 11, "cycle"},
      {1, 3, 4, SlotKind::CovariantCallable, 12, "forward"},
      {1, 4, 3, SlotKind::ContravariantCallable, 13, "reverse"},
      {2, 3, 8, SlotKind::FixedCallable, 14, "fixed"},
      {2, 0, 5, SlotKind::Callable, 15, "static"},
      {2, 6, 5, SlotKind::Value, 16, "bound source"},
      {2, boundRegion, 7, SlotKind::Callable, 17, "explicit binder"},
      {3, 4, 3, SlotKind::ContravariantCallable, 18, "duplicate"}};
  auto plan = replayCallables(body, seeds, rows);
  const std::vector<bool> mask{false, true,  true, false,
                               false, false, true, true};
  if (!plan || plan->bound != mask)
    return 1;
  body.problem.flows = {{0, 8, 1}, {1, 3, 4}, {1, 3, 4}, {2, 3, 8},
                        {2, 8, 3}, {2, 5, 0}, {3, 3, 4}};
  body.flows = {{10, "existing"}, {12, "forward"}, {13, "reverse"},
                {14, "fixed"},    {14, "fixed"},   {15, "static"},
                {18, "duplicate"}};
  plan->requests.emplace(20, RankCallRequest{{MirBodyKind::Function, 1},
                                             {true, false},
                                             std::vector<bool>{false, true}});
  plan->requests.emplace(21, RankCallRequest{{MirBodyKind::Function, 2},
                                             {false, true},
                                             std::vector<bool>{true, false}});
  plan->requests.emplace(
      22, RankCallRequest{{MirBodyKind::Function, 3}, {}, std::nullopt});
  body.rankCalls = plan->requests;
  if (!plan->matches(body, mask) || plan->matches(body, seeds))
    return 2;
  int failures = 0;
  const auto damage = [&](auto edit) {
    auto copy = body;
    edit(copy);
    if (plan->matches(copy, mask))
      ++failures;
  };
  damage([](auto &b) {
    std::swap(b.rankCalls.at(20).callee, b.rankCalls.at(21).callee);
  });
  damage([](auto &b) {
    std::swap(b.rankCalls.at(20).used, b.rankCalls.at(21).used);
  });
  damage([](auto &b) {
    std::swap(b.rankCalls.at(20).actual, b.rankCalls.at(21).actual);
  });
  damage([](auto &b) { b.rankCalls.at(22).actual.emplace(); });
  damage([](auto &b) { b.flows[0].role = FlowRole::ContextualStore; });
  damage([](auto &b) { b.problem.flows[0].longer = 1; });
  damage([](auto &b) { b.flows[2].instruction = 12; });
  damage([](auto &b) { b.problem.flows[4].at = 3; });
  damage([](auto &b) {
    b.problem.flows.pop_back();
    b.flows.pop_back();
  });
  damage([](auto &b) {
    b.problem.flows.push_back({3, 3, 4});
    b.flows.emplace_back(18, "duplicate");
  });
  if (replayCallables(body, seeds, {{2, 8, boundRegion, SlotKind::Callable}}) ||
      replayCallables(body, seeds,
                      {{2, boundRegion, 8, SlotKind::FixedCallable}}) ||
      replayCallables(body, seeds, {{2, 8, 1, SlotKind::Value}}) ||
      replayCallables(body, seeds, {{2, 9, 1, SlotKind::Callable}}))
    ++failures;
  return failures;
}
