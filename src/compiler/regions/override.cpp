#include "override.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>

namespace lang::regions {
namespace {

using Kind = SemanticType::Kind;

// One override against one method it overrides. The lifetimes of the
// overridden signature are any that a caller chooses. The override's own must
// then exist such that its parameters take what the caller passes, its result
// is what the caller expects, and everything it takes for granted holds.
class Comparison {
public:
  Comparison(TypeTable &types, const SignatureShape &own,
             const SignatureShape &base, HirFunctionInstanceId method,
             OverrideResult &result)
      : types(types), own(own), base(base), method(method), result(result) {
    problem.regions.push_back({.universal = true});
    problem.blocks.push_back({.first = 0, .last = 1, .successors = {}});
    problem.pointCount = 2;
  }

  // `inner` is the base as the object of the override's class has it, with
  // that object's positions.
  void run(const Typed &inner) {
    if (!own.receiver || !base.receiver ||
        own.receiver->type.kind != base.receiver->type.kind ||
        own.parameters.size() != base.parameters.size() ||
        own.result.has_value() != base.result.has_value())
      return fail("an override whose signature has another form");
    // Bound slots are not indexes into an ordinary signature namespace. An
    // object has one where its type names a callable that takes any lifetime.
    // That says nothing about the object, but its base must have the same one.
    const auto numbered = [](const SignatureShape &shape, Region position) {
      return position != boundRegion && position <= shape.unwritten.size();
    };
    const auto valid = [&](const SignatureShape &shape) {
      const auto typed = [&](const Typed &type) {
        return std::ranges::all_of(type.regions, [&](Region position) {
          return position == boundRegion || numbered(shape, position);
        });
      };
      if (!typed(*shape.receiver) ||
          (shape.receiver->type.kind == Kind::Reference &&
           (shape.receiver->regions.empty() ||
            shape.receiver->regions.front() == boundRegion)))
        return false;
      for (const auto &parameter : shape.parameters)
        if (!typed(parameter))
          return false;
      if (shape.result && !typed(*shape.result))
        return false;
      return std::ranges::all_of(shape.declared, [&](const auto &relation) {
        return numbered(shape, relation.first) &&
               numbered(shape, relation.second);
      });
    };
    if (!valid(own) || !valid(base) ||
        !std::ranges::all_of(inner.regions, [&](Region position) {
          return (position == boundRegion || numbered(own, position)) &&
                 (position == staticRegion ||
                  std::ranges::find(own.receiver->regions, position) !=
                      own.receiver->regions.end());
        }))
      return fail(
          "an override without ordinary receiver and relation positions");
    // The object's lifetimes and the borrow of it are the caller's too.
    mine.assign(own.unwritten.size() + 1, staticRegion);
    for (const Region position : own.receiver->regions)
      if (position != staticRegion && position != boundRegion &&
          mine[position] == staticRegion)
        mine[position] = caller(own, position);
    const bool reference = own.receiver->type.kind == Kind::Reference;
    const Typed object = renamed(
        reference ? types.referent(*own.receiver) : *own.receiver, numbers());
    if (reference)
      for (const Region region : object.regions)
        if (region != boundRegion)
          problem.known.emplace_back(region, mine[own.receiver->regions[0]]);
    for (const auto &relation : types.bounds(object))
      if (relation.first != boundRegion && relation.second != boundRegion)
        problem.known.push_back(relation);

    theirs.assign(base.unwritten.size() + 1, staticRegion);
    std::vector<Region> seen;
    if (reference)
      seen.push_back(mine[own.receiver->regions[0]]);
    for (const Region region : renamed(inner, numbers()).regions)
      seen.push_back(region);
    if (seen.size() != base.receiver->regions.size())
      return fail("an override whose base has other lifetimes");
    std::set<Region> met;
    for (std::size_t i = 0; i < seen.size(); ++i) {
      const Region position = base.receiver->regions[i];
      if (position == boundRegion || seen[i] == boundRegion) {
        if (position != seen[i])
          return fail("an override whose base has other lifetimes");
        continue;
      }
      if (position == staticRegion
              ? seen[i] != staticRegion
              : !met.insert(position).second && theirs[position] != seen[i])
        return fail("an override whose base joins two lifetimes");
      theirs[position] = seen[i];
    }
    for (Region position = 1; position < theirs.size(); ++position)
      if (!met.contains(position))
        theirs[position] = caller(base, position);
    for (Region position = 1; position < mine.size(); ++position)
      if (mine[position] == staticRegion) {
        problem.regions.push_back({});
        mine[position] = static_cast<Region>(problem.regions.size() - 1);
      }
    for (const auto &[longer, shorter] : base.declared)
      problem.known.emplace_back(theirs[longer], theirs[shorter]);
    // A call through the base gives what the base's type names there.
    for (const auto &[longer, shorter] : base.askedOfCall)
      problem.known.emplace_back(theirs[longer], theirs[shorter]);
    for (const auto &[longer, shorter] : own.declared)
      flow(mine[longer], mine[shorter]);
    for (std::size_t i = 0; i < own.parameters.size(); ++i)
      relate(renamed(base.parameters[i], numbers(theirs)),
             renamed(own.parameters[i], numbers()));
    const std::size_t resultFlows = problem.flows.size();
    if (own.result)
      relate(renamed(*own.result, numbers()),
             renamed(*base.result, numbers(theirs)));

    const Solution solution = solve(problem);
    if (auto wrong = verifySolution(problem, solution))
      result.verification = std::move(wrong);
    for (const MissingRelation &missing : solution.missing)
      result.missing.push_back(
          {name(missing.longer), name(missing.shorter), method,
           std::ranges::any_of(missing.path, [&](std::size_t step) {
             return step >= resultFlows;
           })});
  }

private:
  TypeTable &types;
  const SignatureShape &own;
  const SignatureShape &base;
  HirFunctionInstanceId method;
  OverrideResult &result;
  Problem problem;
  // The region of each position; 0 is `static`.
  std::vector<Region> mine;
  std::vector<Region> theirs;
  std::map<Region, std::string> names;

