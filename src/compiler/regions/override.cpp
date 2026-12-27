#include "override.h"

#include "../mir_verification_support.h"
#include "gti/hir.h"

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
           InferredRelations *projection = nullptr, bool hierarchy = false) {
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
      // A raw shape alone cannot attest to a binder. Only a concrete
      // implementation from the hierarchy walk may supply this evidence.
      const bool privateSlots = hierarchy && relations && &shape == &own &&
                                &own != &base &&
                                !own.privateReceiverBinders.empty();
      if (privateSlots) {
        const auto &slots = shape.receiver->regions;
        const auto &kinds = types.layout(shape.receiver->type).kinds;
        if (shape.receiver->type.kind != Kind::Reference ||
            kinds.size() != slots.size() ||
            own.privateReceiverObject.size() + 1 != slots.size())
          return false;
        std::size_t seen = 0;
        for (std::size_t i = 0; i < slots.size(); ++i) {
          if (slots[i] != boundRegion)
            continue;
          if (!i || kinds[i] == SlotKind::Value ||
              seen >= own.privateReceiverBinders.size())
            return false;
          const auto &proof = own.privateReceiverBinders[seen++];
          if (proof.input || proof.slot != i ||
              own.privateReceiverObject[i - 1] != proof.identity ||
              proof.identity == staticRegion ||
              proof.identity >= own.sourcePositions.size() ||
              own.sourcePositions[proof.identity] != boundRegion)
            return false;
        }
        if (seen != own.privateReceiverBinders.size())
          return false;
      }
      if (!typed(*shape.receiver, privateSlots) ||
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

static OverrideResult compareHierarchy(const MirProgram &program,
                                       TypeTable &types,
                                       const MirFunctionInstance &function,
                                       const DispatchContracts *contracts,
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
  auto previous = types.setReport([&](std::string reason) {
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
            result.unsupported.push_back(
                "an unavailable base during projection");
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
                    .run(inner, &query, &(*projection)[method.id], true);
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
            OverrideResult compared;
            Comparison(types, *own, *base, method.id, compared)
                .run(inner, obligations ? &*obligations : nullptr, nullptr,
                     true);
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
  types.setReport(std::move(previous));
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
  if (!types.belongsTo(program) ||
      program.findFunctionInstance(function.id) != &function ||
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

// Build the inventory independently of the lifetime layout walk. Each
// selected concrete method has a row even when its body needs nothing.
std::optional<DispatchContracts>
projectDispatchRequirements(const HirProgram &hir, const MirProgram &program,
                            TypeTable &types,
                            const DispatchContracts &verifiedBodies) {
  if (!types.belongsTo(program))
    return std::nullopt;
  using Id = HirFunctionInstanceId;
  std::map<HirClassInstanceId, const HirClassInstance *> owners;
  for (const auto &owner : hir.classInstances())
    if (!owners.emplace(owner.id, &owner).second)
      return std::nullopt;
  std::set<Id> incomplete;
  for (const auto &body : program.incompleteBodies())
    if (body.kind == MirBodyKind::Function)
      incomplete.insert(body.owner);
  const auto members = mir_detail::indexVirtualMembers(program);
  // Include passive derived classes on both sides. A class with no
  // declaration of its own can still change the implementation a call runs.
  std::set<HirClassInstanceId> relevant;
  for (const auto &[id, _] : members)
    relevant.insert(id);
  for (const auto &[id, source] : owners)
    if (!source->bases.empty() || !source->virtualDispatch.empty())
      relevant.insert(id);
  for (const auto &owner : program.classInstances()) {
    if (program.findClassInstance(owner.id) != &owner)
      return std::nullopt;
    if (!owner.virtualDispatch.empty() || !owner.bases.empty())
      relevant.insert(owner.id);
  }
  for (const auto id : relevant) {
    const auto *owner = program.findClassInstance(id);
    if (!owner || !owners.contains(id))
      return std::nullopt;
    const auto *source = owners.at(id);
    if (owner->id != id || owner->declaration != source->declaration ||
        owner->kind != source->kind || owner->type != source->type ||
        owner->abstract != source->abstract || owner->bases != source->bases ||
        owner->virtualDispatch != source->virtualDispatch)
      return std::nullopt;
    MirVerificationResult checked;
    mir_detail::verifyDispatch(program, members, *owner, checked);
    if (!checked.errors.empty())
      return std::nullopt;
    // Source inheritance has a single path to every ancestor declaration.
    // Verify that invariant even for a class with only inherited methods.
    std::set<ClassId> seen;
    std::vector<HirClassInstanceId> pending{id};
    while (!pending.empty()) {
      const auto *base = program.findClassInstance(pending.back());
      pending.pop_back();
      if (!base || !seen.insert(base->declaration).second)
        return std::nullopt;
      for (const auto &edge : base->bases) {
        const auto *parent = program.findClassInstance(edge.instance);
        if (!parent || parent->type != edge.type ||
            !owners.contains(edge.instance))
          return std::nullopt;
        pending.push_back(edge.instance);
      }
    }
  }
  std::set<Id> methods;
  for (const auto &source : hir.functionInstances()) {
    if (!source.virtualMethod && !source.overrideMethod && !source.pureVirtual)
      continue;
    const auto *method = program.findFunctionInstance(source.id);
    if (!methods.insert(source.id).second || !method ||
        method->id != source.id || !source.owner ||
        !owners.contains(*source.owner) || source.owner != method->owner ||
        source.declaration != method->declaration || !source.virtualMethod ||
        !method->virtualMethod ||
        source.overrideMethod != method->overrideMethod ||
        source.pureVirtual != method->pureVirtual ||
        source.virtualRoots != method->virtualRoots ||
        source.parameterTypes != method->parameterTypes ||
        source.returnType != method->returnType || source.staticMember ||
        method->staticMember || source.linkage != method->linkage ||
        source.overloadedOperator != method->overloadedOperator ||
        source.returnBorrowOrigin != method->returnBorrowOrigin ||
        source.returnBorrowAccess != method->returnBorrowAccess ||
        source.returnBorrowParameter != method->returnBorrowParameter ||
        source.returnBorrowParameters != method->returnBorrowParameters ||
        source.declaredStores != method->declaredStores ||
        source.receiverMutability != method->receiverMutability ||
        source.typeArguments != method->typeArguments ||
        source.valueArguments != method->valueArguments || source.bodyOmitted ||
        incomplete.contains(source.id))
      return std::nullopt;
  }
  DispatchContracts result;
  std::size_t concrete = 0;
  for (const auto &method : program.functionInstances()) {
    if (!method.virtualMethod && !method.overrideMethod && !method.pureVirtual)
      continue;
    if (!methods.contains(method.id) ||
        program.findFunctionInstance(method.id) != &method)
      return std::nullopt;
    if (method.pureVirtual)
      continue;
    ++concrete;
    const auto proof = verifiedBodies.find(method.id);
    if (proof == verifiedBodies.end() ||
        method.definitionKind != MirDefinitionKind::Source ||
        method.linkage != LanguageLinkage::Gti || method.body.blocks.empty())
      return std::nullopt;
    const auto *owner = owners.at(*method.owner);
    bool failed = false;
    auto previous = types.setReport([&](std::string) { failed = true; });
    const auto *shape = types.signature(
        {SchemeOwner::Kind::Function, method.declaration},
        MirBodyKind::Function, method.id, &owner->type, method.typeArguments,
        method.parameterTypes, &method.returnType);
    types.setReport(std::move(previous));
    if (failed || !shape)
      return std::nullopt;
    for (auto [from, to] : proof->second)
      if (from >= shape->unwritten.size() ||
          (to != staticSlotPosition && to >= shape->unwritten.size()))
        return std::nullopt;
    auto &own = result[method.id];
    own.insert(own.end(), proof->second.begin(), proof->second.end());
    if (!method.overrideMethod)
      continue;
    std::set<Id> roots, expected;
    for (const auto &row : owner->virtualDispatch)
      if (row.target == method.id)
        roots.insert(row.root);
    if (roots.empty())
      return std::nullopt;
    // Every intermediate selected through these exact roots also has
    // callers. Do not substitute a different instance of a generic root.
    std::vector<HirClassInstanceId> pending{owner->id};
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      const auto *base = owners.at(id);
      for (const auto &edge : base->bases)
        pending.push_back(edge.instance);
      for (const auto &row : base->virtualDispatch)
        if (roots.contains(row.root) && row.target != method.id)
          expected.insert(row.target);
    }
    const auto projected =
        projectOverrideRequirements(program, types, method, proof->second);
    if (!projected || projected->size() != expected.size())
      return std::nullopt;
    for (const auto &[id, needs] : *projected) {
      if (!expected.contains(id))
        return std::nullopt;
      auto &row = result[id];
      row.insert(row.end(), needs.begin(), needs.end());
    }
  }
  if (concrete != verifiedBodies.size())
    return std::nullopt;
  for (auto &[id, row] : result) {
    std::ranges::sort(row);
    row.erase(std::unique(row.begin(), row.end()), row.end());
  }
  return result;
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
