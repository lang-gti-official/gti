#include "override.h"

#include <algorithm>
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
  void run(const Typed &inner, const OverrideRelations *relations,
           InferredRelations *projection = nullptr) {
    if (!own.receiver || !base.receiver ||
        own.receiver->type.kind != base.receiver->type.kind ||
        own.parameters.size() != base.parameters.size() ||
        own.result.has_value() != base.result.has_value())
      return fail("an override whose signature has another form");
    // Bound slots are not indexes into an ordinary signature namespace.
    // Receiver/base storage needs a separate quantified comparison; refusing
    // it here must precede every indexing or assumption about those slots.
    const auto numbered = [](const SignatureShape &shape, Region position) {
      return position != boundRegion && position <= shape.unwritten.size();
    };
    const auto valid = [&](const SignatureShape &shape) {
      const auto typed = [&](const Typed &type, bool allowBound) {
        return std::ranges::all_of(type.regions, [&](Region position) {
          return (allowBound && position == boundRegion) ||
                 numbered(shape, position);
        });
      };
      if (!typed(*shape.receiver, false) ||
          (shape.receiver->type.kind == Kind::Reference &&
           shape.receiver->regions.empty()))
        return false;
      for (const auto &parameter : shape.parameters)
        if (!typed(parameter, true))
          return false;
      if (shape.result && !typed(*shape.result, true))
        return false;
      return std::ranges::all_of(shape.declared, [&](const auto &relation) {
        return numbered(shape, relation.first) &&
               numbered(shape, relation.second);
      });
    };
    if (!valid(own) || !valid(base) ||
        !std::ranges::all_of(inner.regions, [&](Region position) {
          return numbered(own, position) &&
                 (position == staticRegion ||
                  std::ranges::find(own.receiver->regions, position) !=
                      own.receiver->regions.end());
        }))
      return fail(
          "an override without ordinary receiver and relation positions");
    // The object's lifetimes and the borrow of it are the caller's too.
    mine.assign(own.unwritten.size() + 1, staticRegion);
    for (const Region position : own.receiver->regions)
      if (position != staticRegion && mine[position] == staticRegion)
        mine[position] = caller(own, position);
    const bool reference = own.receiver->type.kind == Kind::Reference;
    const Typed object = renamed(
        reference ? types.referent(*own.receiver) : *own.receiver, numbers());
    if (reference)
      for (const Region region : object.regions)
        problem.known.emplace_back(region, mine[own.receiver->regions[0]]);
    for (const auto &relation : types.bounds(object))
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
    for (const auto &[longer, shorter] : own.declared)
      flow(mine[longer], mine[shorter]);
    if (relations) {
      // Remap only after the receiver projection and the independent
      // caller and implementation positions have all been assigned.
      const auto mapNeeds = [](const InferredRelations &needs,
                               const std::vector<Region> &positions,
                               const auto &apply) {
        for (const auto &[longer, shorter] : needs) {
          if (longer >= positions.size() - 1 ||
              (shorter != staticSlotPosition &&
               shorter >= positions.size() - 1))
            return false;
          apply(positions[longer + 1], shorter == staticSlotPosition
                                           ? staticRegion
                                           : positions[shorter + 1]);
        }
        return true;
      };
      if (!mapNeeds(relations->promised, theirs,
                    [&](Region from, Region to) {
                      problem.known.emplace_back(from, to);
                    }) ||
          !mapNeeds(relations->required, mine,
                    [&](Region from, Region to) { flow(from, to); }))
        return fail("an override relation outside its signature");
    }
    for (std::size_t i = 0; i < own.parameters.size(); ++i)
      relate(renamed(base.parameters[i], numbers(theirs)),
             renamed(own.parameters[i], numbers()));
    if (own.result)
      relate(renamed(*own.result, numbers()),
             renamed(*base.result, numbers(theirs)));

    const Solution solution = solve(problem);
    if (auto wrong = verifySolution(problem, solution))
      result.verification = std::move(wrong);
    if (projection) {
      // Only base universals have names the caller can use. Two positions
      // mapped to the same implementation lifetime are not interchangeable
      // at a call through the base. Refuse ambiguous inverses.
      std::map<Region, std::size_t> inverse;
      for (std::size_t i = 1; i < theirs.size(); ++i)
        if (theirs[i] == staticRegion ||
            !inverse.emplace(theirs[i], i - 1).second)
          return fail("an ambiguous projection onto a base lifetime");
      for (const auto &missing : solution.missing) {
        const auto from = inverse.find(missing.longer);
        const auto to = inverse.find(missing.shorter);
        if (from == inverse.end() ||
            (to == inverse.end() && missing.shorter != staticRegion))
          return fail("an override requirement outside the base signature");
        projection->emplace_back(from->second, missing.shorter == staticRegion
                                                   ? staticSlotPosition
                                                   : to->second);
      }
      return;
    }
    for (const MissingRelation &missing : solution.missing)
      result.missing.push_back(
          {name(missing.longer), name(missing.shorter), method});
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
    names[region] =
        position <= shape.names.size() && !shape.names[position - 1].empty()
            ? "'" + shape.names[position - 1] + "'"
            : "lifetime #" + std::to_string(position - 1);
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
                                     HirFunctionInstanceId method,
                                     const OverrideRelations *relations) {
  OverrideResult result;
  Comparison(types, own, base, method, result).run(baseInOwn, relations);
  return result;
}