  void fail(std::string reason) {
    result.unsupported.push_back(std::move(reason));
  }

  [[nodiscard]] std::vector<Region> numbers() const { return numbers(mine); }
  [[nodiscard]] static std::vector<Region>
  numbers(const std::vector<Region> &all) {
    return {all.begin() + 1, all.end()};
  }

  Region caller(const SignatureShape &shape, Region position) {
    problem.regions.push_back({.universal = true});
    const auto region = static_cast<Region>(problem.regions.size() - 1);
    names[region] = lifetimeName(shape, position - 1);
    return region;
  }
  [[nodiscard]] std::string name(Region region) const {
    const auto found = names.find(region);
    return found == names.end() ? "static" : found->second;
  }

  void flow(Region longer, Region shorter) {
    if (longer == boundRegion || shorter == boundRegion)
      return fail("an override relation without its callable binder context");
    if (longer == shorter || longer == staticRegion)
      return;
    problem.flows.push_back({0, longer, shorter});
  }
  void relate(const Typed &from, const Typed &to) {
    if (!sameShape(from.type, to.type) ||
        !types.flows(from, to, [&](Region longer, Region shorter) {
          flow(longer, shorter);
        }))
      fail("an override whose types are not those of its base");
  }
};

} // namespace

bool isNeeded(const InferredRelations *needs, Region number) {
  return needs && std::ranges::any_of(*needs, [&](const auto &relation) {
           return relation.first == number - 1 || relation.second == number - 1;
         });
}

OverrideResult compareOverrideShapes(TypeTable &types,
                                     const SignatureShape &own,
                                     const SignatureShape &base,
                                     const Typed &baseInOwn,
                                     HirFunctionInstanceId method) {
  OverrideResult result;
  Comparison(types, own, base, method, result).run(baseInOwn);
  return result;
}

namespace {

using Overridden =
    std::function<void(const SignatureShape &own, const SignatureShape &base,
                       const Typed &baseInOwn, HirFunctionInstanceId method)>;

// Visits every method that `function` overrides. Returns why one was missed.
std::vector<std::string> visitOverridden(const MirProgram &program,
                                         TypeTable &types,
                                         const MirFunctionInstance &function,
                                         const Overridden &visit) {
  std::vector<std::string> missed;
  const std::set<FunctionId> roots(function.virtualRoots.begin(),
                                   function.virtualRoots.end());
  std::set<FunctionId> open = roots;
  open.erase(function.declaration);
  const MirClassInstance *owner =
      function.owner ? program.findClassInstance(*function.owner) : nullptr;
  if (open.empty())
    return missed;
  if (!owner)
    return {"an override without its owning class"};
  types.setReport(
      [&](std::string reason) { missed.push_back(std::move(reason)); });
  const auto signature = [&](const MirFunctionInstance &method,
                             const SemanticType &object) {
    return types.signature({SchemeOwner::Kind::Function, method.declaration},
                           MirBodyKind::Function, method.id, &object,
                           method.typeArguments, method.parameterTypes,
                           &method.returnType);
  };
  const SignatureShape *own = signature(function, owner->type);
  if (own && own->receiver &&
      !(own->receiver->type.kind == Kind::Reference &&
        own->receiver->regions.empty())) {
    std::vector<Typed> pending{own->receiver->type.kind == Kind::Reference
                                   ? types.referent(*own->receiver)
                                   : *own->receiver};
    while (!pending.empty()) {
      const Typed object = std::move(pending.back());
      pending.pop_back();
      for (const auto &[member, inner] : types.members(object)) {
        if (member.kind != SchemeMember::Kind::Base)
          continue;
        pending.push_back(inner);
        const auto declaring = program.findClassByType(inner.type);
        if (declaring == program.classInstances().end())
          continue;
        // Every overridden method counts, not only the first one: a call can
        // name any of them.
        for (const MirFunctionInstance &method : program.functionInstances()) {
          if (method.owner != declaring->id ||
              (!roots.contains(method.declaration) &&
               std::none_of(
                   method.virtualRoots.begin(), method.virtualRoots.end(),
                   [&](FunctionId root) { return roots.contains(root); })))
            continue;
          if (const SignatureShape *base = signature(method, inner.type)) {
            open.erase(method.declaration);
            for (const FunctionId root : method.virtualRoots)
              open.erase(root);
            visit(*own, *base, inner, method.id);
          } else {
            missed.push_back(
                "an override without the signature of its base method");
          }
        }
      }
    }
  }
  if (!open.empty())
    missed.push_back("an override without the method it overrides");
  types.setReport({});
  return missed;
}

} // namespace

OverrideResult compareOverride(const MirProgram &program, TypeTable &types,
                               const MirFunctionInstance &function) {
  OverrideResult result;
  const auto missed = visitOverridden(
      program, types, function,
      [&](const SignatureShape &own, const SignatureShape &base,
          const Typed &inner, HirFunctionInstanceId method) {
        auto compared = compareOverrideShapes(types, own, base, inner, method);
        result.missing.insert(result.missing.end(), compared.missing.begin(),
                              compared.missing.end());
        result.unsupported.insert(result.unsupported.end(),
                                  compared.unsupported.begin(),
                                  compared.unsupported.end());
        if (compared.verification)
          result.verification = std::move(compared.verification);
      });
  result.unsupported.insert(result.unsupported.end(), missed.begin(),
                            missed.end());
  return result;
}

std::optional<std::vector<DispatchedNeeds>>
dispatchNeeds(const MirProgram &program, TypeTable &types,
              const MirFunctionInstance &function,
              const InferredRelations &needs) {
  std::vector<DispatchedNeeds> all;
  bool complete = true;
  const auto missed = visitOverridden(
      program, types, function,
      [&](const SignatureShape &own, const SignatureShape &base,
          const Typed &inner, HirFunctionInstanceId method) {
        // Classes with a virtual method are invariant in what they name, so
        // the base's lifetimes and the override's are the same ones. Those of
        // the parameters are the caller's choice for both. The first one of a
        // receiver that is a reference is the borrow of the object.
        const std::size_t skip =
            base.receiver && base.receiver->type.kind == Kind::Reference;
        bool same =
            base.receiver &&
            base.receiver->regions.size() == inner.regions.size() + skip &&
            own.parameters.size() == base.parameters.size();
        for (std::size_t i = 0; same && i < own.parameters.size(); ++i)
          same = own.parameters[i].regions.size() ==
                 base.parameters[i].regions.size();
        if (!same) {
          complete = false;
          return;
        }
        // What the base calls the override's lifetime at `position`.
        const auto named = [&](std::size_t position) {
          std::vector<std::size_t> found;
          const auto pair = [&](Region mine, Region other) {
            if (mine == position + 1 && other != staticRegion &&
                other != boundRegion &&
                std::ranges::find(found, other - 1) == found.end())
              found.push_back(other - 1);
          };
          for (std::size_t i = 0; i < inner.regions.size(); ++i)
            pair(inner.regions[i], base.receiver->regions[i + skip]);
          for (std::size_t i = 0; i < own.parameters.size(); ++i)
            for (std::size_t j = 0; j < own.parameters[i].regions.size(); ++j)
              pair(own.parameters[i].regions[j], base.parameters[i].regions[j]);
          return found;
        };
        DispatchedNeeds one{.method = method};
        for (const auto &[longer, shorter] : needs) {
          const std::vector<std::size_t> from = named(longer);
          const std::vector<std::size_t> to =
              shorter == staticSlotPosition
                  ? std::vector<std::size_t>{staticSlotPosition}
                  : named(shorter);
          complete = complete && !from.empty() && !to.empty();
          for (const std::size_t first : from)
            for (const std::size_t second : to) {
              if (first == second)
                continue;
              complete =
                  complete && (second == staticSlotPosition
                                   ? base.inferableStatic(first)
                                   : base.inferableOutlives(first, second));
              one.needs.emplace_back(first, second);
            }
        }
        all.push_back(std::move(one));
      });
  if (!complete || !missed.empty())
    return std::nullopt;
  return all;
}

OverrideResult compareCallable(TypeTable &types, const SignatureShape &target,
                               const InferredRelations *needs,
                               const SignatureShape &promised) {
  OverrideResult result;
  const auto fail = [&](std::string reason) {
    result.unsupported.push_back(std::move(reason));
  };
  if (target.parameters.size() != promised.parameters.size() ||
      target.result.has_value() != promised.result.has_value()) {
    fail("a conversion to a callable whose signature has another form");
    return result;
  }
  // A pointer cannot say what a call of a method owes the type of its object.
  if (!target.askedOfCall.empty()) {
    fail("a conversion of a method that asks its object's type");
    return result;
  }
  Problem problem;
  problem.regions.push_back({.universal = true});
  problem.blocks.push_back({.first = 0, .last = 1, .successors = {}});
  problem.pointCount = 2;
  const auto add = [&](bool universal) {
    problem.regions.push_back({.universal = universal});
    return static_cast<Region>(problem.regions.size() - 1);
  };
  // The caller through the callable chooses its lifetimes, and the call finds
  // the target's.
  std::vector<Region> theirs, mine;
  for (std::size_t i = 0; i < promised.unwritten.size(); ++i)
    theirs.push_back(add(true));
  for (std::size_t i = 0; i < target.unwritten.size(); ++i)
    mine.push_back(add(false));
  for (const Region region : target.generic)
    if (!isNeeded(needs, region))
      mine[region - 1] = boundRegion;
  // How long the borrow of the target lasts is nobody's choice.
  if (target.receiver)
    for (const Region region : target.receiver->regions)
      if (region != staticRegion && region != boundRegion &&
          mine[region - 1] != boundRegion)
        problem.regions[mine[region - 1]].universal = true;
  const auto at = [](const std::vector<Region> &regions, Region number) {
    return number == staticRegion || number == boundRegion
               ? number
               : regions[number - 1];
  };
  const auto flow = [&](Region longer, Region shorter) {
    // What a signature binds outlives whatever the declaration asks.
    if (longer == shorter || longer == staticRegion || longer == boundRegion)
      return;
    if (shorter == boundRegion)
      return fail(std::string(callableForOneLifetime));
    problem.flows.push_back({0, longer, shorter});
  };
  const auto relate = [&](const Typed &from, const Typed &to) {
    if (!sameShape(from.type, to.type) || !types.flows(from, to, flow))
      fail("a conversion to a callable whose types are not its own");
  };
  for (const auto &[longer, shorter] : promised.declared)
    problem.known.emplace_back(at(theirs, longer), at(theirs, shorter));
  for (const auto &[longer, shorter] : target.declared)
    flow(at(mine, longer), at(mine, shorter));
  if (needs)
    for (const auto &[longer, shorter] : *needs)
      flow(mine[longer],
           shorter == staticSlotPosition ? staticRegion : mine[shorter]);
  for (std::size_t i = 0; i < target.parameters.size(); ++i)
    relate(renamed(promised.parameters[i], theirs),
           renamed(target.parameters[i], mine));
  if (target.result)
    relate(renamed(*target.result, mine), renamed(*promised.result, theirs));

  const Solution solution = solve(problem);
  if (auto wrong = verifySolution(problem, solution))
    result.verification = std::move(wrong);
  // The callable's lifetimes have the first regions, in their order.
  for (const MissingRelation &missing : solution.missing) {
    if (missing.longer > theirs.size() || missing.shorter > theirs.size())
      fail("a conversion that needs something of the function's own object");
    else
      result.needs.emplace_back(missing.longer, missing.shorter);
  }
  return result;
}

} // namespace lang::regions