static OverrideResult compareHierarchy(
    const MirProgram &program, TypeTable &types,
    const MirFunctionInstance &function, const DispatchContracts *contracts,
    DispatchContracts *projection) {
  OverrideResult result;
  const std::set<FunctionId> roots(function.virtualRoots.begin(),
                                   function.virtualRoots.end());
  std::set<FunctionId> open = roots;
  open.erase(function.declaration);
  const MirClassInstance *owner =
      function.owner ? program.findClassInstance(*function.owner) : nullptr;
  if (open.empty())
    return result;
  if (!owner) {
    result.unsupported.push_back("an override without its owning class");
    return result;
  }
  types.setReport([&](std::string reason) {
    result.unsupported.push_back(std::move(reason));
  });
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
        if (declaring == program.classInstances().end()) {
          if (projection)
            result.unsupported.push_back("an unavailable base during projection");
          continue;
        }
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
            // An intermediate method cannot supply the root's projection.
            if (!projection)
              for (const FunctionId root : method.virtualRoots)
                open.erase(root);
            std::optional<OverrideRelations> obligations;
            if (contracts) {
              const auto required = contracts->find(function.id);
              const auto promised = contracts->find(method.id);
              if (projection && required != contracts->end()) {
                // Ask what remains with just the declared bounds. No inferred
                // promise, including one from a sibling, is available here.
                const InferredRelations none;
                const OverrideRelations query{required->second, none};
                Comparison(types, *own, *base, method.id, result)
                    .run(inner, &query, &(*projection)[method.id]);
                continue;
              }
              if (required == contracts->end() ||
                  promised == contracts->end()) {
                result.unsupported.push_back(
                    "an override without both dispatch contracts");
                continue;
              }
              obligations.emplace(
                  OverrideRelations{required->second, promised->second});
            }
            auto compared =
                compareOverrideShapes(types, *own, *base, inner, method.id,
                                      obligations ? &*obligations : nullptr);
            result.missing.insert(result.missing.end(),
                                  compared.missing.begin(),
                                  compared.missing.end());
            result.unsupported.insert(result.unsupported.end(),
                                      compared.unsupported.begin(),
                                      compared.unsupported.end());
            if (compared.verification)
              result.verification = std::move(compared.verification);
          } else {
            result.unsupported.push_back(
                "an override without the signature of its base method");
          }
        }
      }
    }
  }
  if (!open.empty())
    result.unsupported.push_back("an override without the method it overrides");
  types.setReport({});
  return result;
}

OverrideResult compareOverride(const MirProgram &program, TypeTable &types,
                               const MirFunctionInstance &function,
                               const DispatchContracts *contracts) {
  return compareHierarchy(program, types, function, contracts, nullptr);
}

std::optional<DispatchContracts>
projectOverrideRequirements(const MirProgram &program, TypeTable &types,
                            const MirFunctionInstance &function,
                            const InferredRelations &required) {
  if (program.findFunctionInstance(function.id) != &function ||
      function.virtualRoots.empty())
    return std::nullopt;
  DispatchContracts inputs{{function.id, required}}, projection;
  const auto found =
      compareHierarchy(program, types, function, &inputs, &projection);
  if (!found.unsupported.empty() || found.verification ||
      !found.missing.empty() || projection.empty() ||
      projection.contains(function.id))
    return std::nullopt;
  for (auto &[id, row] : projection) {
    std::ranges::sort(row);
    row.erase(std::unique(row.begin(), row.end()), row.end());
    inputs.emplace(id, row);
  }
  // Replay independently against the exact original shapes and obligations.
  const auto proof = compareOverride(program, types, function, &inputs);
  if (!proof.unsupported.empty() || proof.verification ||
      !proof.missing.empty())
    return std::nullopt;
  return projection;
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
  // A signature uses one-based numbers. An inferred requirement uses
  // zero-based slots. Neither can name a nested binder in a declaration.
  const auto valid = [](const SignatureShape &shape) {
    const auto ordinary = [&](Region number) {
      return number != boundRegion && number <= shape.unwritten.size();
    };
    const auto typed = [&](const Typed &value) {
      return std::ranges::all_of(value.regions, [&](Region number) {
        return number == boundRegion || ordinary(number);
      });
    };
    return (!shape.receiver || typed(*shape.receiver)) &&
           (!shape.result || typed(*shape.result)) &&
           std::ranges::all_of(shape.parameters, typed) &&
           std::ranges::all_of(shape.generic,
                               [&](Region number) {
                                 return number != staticRegion &&
                                        ordinary(number);
                               }) &&
           std::ranges::all_of(shape.declared, [&](const auto &relation) {
             return ordinary(relation.first) && ordinary(relation.second);
           });
  };
  if (!valid(target) || !valid(promised) ||
      (needs && !std::ranges::all_of(*needs, [&](const auto &relation) {
         return relation.first < target.unwritten.size() &&
                (relation.second == staticSlotPosition ||
                 relation.second < target.unwritten.size());
       }))) {
    fail("a callable without complete lifetime positions");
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
      return fail("a callable for one lifetime where each call chooses");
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
