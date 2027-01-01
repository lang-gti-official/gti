#include "globals.h"
#include "../mir_invocation_queries.h"
#include "../mir_verification_queries.h"

#include "gti/hir.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace lang::regions {
std::optional<std::vector<Place>>
internGlobalPlaces(std::span<const RegionGlobalPlace> places,
                   std::uint32_t firstRoot) {
  using Kind = RegionGlobalProjection::Kind;
  std::map<std::string, std::uint32_t> roots;
  std::map<RegionGlobalProjection, std::uint64_t> selectors;
  std::map<RegionGlobalPlace, std::set<Kind>> kinds;
  try {
    for (const auto &place : places) {
      (void)projectRegionGlobalOutput(
          {RegionGlobalOutput::Kind::Result, 0, place, false, false}, {});
      roots.emplace(place.storage, 0);
      RegionGlobalPlace prefix{place.storage, {}};
      for (const auto &part : place.projections) {
        kinds[prefix].insert(part.kind);
        selectors.emplace(part, 0);
        prefix.projections.push_back(part);
      }
    }
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
  if (!roots.empty() &&
      roots.size() - 1 > std::numeric_limits<std::uint32_t>::max() - firstRoot)
    return std::nullopt;
  std::uint64_t next = firstRoot;
  for (auto &[identity, root] : roots)
    root = static_cast<std::uint32_t>(next++);
  next = 0;
  for (auto &[identity, selector] : selectors)
    selector = next++;
  std::vector<Place> result;
  result.reserve(places.size());
  for (const auto &place : places) {
    Place value{roots.at(place.storage), {}};
    RegionGlobalPlace prefix{place.storage, {}};
    for (const auto &part : place.projections) {
      if (kinds.at(prefix).size() != 1)
        break;
      value.projections.push_back({part.kind == Kind::Owner
                                       ? Projection::Kind::Owner
                                       : Projection::Kind::Part,
                                   selectors.at(part)});
      prefix.projections.push_back(part);
    }
    result.push_back(std::move(value));
  }
  return result;
}

namespace {
class Origins {
  const GeneratedBody &body;
  const Solution &solution;
  TypeTable &types;
  const HirProgram &hir;
  bool complete = true;
  // How deep the walk was at each loan that it is still following.
  std::map<LoanIndex, std::size_t> expanding;
  // The first of those that what is being followed came back to.
  std::size_t returnedTo = std::numeric_limits<std::size_t>::max();
  // Many ways can lead to one loan, as in a chain of calls that each return
  // their argument. The answer is the same for all of them, unless it stopped
  // at a loan that the walk came from.
  std::map<LoanIndex, std::vector<GlobalOrigin>> answers;

  using Origin = GlobalOrigin;
  using References = std::span<const std::pair<std::size_t, Region>>;

  // Unknown array indexes include their whole containing array. Do not append
  // a suffix after widening, which would wrongly separate its elements.
  bool append(Origin &target, const std::vector<Projection> &path,
              std::size_t begin, std::size_t end,
              std::optional<std::size_t> widenAt) {
    if (target.widened)
      return true;
    for (std::size_t i = begin; i < end; ++i) {
      if (path[i].kind == Projection::Kind::Element || widenAt == i) {
        target.widened = true;
        return true;
      }
      auto projection = types.globalProjection(path[i]);
      if (!projection) {
        complete = false;
        return false;
      }
      target.place.projections.push_back(std::move(*projection));
    }
    return true;
  }

  // The globals that a loan can lead to, each as a whole. Borrows that lead to
  // each other, as after a loop, have no longest path.
  std::vector<Origin> wholeGlobals(LoanIndex index) {
    std::vector<Origin> result;
    // Something has to come from outside of the circle.
    bool grounded = false;
    std::set<LoanIndex> seen;
    std::vector<LoanIndex> pending{index};
    const auto add = [&](Origin origin) {
      origin.place.projections.clear();
      origin.widened = true;
      result.push_back(std::move(origin));
    };
    while (!pending.empty()) {
      const LoanIndex next = pending.back();
      pending.pop_back();
      if (!seen.insert(next).second)
        continue;
      if (next >= body.problem.loans.size() ||
          next >= body.loanReferences.size() ||
          next >= body.loanWidenAt.size()) {
        complete = false;
        return {};
      }
      if (const auto canonical = body.canonicalGlobalLoans.find(next);
          canonical != body.canonicalGlobalLoans.end()) {
        grounded = true;
        add(canonical->second);
        continue;
      }
      const auto &source = body.problem.loans[next];
      const auto &references = body.loanReferences[next];
      if (references.empty()) {
        grounded = true;
        for (Origin &origin :
             place(source.place, {}, source.issued, body.loanWidenAt[next]))
          add(std::move(origin));
        continue;
      }
      const Region region = references.back().second;
      if (region >= body.problem.regions.size())
        complete = false;
      for (const Batch &batch : solution.batches)
        for (const Holding &holding : batch.holdings) {
          if (holding.region != region || source.issued < holding.range.first ||
              source.issued > holding.range.last)
            continue;
          for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
            if (!(holding.loans & (std::uint64_t{1} << bit)))
              continue;
            if (!batch.callers) {
              pending.push_back(batch.sources[bit]);
              continue;
            }
            grounded = true;
            if (const auto global = body.globalSources.find(batch.sources[bit]);
                global != body.globalSources.end())
              add(global->second.origin);
          }
        }
    }
    if (!grounded)
      complete = false;
    return result;
  }

  std::vector<Origin> loan(LoanIndex index) {
    if (index >= body.problem.loans.size() ||
        index >= body.loanReferences.size() ||
        index >= body.loanWidenAt.size()) {
      complete = false;
      return {};
    }
    if (const auto known = answers.find(index); known != answers.end())
      return known->second;
    if (const auto open = expanding.find(index); open != expanding.end()) {
      returnedTo = std::min(returnedTo, open->second);
      return wholeGlobals(index);
    }
    if (const auto canonical = body.canonicalGlobalLoans.find(index);
        canonical != body.canonicalGlobalLoans.end())
      return {canonical->second};
    const std::size_t depth = expanding.size();
    expanding.emplace(index, depth);
    const std::size_t before =
        std::exchange(returnedTo, std::numeric_limits<std::size_t>::max());
    const auto &source = body.problem.loans[index];
    std::vector<Origin> result;
    for (Origin &origin : place(source.place, body.loanReferences[index],
                                source.issued, body.loanWidenAt[index], index))
      if (std::ranges::find(result, origin) == result.end())
        result.push_back(std::move(origin));
    expanding.erase(index);
    if (returnedTo >= depth)
      answers.emplace(index, result);
    returnedTo = std::min(before, returnedTo);
    return result;
  }

  std::vector<Origin> place(const Place &source, References references,
                            Point at, std::optional<std::size_t> widenAt,
                            std::optional<LoanIndex> issuing = std::nullopt) {
    // What a raw pointer leads to is for the unsafe code to answer, as it is
    // for a local.
    const auto reached =
        source.projections.begin() +
        static_cast<std::ptrdiff_t>(
            references.empty()
                ? 0
                : std::min(references.back().first, source.projections.size()));
    if (std::any_of(reached, source.projections.end(),
                    [](const Projection &step) {
                      return step.kind == Projection::Kind::Raw;
                    }))
      return {};
    if (!references.empty()) {
      const auto [projection, region] = references.back();
      if (projection >= source.projections.size()) {
        complete = false;
        return {};
      }
      std::vector<Origin> result;
      bool found = false;
      bool self = false;
      for (const Batch &batch : solution.batches)
        for (const Holding &holding : batch.holdings) {
          if (holding.region != region || at < holding.range.first ||
              at > holding.range.last)
            continue;
          for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
            if (!(holding.loans & (std::uint64_t{1} << bit)))
              continue;
            // Invariant flow can feed a reborrow back into its own
            // source at issuance. With no projection suffix this is the
            // identity term in X = X union inputs. Require an independent
            // input, and retain every such input, including ambient ones.
            if (!batch.callers && issuing == batch.sources[bit] &&
                projection + 1 == source.projections.size()) {
              self = true;
              continue;
            }
            found = true;
            // An input's referent is the caller's obligation, not an ambient
            // global effect. A global loan that also reaches it is separate.
            if (batch.callers) {
              if (const auto global =
                      body.globalSources.find(batch.sources[bit]);
                  global != body.globalSources.end()) {
                auto origin = global->second.origin;
                if (append(origin, source.projections, projection + 1,
                           source.projections.size(), widenAt))
                  result.push_back(std::move(origin));
              }
              continue;
            }
            for (auto origin : loan(batch.sources[bit]))
              if (append(origin, source.projections, projection + 1,
                         source.projections.size(), widenAt))
                result.push_back(std::move(origin));
          }
        }
      // Without a loan and without a lifetime of the caller, what is borrowed
      // is there for `static`. No global that can change lends for that long,
      // so such a borrow does not lead to one.
      if (!found && (self || body.globalSources.contains(region) ||
                     region >= body.problem.regions.size()))
        complete = false;
      return result;
    }
    if (std::ranges::any_of(source.projections, [](const Projection &p) {
          return p.kind == Projection::Kind::SharedReference ||
                 p.kind == Projection::Kind::MutableReference;
        })) {
      complete = false;
      return {};
    }
    const auto root = body.globalRoots.find(source.root);
    if (root == body.globalRoots.end())
      return {};
    const auto &declaration = types.globalStorage(root->second, hir);
    if (!declaration || declaration->identity.empty()) {
      // Nothing changes a constant, so nobody asks which one it is. The data
      // of `embed_bytes` has no name.
      if (!declaration || declaration->mutableStorage ||
          declaration->threadLocal || declaration->foreignStorage)
        complete = false;
      return {};
    }
    Origin result{{declaration->identity, {}},
                  false,
                  !declaration->mutableStorage && !declaration->threadLocal &&
                      !declaration->foreignStorage};
    if (!append(result, source.projections, 0, source.projections.size(),
                widenAt))
      return {};
    return {std::move(result)};
  }

public:
  Origins(const GeneratedBody &body, const Solution &solution, TypeTable &types,
          const HirProgram &hir)
      : body(body), solution(solution), types(types), hir(hir) {
    for (const auto &[index, origin] : body.canonicalGlobalLoans) {
      (void)projectRegionGlobalOutput({RegionGlobalOutput::Kind::Result, 0,
                                       origin.place, false, origin.widened},
                                      {});
      if (index >= body.problem.loans.size())
        complete = false;
    }
    for (const auto &[region, source] : body.globalSources) {
      (void)projectRegionGlobalOutput({RegionGlobalOutput::Kind::Result, 0,
                                       source.origin.place, false,
                                       source.origin.widened},
                                      {});
      if (region == staticRegion || region >= body.problem.regions.size() ||
          !body.problem.regions[region].universal ||
          source.loan >= body.problem.loans.size())
        complete = false;
    }
  }

  GlobalLoanOrigins loanSources() {
    GlobalLoanOrigins result{.known = true};
    for (LoanIndex index = 0; index < body.problem.loans.size(); ++index) {
      auto origins = loan(index);
      // Validate the same persisted identities and path bounds before these
      // facts can be used to construct an augmented borrow problem.
      for (const auto &origin : origins)
        (void)projectRegionGlobalOutput({RegionGlobalOutput::Kind::Result, 0,
                                         origin.place, false, origin.widened},
                                        {});
      result.loans.push_back(std::move(origins));
    }
    return complete ? std::move(result) : GlobalLoanOrigins{};
  }

  GlobalAccessOrigins accessSources() {
    GlobalAccessOrigins result{.known = true};
    for (const GlobalObservation &access : body.globalAccesses) {
      if (access.kind == AccessKind::EndBody)
        continue;
      for (auto &origin :
           place(access.place, access.references, access.at, access.widenAt))
        result.accesses.push_back(
            {access.at, access.instruction, std::move(origin), access.kind,
             access.through,
             access.references.empty() &&
                 body.globalRoots.contains(access.place.root)});
      // Every reference load reads its stored value. A local first hop can
      // reach an ambient carrier even when the final referent is caller-owned.
      const References references = access.references;
      for (std::size_t hop = 0; hop < references.size(); ++hop) {
        const auto projection = references[hop].first;
        if (projection >= access.place.projections.size() ||
            (hop != 0 && references[hop - 1].first >= projection)) {
          complete = false;
          break;
        }
        // The common local-reference load has no ambient prefix to read.
        if (hop == 0 && projection == 0 &&
            !body.globalRoots.contains(access.place.root))
          continue;
        Place prefix = access.place;
        prefix.projections.resize(projection);
        for (auto &origin :
             place(prefix, references.first(hop), access.at, access.widenAt))
          result.accesses.push_back(
              {access.at, access.instruction, std::move(origin),
               AccessKind::Read, std::nullopt,
               hop == 0 && body.globalRoots.contains(prefix.root)});
      }
      // So does every raw pointer on the way.
      for (std::size_t i = 0; complete && i < access.place.projections.size();
           ++i) {
        if (access.place.projections[i].kind != Projection::Kind::Raw)
          continue;
        const auto hops = static_cast<std::size_t>(
            std::ranges::find_if(
                references, [&](const auto &hop) { return hop.first >= i; }) -
            references.begin());
        if (i == 0 && !body.globalRoots.contains(access.place.root))
          continue;
        Place prefix = access.place;
        prefix.projections.resize(i);
        for (auto &origin :
             place(prefix, references.first(hops), access.at, access.widenAt))
          result.accesses.push_back(
              {access.at, access.instruction, std::move(origin),
               AccessKind::Read, std::nullopt,
               hops == 0 && body.globalRoots.contains(prefix.root)});
      }
    }
    for (const auto &access : result.accesses)
      (void)projectRegionGlobalOutput({RegionGlobalOutput::Kind::Result, 0,
                                       access.origin.place, false,
                                       access.origin.widened},
                                      {});
    return complete ? std::move(result) : GlobalAccessOrigins{};
  }

  RegionGlobalEffects run() {
    RegionGlobalEffects result{.known = true};
    const auto observed = accessSources();
    if (!observed.known)
      return {};
    for (const auto &access : observed.accesses) {
      auto &dest = access.kind == AccessKind::Read ? result.accesses.reads
                                                   : result.accesses.writes;
      dest.push_back(access.origin.place);
    }
    // A global that never changes can be handed out without telling anybody.
    // One that changes cannot be handed out at all. The end of the body then
    // refuses it, if the body has an end.
    const bool refused =
        std::ranges::any_of(solution.conflicts, [&](const Conflict &conflict) {
          return body.problem.accesses[conflict.access].kind ==
                     AccessKind::EndBody &&
                 body.globalRoots.contains(
                     body.problem.loans[conflict.loan].place.root);
        });
    // Others need a call-site acquisition contract. Until that
    // mapping is emitted, the row is incomplete rather than claiming that a
    // lifetime-only signature proves the returned reference.
    for (const Batch &batch : solution.batches) {
      if (batch.callers && body.globalSources.empty())
        continue;
      for (const Holding &holding : batch.holdings) {
        // Result lifetimes have private universal copies that are absent
        // from positionOf. Receiver/constructor lifetimes can be unnamed too.
        // Any global origin reaching the caller needs an acquisition contract.
        if (holding.region >= body.problem.regions.size() ||
            !body.problem.regions[holding.region].universal ||
            body.globalSources.contains(holding.region))
          continue;
        for (std::size_t bit = 0; bit < batch.sources.size(); ++bit) {
          if (!(holding.loans & (std::uint64_t{1} << bit)))
            continue;
          if (batch.callers) {
            if (body.globalSources.contains(batch.sources[bit]))
              complete = false;
          } else if (!refused && !std::ranges::all_of(loan(batch.sources[bit]),
                                                      &Origin::constant)) {
            complete = false;
          }
        }
      }
    }
    if (!complete)
      return {};
    return canonicalRegionGlobalEffects(result);
  }
};
} // namespace

GlobalLoanOrigins bodyGlobalLoanOrigins(const GeneratedBody &body,
                                        const Solution &solution,
                                        TypeTable &types,
                                        const HirProgram &hir) {
  try {
    return Origins(body, solution, types, hir).loanSources();
  } catch (const std::invalid_argument &) {
    return {};
  }
}

GlobalAccessOrigins bodyGlobalAccessOrigins(const GeneratedBody &body,
                                            const Solution &solution,
                                            TypeTable &types,
                                            const HirProgram &hir) {
  try {
    return Origins(body, solution, types, hir).accessSources();
  } catch (const std::invalid_argument &) {
    return {};
  }
}

RegionGlobalEffects bodyGlobalEffects(const GeneratedBody &body,
                                      const Solution &solution,
                                      TypeTable &types, const HirProgram &hir) {
  try {
    return Origins(body, solution, types, hir).run();
  } catch (const std::invalid_argument &) {
    // A source program beyond the representable fact bounds is not a proof.
    return {};
  }
}

std::optional<RegionGlobalEffects> bodyGlobalCallbackObligations(
    const GeneratedBody &body, const Solution &solution,
    const std::map<MirInstructionId, RegionGlobalEffects> &calls,
    TypeTable &types, const HirProgram &hir, const MirBody &mirBody,
    const MirProgram &mirProgram, const GlobalEffectsTable &calleeEffects,
    const std::map<MirInstructionId, std::string> &stableSites,
    const ClosedCalls *closedCalls) {
  // Includes construction, cleanup and reached TLS/runtime boundaries from
  // the owning MIR invocation query. Unknown boundaries remain refusal.
  // Exact comparison rejects omitted, extra and altered invocation rows.
  std::set<MirInstructionId> instructionIds;
  for (const auto &block : mirBody.blocks)
    for (const auto &instruction : block.instructions)
      if (!instruction.tombstone &&
          !instructionIds.insert(instruction.id).second)
        return std::nullopt;
  const auto replayed = bodyGlobalCallEffects(mirBody, hir, mirProgram,
                                              calleeEffects, closedCalls);
  if (replayed != calls)
    return std::nullopt;
  // This contribution is intentionally narrower than body acceptance.
  if (verifySolution(body.problem, solution) || !solution.conflicts.empty() ||
      !solution.missing.empty() ||
      body.loans.size() != body.problem.loans.size() ||
      body.loanReferences.size() != body.problem.loans.size() ||
      body.loanWidenAt.size() != body.problem.loans.size())
    return std::nullopt;
  for (const auto &[unsupported, count] : body.unsupported)
    if (unsupported != "a borrow of a mutable global")
      return std::nullopt;
  std::set<std::string> identities;
  for (const auto &[instruction, site] : stableSites)
    if (site.empty() || !identities.insert(site).second)
      return std::nullopt;
  const auto siteFor = [&](MirInstructionId id) -> const std::string * {
    const auto it = stableSites.find(id);
    return it == stableSites.end() ? nullptr : &it->second;
  };
  struct Boundary {
    MirInstructionId instruction;
    Point at;
    RegionGlobalObligation::Family family;
  };
  RegionGlobalEffects result{.known = true};
  std::vector<Boundary> boundaries;
  for (const auto &[instruction, effects] : calls) {
    if (!effects.known || !effects.outputs.empty())
      return std::nullopt;
    result.obligations.insert(result.obligations.end(),
                              effects.obligations.begin(),
                              effects.obligations.end());
    result.invokesNativeCallbacks |= effects.invokesNativeCallbacks;
    result.invokesFunctionPointers |= effects.invokesFunctionPointers;
    if (!effects.invokesNativeCallbacks && !effects.invokesFunctionPointers)
      continue;
    const auto invocation = body.instructionPoints.find(instruction);
    const auto preparation = body.invocationPreparationPoints.find(instruction);
    if (!siteFor(instruction) || invocation == body.instructionPoints.end() ||
        preparation == body.invocationPreparationPoints.end() ||
        preparation->second >= invocation->second ||
        invocation->second - preparation->second != 1 ||
        invocation->second >= body.problem.pointCount)
      return std::nullopt;
    if (effects.invokesNativeCallbacks)
      boundaries.push_back({instruction, invocation->second,
                            RegionGlobalObligation::Family::NativeCallbacks});
    if (effects.invokesFunctionPointers)
      boundaries.push_back({instruction, invocation->second,
                            RegionGlobalObligation::Family::FunctionPointers});
  }
  const auto origins = bodyGlobalLoanOrigins(body, solution, types, hir);
  if (!origins.known || origins.loans.size() != body.problem.loans.size())
    return std::nullopt;
  std::vector<RegionGlobalPlace> places;
  std::vector<LoanIndex> sources;
  for (LoanIndex i = 0; i < origins.loans.size(); ++i)
    for (const auto &origin : origins.loans[i]) {
      places.push_back(origin.place);
      sources.push_back(i);
    }
  std::uint32_t highest = 0;
  for (const auto &loan : body.problem.loans)
    highest = std::max(highest, loan.place.root);
  for (const auto &access : body.problem.accesses)
    highest = std::max(highest, access.place.root);
  for (const auto &[root, symbol] : body.globalRoots)
    highest = std::max(highest, root);
  for (const auto &access : body.globalAccesses)
    highest = std::max(highest, access.place.root);
  if (highest == std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;
  const auto canonical = internGlobalPlaces(places, highest + 1);
  if (!canonical)
    return std::nullopt;
  Problem probe = body.problem;
  const auto loanStart = probe.loans.size();
  const auto accessStart = probe.accesses.size();
  if (sources.size() > std::numeric_limits<LoanIndex>::max() - loanStart)
    return std::nullopt;
  std::set<std::uint32_t> roots;
  for (std::size_t i = 0; i < sources.size(); ++i) {
    auto loan = body.problem.loans[sources[i]];
    loan.place = (*canonical)[i];
    loan.observe = true;
    const auto clone = static_cast<LoanIndex>(probe.loans.size());
    probe.loans.push_back(std::move(loan));
    roots.insert((*canonical)[i].root);
    for (const auto &[retired, at] : body.problem.retired)
      if (retired == sources[i])
        probe.retired.emplace_back(clone, at);
  }
  // Root-wide writes discover live shared and exclusive loans alike. The
  // emitted condition retains the original precise place and exclusivity.
  std::vector<Boundary> probes;
  for (const auto &boundary : boundaries)
    for (const auto root : roots) {
      if (probe.accesses.size() == std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
      probe.accesses.push_back(
          {boundary.at, {root, {}}, AccessKind::Write, {}});
      probes.push_back(boundary);
    }
  const auto checked = solve(probe);
  // Observing ambient origins cannot change ordinary variable liveness.
  if (verifySolution(probe, checked) || checked.used != solution.used ||
      checked.dropped != solution.dropped ||
      checked.present != solution.present || !checked.missing.empty())
    return std::nullopt;
  for (const auto &conflict : checked.conflicts) {
    if (conflict.loan < loanStart || conflict.access < accessStart)
      continue;
    const auto index = conflict.loan - loanStart;
    const auto &boundary = probes.at(conflict.access - accessStart);
    const auto source = sources.at(index);
    const auto *borrowSite = siteFor(body.loans[source]);
    if (!borrowSite)
      return std::nullopt;
    result.obligations.push_back({boundary.family, places.at(index),
                                  body.problem.loans[source].exclusive,
                                  *borrowSite, *siteFor(boundary.instruction)});
  }
  try {
    return canonicalRegionGlobalEffects(result);
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}

bool constrainGlobalBody(
    GeneratedBody &body, const Solution &solution,
    const std::map<MirInstructionId, RegionGlobalEffects> &calls,
    TypeTable &types, const HirProgram &hir) {
  if (verifySolution(body.problem, solution) ||
      body.loans.size() != body.problem.loans.size() ||
      body.accesses.size() != body.problem.accesses.size() ||
      body.flows.size() != body.problem.flows.size() ||
      !body.globalSources.empty() || !body.canonicalGlobalLoans.empty())
    return false; // Rebuild all derived identities from a fresh generated body.
  const auto loans = bodyGlobalLoanOrigins(body, solution, types, hir);
  const auto accesses = bodyGlobalAccessOrigins(body, solution, types, hir);
  if (!loans.known || !accesses.known)
    return false;
  struct Borrow {
    LoanIndex index;
    std::size_t place;
    GlobalOrigin origin;
    RegionStorageDeclaration declaration;
  };
  struct AddedAccess {
    Point at;
    std::size_t place;
    AccessKind kind;
    std::optional<LoanIndex> through;
    MirInstructionId instruction;
    std::string_view what;
  };
  std::vector<RegionGlobalPlace> places;
  std::vector<Borrow> borrows;
  std::vector<AddedAccess> added;
  const auto addPlace = [&](const RegionGlobalPlace &place) {
    places.push_back(place);
    return places.size() - 1;
  };
  for (LoanIndex i = 0; i < body.problem.loans.size(); ++i) {
    const auto &loan = body.problem.loans[i];
    const auto root = body.globalRoots.find(loan.place.root);
    if (root == body.globalRoots.end() || !body.loanReferences[i].empty())
      continue;
    const auto &declaration = types.globalStorage(root->second, hir);
    if (!declaration || loans.loans[i].size() != 1)
      return false;
    const auto &origin = loans.loans[i].front();
    borrows.push_back({i, addPlace(origin.place), origin, *declaration});
  }
  for (const auto &access : accesses.accesses)
    if (access.direct) {
      if (access.through && *access.through >= body.problem.loans.size())
        return false;
      added.push_back({access.at, addPlace(access.origin.place), access.kind,
                       access.through, access.instruction,
                       "an access to global storage"});
    }
  for (const auto &[instruction, effects] : calls) {
    const auto point = body.instructionPoints.find(instruction);
    if (point == body.instructionPoints.end() || !effects.known ||
        !effects.outputs.empty() || !effects.obligations.empty())
      return false;
    // Another compilation can have given out any function for such a call.
    const bool any =
        effects.invokesNativeCallbacks || effects.invokesFunctionPointers;
    const auto add = [&](const RegionGlobalPlace &place, AccessKind kind) {
      added.push_back({point->second, addPlace(place), kind, std::nullopt,
                       instruction,
                       "a called body's access to global storage"});
    };
    for (const auto &place : effects.accesses.reads)
      add(place, AccessKind::Read);
    for (const auto &place : effects.accesses.writes)
      add(place, AccessKind::Write);
    for (const auto &borrow : borrows) {
      // Only its own initializer writes an immutable global.
      if (!borrow.declaration.mutableStorage &&
          !borrow.declaration.foreignStorage)
        continue;
      const bool foreign = borrow.declaration.foreignStorage;
      const RegionGlobalPlace root{borrow.origin.place.storage, {}};
      const bool certain = !effects.accesses.chosenElsewhere;
      if ((certain && effects.accesses.readsAll) ||
          (foreign && effects.accesses.readsForeign))
        add(root, AccessKind::Read);
      if ((certain && effects.accesses.writesAll) ||
          (foreign && effects.accesses.writesForeign))
        add(root, AccessKind::Write);
      if (any || effects.accesses.chosenElsewhere)
        added.push_back({point->second, addPlace(root), AccessKind::Write,
                         std::nullopt, instruction, codeChosenElsewhere});
    }
  }
  for (const Point at : body.suspensions)
    for (const auto &borrow : borrows)
      if (borrow.declaration.mutableStorage ||
          borrow.declaration.foreignStorage)
        added.push_back({at, addPlace({borrow.origin.place.storage, {}}),
                         AccessKind::Write, std::nullopt,
                         body.loans[borrow.index],
                         "what runs during a suspension"});
  std::uint32_t lastRoot = 0;
  for (const auto &loan : body.problem.loans)
    lastRoot = std::max(lastRoot, loan.place.root);
  for (const auto &access : body.problem.accesses)
    lastRoot = std::max(lastRoot, access.place.root);
  for (const auto &[root, symbol] : body.globalRoots)
    lastRoot = std::max(lastRoot, root);
  for (const auto &access : body.globalAccesses)
    lastRoot = std::max(lastRoot, access.place.root);
  if (lastRoot == std::numeric_limits<std::uint32_t>::max())
    return false;
  const auto interned = internGlobalPlaces(places, lastRoot + 1);
  if (!interned ||
      body.problem.regions.size() > std::numeric_limits<Region>::max() ||
      borrows.size() >
          std::numeric_limits<Region>::max() - body.problem.regions.size())
    return false;
  // Nothing mutates the body before all provenance and invocation facts pass.
  for (const auto &borrow : borrows) {
    auto &loan = body.problem.loans[borrow.index];
    loan.place = (*interned)[borrow.place];
    body.canonicalGlobalLoans.emplace(borrow.index, borrow.origin);
    if (borrow.declaration.mutableStorage || borrow.declaration.threadLocal ||
        borrow.declaration.foreignStorage) {
      const Region source = static_cast<Region>(body.problem.regions.size());
      body.problem.regions.push_back({.universal = true, .observe = true});
      body.globalSources.emplace(
          source, AmbientGlobalSource{borrow.origin, borrow.index});
      body.problem.flows.push_back({loan.issued, source, loan.region});
      body.flows.push_back(
          {body.loans[borrow.index], "a global borrow's source"});
    }
  }
  for (const auto &access : added) {
    body.problem.accesses.push_back(
        {access.at, (*interned)[access.place], access.kind, access.through});
    body.accesses.push_back({access.instruction, access.what});
  }
  return true;
}

namespace {
bool emptyGlobalBody(const HirProgram &hir, const MirProgram &program,
                     MirBodyAddress address, const MirBody &body) {
  if (std::ranges::find(program.incompleteBodies(), address) !=
          program.incompleteBodies().end() ||
      body.instructionCount() != 0 ||
      std::ranges::any_of(body.blocks, [](const auto &block) {
        return block.terminator.value.has_value();
      }))
    return false;
  const auto defined = [](const auto *instance, const auto *source) {
    return instance && instance->definitionKind == MirDefinitionKind::Source &&
           source && !source->bodyOmitted;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return defined(program.findFunctionInstance(address.owner),
                   hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor: {
    const auto *constructor = program.findConstructorInstance(address.owner);
    return defined(constructor, hir.findConstructorInstance(address.owner)) &&
           std::ranges::none_of(constructor->initializers, needsInstruction);
  }
  case MirBodyKind::Destructor:
    return defined(program.findDestructorInstance(address.owner),
                   hir.findDestructorInstance(address.owner));
  case MirBodyKind::HostedStartup:
    return false;
  default:
    return true;
  }
}

} // namespace

void mergeAccesses(RegionGlobalAccesses &into,
                   const RegionGlobalAccesses &from) {
  const auto certain = [](const RegionGlobalAccesses &one) {
    return (one.readsAll || one.writesAll) && !one.chosenElsewhere;
  };
  into.chosenElsewhere = !certain(into) && !certain(from) &&
                         (into.chosenElsewhere || from.chosenElsewhere);
  into.readsAll |= from.readsAll;
  into.writesAll |= from.writesAll;
  into.readsForeign |= from.readsForeign;
  into.writesForeign |= from.writesForeign;
  into.reads.insert(into.reads.end(), from.reads.begin(), from.reads.end());
  into.writes.insert(into.writes.end(), from.writes.begin(), from.writes.end());
}

namespace {
bool foreignDeclaration(const MirFunctionInstance &target,
                        const HirProgram &hir) {
  const auto *instance = hir.findFunctionInstance(target.id);
  return instance && instance->id == target.id &&
         instance->declaration == target.declaration &&
         instance->linkage == LanguageLinkage::C && !instance->bodyOmitted &&
         instance->source && !instance->source->body() &&
         !instance->source->runtimeBinding() &&
         instance->returnType == target.returnType &&
         instance->parameterTypes == target.parameterTypes;
}

// Whether a value of the type can hold a function that C can call. Yes if the
// program does not say what the type holds.
bool holdsNativeFunction(const SemanticType &type, const MirProgram &program,
                         std::set<HirClassInstanceId> &seen) {
  if (type.kind == SemanticType::NativeFunction)
    return true;
  if (type.kind == SemanticType::Class) {
    const auto found = program.findClassByType(type);
    if (found == program.classInstances().end())
      return true;
    if (!seen.insert(found->id).second)
      return false;
    return std::ranges::any_of(found->declaredFields, [&](const auto &field) {
      return holdsNativeFunction(field.type, program, seen);
    });
  }
  return std::ranges::any_of(type.arguments, [&](const auto &part) {
    return holdsNativeFunction(part, program, seen);
  });
}

bool isFunctionPointer(const SemanticType &type, const MirProgram &program) {
  const auto found = program.findClassByType(type);
  return found != program.classInstances().end() &&
         found->compilerCapability ==
             CompilerCapabilityTypeKind::FunctionPointer;
}

// Whether a value of the type can hold a function pointer, whatever is around
// it. Yes if the program does not say what the type holds.
bool holdsFunctionPointer(const SemanticType &type, const MirProgram &program,
                          std::vector<SemanticType> &seen) {
  const auto inside = [&](const SemanticType &part) {
    return holdsFunctionPointer(part, program, seen);
  };
  if (type.kind != SemanticType::Class && type.kind != SemanticType::Enum)
    return std::ranges::any_of(type.arguments, inside);
  if (std::ranges::find(seen, type) != seen.end())
    return false;
  seen.push_back(type);
  if (isFunctionPointer(type, program) ||
      std::ranges::any_of(type.arguments, inside))
    return true;
  if (type.kind == SemanticType::Enum) {
    const auto found =
        std::ranges::find(program.payloadEnums(), type, &MirPayloadEnum::type);
    if (found == program.payloadEnums().end())
      return program.findIntegralEnum(type) == nullptr;
    return std::ranges::any_of(found->variants, [&](const auto &variant) {
      return std::ranges::any_of(variant.payloadTypes, inside);
    });
  }
  const auto found = program.findClassByType(type);
  if (found == program.classInstances().end())
    return true;
  return std::ranges::any_of(
             found->declaredFields,
             [&](const auto &field) { return inside(field.type); }) ||
         std::ranges::any_of(found->bases, [&](const HirBaseInstance &base) {
           const auto *one = program.findClassInstance(base.instance);
           return !one || inside(one->type);
         });
}

// Whether a call gives back a function pointer that it was not given. Only the
// conversion of a function or a closure may, because it names what it points
// to.
bool pointerFromNowhere(const MirInstruction &call, const MirProgram &program) {
  const std::function<bool(const SemanticType &)> holds =
      [&](const SemanticType &type) {
        return isFunctionPointer(type, program) ||
               std::ranges::any_of(type.arguments, holds);
      };
  if (call.kind != MirInstructionKind::Call ||
      call.intrinsic == IntrinsicKind::FunctionPointerFromItem)
    return false;
  const auto *callee = call.functionTarget
                           ? program.findFunctionInstance(*call.functionTarget)
                           : nullptr;
  // The body of a function in the program is searched by itself.
  if (callee && callee->definitionKind == MirDefinitionKind::Source)
    return false;
  if (call.lambdaTarget)
    return false;
  // A function without a body can have kept another one than it was given. The
  // overrides of a virtual method have one.
  if (callee && call.intrinsic == IntrinsicKind::None &&
      !callee->virtualMethod) {
    std::vector<SemanticType> seen;
    return holdsFunctionPointer(call.info.type, program, seen);
  }
  return isFunctionPointer(call.info.type, program) &&
         !(call.receiver && holds(call.receiver->type)) &&
         std::ranges::none_of(call.operands, [&](const auto &operand) {
           return holds(operand.type);
         });
}

// Whether a call of a C function can call back into the program. Every C
// function runs what this call gives it. One of the program's own can also run
// what an earlier call gave. The `unsafe` around a call answers for that, as it
// does around every such call in Rust; one that needs none is safe code. The
// functions behind the standard library keep none.
bool callsBack(const MirFunctionInstance &target, bool unsafe,
               const HirProgram &hir, const MirProgram &program) {
  std::set<HirClassInstanceId> seen;
  const auto *instance = hir.findFunctionInstance(target.id);
  if (!instance || instance->declaration != target.declaration ||
      std::ranges::any_of(target.parameterTypes, [&](const auto &type) {
        return holdsNativeFunction(type, program, seen);
      }))
    return true;
  if (unsafe)
    return false;
  const auto &units = hir.analysisSeal().sourceGraph.units;
  const auto unit = std::ranges::find_if(
      units, [&](const auto &one) { return one.id == instance->sourceUnit; });
  return unit == units.end() || unit->role == SourceUnitRole::Application;
}

// A base whose generated default constructor has nothing to do has none that
// the MIR could name.
bool constructsPlainBase(const MirInstruction &instruction,
                         const MirProgram &program) {
  if (instruction.kind != MirInstructionKind::InitializeBase ||
      instruction.constructorTarget || !instruction.operands.empty())
    return false;
  const auto base = program.findClassByType(instruction.info.type);
  return base != program.classInstances().end() &&
         base->defaultConstructor == SpecialMemberStatus::Generated &&
         !base->generatedDefaultRequiresSchedule;
}

// A copy or move that the compiler generates runs no code: neither constructor
// can have a body.
bool copiesWithoutCode(const MirInstruction &instruction,
                       const MirProgram &program) {
  if (instruction.kind != MirInstructionKind::Construct ||
      instruction.constructorTarget || instruction.operands.size() != 1 ||
      instruction.constructorKind == ConstructorKind::Ordinary)
    return false;
  const auto type = program.findClassByType(instruction.info.type);
  return type != program.classInstances().end() &&
         (instruction.constructorKind == ConstructorKind::Copy
              ? type->copyConstructor
              : type->moveConstructor) == SpecialMemberStatus::Generated;
}

// Whether only the interface of the library that compiled this function is
// here.
bool compiledImport(const MirFunctionInstance &callee, const HirProgram &hir) {
  const auto *instance = hir.findFunctionInstance(callee.id);
  if (!instance || instance->declaration != callee.declaration ||
      callee.definitionKind != MirDefinitionKind::Declaration ||
      callee.linkage != LanguageLinkage::Gti || instance->bodyOmitted)
    return false;
  const auto &units = hir.analysisSeal().sourceGraph.units;
  const auto unit = std::ranges::find(units, instance->sourceUnit,
                                      &SemanticSourceUnitSeal::id);
  return unit != units.end() && unit->compiledScalarInterface;
}

// Whether nothing in the function's types can hold a borrow.
bool plainSignature(const MirFunctionInstance &callee) {
  const auto plain = [](const SemanticType &type) {
    const bool reference = type.kind == SemanticType::Kind::Reference;
    return isPassiveScalarValueType(
        reference && !type.arguments.empty() ? type.arguments.front() : type);
  };
  return !callee.owner &&
         (callee.returnType.kind == SemanticType::Kind::Void ||
          isPassiveScalarValueType(callee.returnType)) &&
         std::ranges::all_of(callee.parameterTypes, plain);
}

void mergeInvokedEffects(RegionGlobalEffects &into,
                         const RegionGlobalEffects &from) {
  if (!into.known || !from.known || !from.outputs.empty()) {
    into = {};
    return;
  }
  mergeAccesses(into.accesses, from.accesses);
  into.invokesNativeCallbacks |= from.invokesNativeCallbacks;
  into.invokesFunctionPointers |= from.invokesFunctionPointers;
  into.obligations.insert(into.obligations.end(), from.obligations.begin(),
                          from.obligations.end());
}

} // namespace

bool ClosedCalls::stopsAt(const MirFunctionInstance &callee) const {
  if (!staged || (callee.definitionKind == MirDefinitionKind::Source &&
                  !callee.body.blocks.empty()))
    return false;
  const RegionRelations *const row =
      program.regionRelations({MirBodyKind::Function, callee.id});
  return row && row->determined;
}

bool ClosedCalls::stopsAt(const MirConstructorInstance &callee) const {
  if (!staged || callee.definitionKind == MirDefinitionKind::Source)
    return false;
  const RegionRelations *const row =
      program.regionRelations({MirBodyKind::Constructor, callee.id});
  return row && row->determined;
}

ClosedCalls::ClosedCalls(const HirProgram &hir, const MirProgram &program,
                         bool staged, bool part)
    : program(program), staged(staged) {
  const auto omitted = [](const auto &instances) {
    return std::ranges::any_of(instances,
                               [](const auto &one) { return one.bodyOmitted; });
  };
  const auto &assumed = program.assumedPointerTargets();
  complete = !part && program.hostedStartupPlan().has_value() &&
             program.incompleteBodies().empty() && assumed.empty() &&
             assumed.recorded.empty() && !omitted(hir.functionInstances()) &&
             !omitted(hir.constructorInstances()) &&
             !omitted(hir.destructorInstances());
  if (!complete)
    return;
  std::set<CalleeKey> callable;
  for (const auto &adapter : program.nativeCallbackAdapters())
    callable.emplace(MirBodyKind::Function, adapter.target);
  for (const auto &function : program.functionInstances()) {
    if (function.linkage == LanguageLinkage::C &&
        function.definitionKind == MirDefinitionKind::Source)
      callable.emplace(MirBodyKind::Function, function.id);
    if (function.definitionKind != MirDefinitionKind::Source)
      continue;
    std::set<FunctionId> roots(function.virtualRoots.begin(),
                               function.virtualRoots.end());
    roots.insert(function.declaration);
    for (const FunctionId root : roots)
      byRoot[root].emplace_back(MirBodyKind::Function, function.id);
  }
  native.assign(callable.begin(), callable.end());
  for (const HirFunctionInstance &one : hir.functionInstances()) {
    const auto index = one.source ? one.source->destroysOnlyParameter()
                                  : std::optional<std::size_t>{};
    const auto *function = program.findFunctionInstance(one.id);
    if (index && *index < one.typeArguments.size() && function &&
        function->declaration == one.declaration)
      destroyers.emplace(&function->body, SemanticType::uniqueOwnerOf(
                                              one.typeArguments[*index]));
  }
  for (const auto address : enumerateMirBodyAddresses(program))
    if (const MirBody *body = findMirBody(program, address))
      for (const MirBlock &block : body->blocks)
        for (const MirInstruction &one : block.instructions) {
          if (one.tombstone)
            continue;
          if (pointerFromNowhere(one, program)) {
            complete = false;
            return;
          }
          std::optional<CalleeKey> callee;
          if (one.functionPointerFunctionTarget)
            callee.emplace(MirBodyKind::Function,
                           *one.functionPointerFunctionTarget);
          if (one.functionPointerLambdaTarget)
            callee.emplace(MirBodyKind::Lambda,
                           *one.functionPointerLambdaTarget);
          if (callee &&
              std::ranges::find(addressed, std::pair{one.info.type, *callee}) ==
                  addressed.end())
            addressed.emplace_back(one.info.type, *callee);
        }
  for (const auto &type : program.classInstances()) {
    std::set<HirClassInstanceId> seen;
    std::vector<HirClassInstanceId> pending{type.id};
    while (!pending.empty()) {
      const HirClassInstanceId id = pending.back();
      pending.pop_back();
      if (!seen.insert(id).second)
        continue;
      derived[id].push_back(type.id);
      if (const auto *each = program.findClassInstance(id))
        for (const auto *bases : {&each->bases, &each->structuralBases})
          for (const HirBaseInstance &base : *bases)
            pending.push_back(base.instance);
    }
  }
}

std::vector<CalleeKey>
ClosedCalls::pointees(const MirBody &body, const SemanticType &pointer) const {
  if (const auto known = destroyers.find(&body); known != destroyers.end())
    if (const auto recipe = mirUniqueCleanupType(program, known->second))
      if (auto run = destructors(*recipe))
        return *run;
  const SemanticType &own =
      pointer.kind == SemanticType::Reference && pointer.arguments.size() == 1
          ? pointer.arguments.front()
          : pointer;
  std::vector<CalleeKey> result;
  for (const auto &[type, callee] : addressed)
    if (type == own)
      result.push_back(callee);
  // A type that nobody made is a surprise, so any of them can be behind it.
  if (result.empty())
    for (const auto &[type, callee] : addressed)
      result.push_back(callee);
  return result;
}

ClosedCalls::Cleanup ClosedCalls::cleanupOf(const MirDropType &type) {
  Cleanup result{.known = true};
  for (const auto destructor : mirDropDestructorTargets(type))
    result.runs.emplace_back(MirBodyKind::Destructor, destructor);
  const auto collect = [&](const auto &self, const MirDropType &step) -> void {
    if (step.polymorphicCleanup && step.uniquePointeeClass)
      result.open.push_back(*step.uniquePointeeClass);
    else if (step.polymorphicCleanup)
      result.known = false;
    for (const MirDropType &part : step.aggregate)
      self(self, part);
  };
  collect(collect, type);
  return result;
}

std::optional<std::vector<CalleeKey>>
ClosedCalls::destructors(const MirDropType &type) const {
  if (!complete)
    return std::nullopt;
  std::set<CalleeKey> found;
  std::set<HirClassInstanceId> seen;
  std::vector<HirClassInstanceId> pending;
  const auto add = [&](const Cleanup &cleanup) {
    found.insert(cleanup.runs.begin(), cleanup.runs.end());
    for (const HirClassInstanceId base : cleanup.open)
      if (const auto known = derived.find(base); known != derived.end())
        for (const HirClassInstanceId one : known->second)
          if (seen.insert(one).second)
            pending.push_back(one);
    return cleanup.known;
  };
  if (!add(cleanupOf(type)))
    return std::nullopt;
  while (!pending.empty()) {
    const HirClassInstanceId id = pending.back();
    pending.pop_back();
    const auto [entry, added] = cleanups.try_emplace(id);
    if (added) {
      const auto *instance = program.findClassInstance(id);
      if (instance && !instance->requiresActiveCleanup)
        entry->second.known = true;
      else if (instance)
        if (const auto recipe = mirUniqueCleanupType(program, instance->type))
          entry->second = cleanupOf(*recipe);
    }
    if (!add(entry->second))
      return std::nullopt;
  }
  return std::vector<CalleeKey>{found.begin(), found.end()};
}

std::vector<CalleeKey>
ClosedCalls::overrides(const MirFunctionInstance &method) const {
  std::set<CalleeKey> found;
  std::vector<FunctionId> roots = method.virtualRoots;
  roots.push_back(method.declaration);
  for (const FunctionId root : roots)
    if (const auto known = byRoot.find(root); known != byRoot.end())
      found.insert(known->second.begin(), known->second.end());
  return {found.begin(), found.end()};
}

std::vector<GlobalInvocation> bodyGlobalInvocations(
    const MirBody &body, const HirProgram &hir, const MirProgram &program,
    mir_detail::MirInvocationQueries &queries, const ClosedCalls *calls) {
  const bool closed = calls && calls->closed();
  std::vector<GlobalInvocation> result;
  for (const MirBlock &block : body.blocks) {
    if (!block.reachable && block.id != body.entry)
      continue;
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      GlobalInvocation node{.instruction = instruction.id};
      const auto all = [&] {
        node.direct.accesses.readsAll = node.direct.accesses.writesAll = true;
        node.direct.accesses.chosenElsewhere = false;
      };
      // Code that a part of the program chooses which is not here.
      const auto chosenElsewhere = [&] {
        RegionGlobalAccesses any{.readsAll = true, .writesAll = true};
        any.chosenElsewhere = !closed;
        mergeAccesses(node.direct.accesses, any);
      };
      const auto destroy = [&](const MirDropType &type) {
        if (!mirDropHasPolymorphicCleanup(type))
          return;
        const auto run = closed ? calls->destructors(type) : std::nullopt;
        if (run)
          node.invokes.insert(node.invokes.end(), run->begin(), run->end());
        else
          chosenElsewhere();
      };
      // Conversions are not calls. The owning MIR invocation query knows
      // construction, reached TLS initializers and exact cleanup schedules.
      const auto targets = queries.targets(body, instruction);
      for (const auto target : targets.addresses)
        node.invokes.emplace_back(target.kind, target.owner);
      bool boundary = targets.boundary;
      switch (instruction.kind) {
      case MirInstructionKind::Call: {
        const auto *callee =
            instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        const bool foreign =
            instruction.nativeCalleeType || instruction.nativeCallbackAdapter ||
            (callee && callee->linkage == LanguageLinkage::C &&
             callee->definitionKind == MirDefinitionKind::Declaration);
        // Only a complete program shows what such a call can run. That it runs
        // nothing of the program is said by the function's own declaration.
        const bool callback =
            foreign && (!callee || instruction.nativeCallbackAdapter ||
                        callsBack(*callee,
                                  instruction.vouchedForeignCall ||
                                      instruction.unsafeOperation !=
                                          UnsafeOperationKind::None,
                                  hir, program));
        node.callsBackUnlessVouched = callback && callee &&
                                      !instruction.nativeCallbackAdapter &&
                                      !callsBack(*callee, true, hir, program);
        if (callee && calls && instruction.intrinsic == IntrinsicKind::None &&
            instruction.dispatch == CallDispatch::Static &&
            calls->stopsAt(*callee)) {
          // Nothing of the program runs after the call.
          boundary = false;
          node.invokes.clear();
        } else if (callee && compiledImport(*callee, hir) &&
                   (program.importedWithoutAmbientStorage(callee->id) ||
                    plainSignature(*callee))) {
          // The library proved that the function reaches no global, or it can
          // touch each of them and give out none.
          if (!program.importedWithoutAmbientStorage(callee->id))
            all();
          boundary = false;
          node.invokes.clear();
        } else if (closed && instruction.dispatch != CallDispatch::Static &&
                   callee) {
          // Exactly one method if the object is known.
          if (targets.boundary)
            node.invokes = calls->overrides(*callee);
          boundary = false;
        } else if (closed && instruction.intrinsic ==
                                 IntrinsicKind::FunctionPointerInvoke) {
          // Without any function to call, only a null pointer can be called.
          node.invokes =
              calls->pointees(body, instruction.operands.empty()
                                        ? SemanticType{}
                                        : instruction.operands[0].type);
          boundary = false;
        } else if (foreign && (closed || !callback)) {
          // C code reaches its own storage and what it was given to call. The
          // declaration answers for what a result of it borrows.
          boundary = false;
          node.invokes.clear();
          if (callback)
            node.invokes = calls->fromC();
          node.direct.accesses.readsForeign = true;
          node.direct.accesses.writesForeign = true;
        } else if (instruction.dispatch != CallDispatch::Static) {
          // It may touch every global, but lends none that can change: no body
          // may lend one for longer than it runs (LC-8).
          chosenElsewhere();
          boundary = false;
        } else if (callee && callee->linkage == LanguageLinkage::C &&
                   callee->definitionKind == MirDefinitionKind::Declaration &&
                   !instruction.nativeCalleeType &&
                   !instruction.nativeCallbackAdapter &&
                   instruction.unsafeOperation == UnsafeOperationKind::None &&
                   foreignDeclaration(*callee, hir) &&
                   instruction.intrinsic == IntrinsicKind::None &&
                   node.invokes.size() == 1 &&
                   node.invokes.front() ==
                       CalleeKey{MirBodyKind::Function, callee->id}) {
          // There is no GTI body at this edge. Foreign storage is directly
          // accessible, and any callback handed out earlier can run now.
          // The linked family remains required even for a no-argument call.
          boundary = false;
          node.invokes.clear();
          node.direct.accesses.readsForeign = true;
          node.direct.accesses.writesForeign = true;
          node.direct.invokesNativeCallbacks = true;
        } else if (foreign ||
                   (callee && callee->linkage == LanguageLinkage::C) ||
                   instruction.intrinsic ==
                       IntrinsicKind::FunctionPointerInvoke) {
          // Another compilation can choose any function for this pointer, or
          // for what C calls back. Again it lends no global that can change.
          chosenElsewhere();
          boundary = false;
          node.invokes.clear();
        } else if (instruction.intrinsic != IntrinsicKind::None ||
                   instruction.synchronization.kind !=
                       SynchronizationOperationKind::None) {
          // An operation reaches a global only through code that it runs. No
          // other thread writes one: a program with threads has no mutable
          // global. What an operation does through a raw pointer is for the
          // unsafe code to answer, as it is for a borrow of a local.
          switch (instruction.intrinsic) {
          case IntrinsicKind::ObjectDestroy:
          case IntrinsicKind::OptionalStorageReset:
            // The MIR names every destructor that this runs, unless the
            // object's class is not known.
            if (instruction.elementCleanup &&
                mirDropHasPolymorphicCleanup(*instruction.elementCleanup)) {
              destroy(*instruction.elementCleanup);
              boundary = false;
            }
            break;
          // `T()` where `T` is no class. The MIR names the constructor of one.
          case IntrinsicKind::DefaultTypeParameterConstruction:
          case IntrinsicKind::ObjectConstruct:
          case IntrinsicKind::ObjectConstructOwned:
          case IntrinsicKind::OptionalStorageConstruct:
          case IntrinsicKind::AllocateUniqueOwner:
            // Without a constructor this makes a plain value, or a default,
            // copy or move that the compiler generates. None runs user code:
            // a copy or move constructor cannot have a body.
            if (instruction.constructorTarget)
              node.invokes.emplace_back(MirBodyKind::Constructor,
                                        *instruction.constructorTarget);
            break;
          default:
            if (effects(instruction.intrinsic).invokesUserCode)
              all();
          }
          if (effects(instruction.synchronization.kind).invokesUserCode)
            all();
        }
        break;
      }
      case MirInstructionKind::Drop: {
        bool represented = false;
        for (const MirLifecycleEvent &event : instruction.lifecycle) {
          if (event.kind != MirLifecycleEventKind::Drop)
            continue;
          const auto *obligation = body.findDropObligation(event.source);
          if (!obligation) {
            node.direct.known = false;
            continue;
          }
          represented = true;
          destroy(obligation->dropType);
        }
        // Empty passive cleanup is a checked empty source-call set, not an
        // absent body. Its exact lifetime schedule still comes from MIR.
        if (represented)
          boundary = false;
        break;
      }
      case MirInstructionKind::CleanupBeforeAssign:
        if (instruction.replacementCleanup &&
            mirDropHasPolymorphicCleanup(*instruction.replacementCleanup)) {
          destroy(*instruction.replacementCleanup);
          boundary = false;
        }
        break;
      case MirInstructionKind::DrainThreadLocals:
      case MirInstructionKind::AsyncCurrentWaker:
      case MirInstructionKind::AsyncLoadState:
      case MirInstructionKind::AsyncStoreState:
      case MirInstructionKind::AsyncComplete:
        all();
        break;
      case MirInstructionKind::Count:
        node.direct.known = false;
        break;
      case MirInstructionKind::InitializeBase:
        if (constructsPlainBase(instruction, program))
          boundary = false;
        break;
      case MirInstructionKind::Construct:
        if (copiesWithoutCode(instruction, program))
          boundary = false;
        break;
      // Only takes storage. The constructor that fills it is an instruction of
      // its own.
      case MirInstructionKind::AllocateObject:
      case MirInstructionKind::Compute:
      case MirInstructionKind::Load:
      case MirInstructionKind::Initialize:
      case MirInstructionKind::Assign:
      case MirInstructionKind::Modify:
      case MirInstructionKind::Move:
      case MirInstructionKind::Borrow:
      case MirInstructionKind::ActivateBorrow:
      case MirInstructionKind::CallInput:
      case MirInstructionKind::EndBorrow:
      case MirInstructionKind::Lifecycle:
      case MirInstructionKind::CallBody:
      case MirInstructionKind::ParkRangeCursor:
      case MirInstructionKind::RestoreRangeCursor:
      case MirInstructionKind::EnsureThreadLocal:
      case MirInstructionKind::BeginThreadLocals:
        break;
      }
      const auto *const made =
          calls && instruction.constructorTarget
              ? program.findConstructorInstance(*instruction.constructorTarget)
              : nullptr;
      if (made && calls->stopsAt(*made)) {
        // Nothing of the program runs after this either.
        boundary = false;
        std::erase(node.invokes, CalleeKey{MirBodyKind::Constructor, made->id});
      }
      if (boundary)
        node.direct.known = false;
      if (!node.direct.known)
        node.direct = {};
      if (!node.invokes.empty() ||
          node.direct != RegionGlobalEffects{.known = true})
        result.push_back(std::move(node));
    }
  }
  return result;
}

std::map<MirInstructionId, RegionGlobalEffects> bodyGlobalCallEffects(
    const MirBody &body, const HirProgram &hir, const MirProgram &program,
    const GlobalEffectsTable &effects, const ClosedCalls *calls) {
  mir_detail::MirInvocationQueries queries(program);
  std::map<MirInstructionId, RegionGlobalEffects> result;
  for (const auto &invocation :
       bodyGlobalInvocations(body, hir, program, queries, calls)) {
    auto row = invocation.direct;
    for (const auto &callee : invocation.invokes) {
      const auto found = effects.find(callee);
      if (found == effects.end()) {
        row = {};
        break;
      }
      mergeInvokedEffects(row, found->second);
      if (!row.known)
        break;
    }
    result.emplace(invocation.instruction, std::move(row));
  }
  return result;
}

namespace {
// What bodies touch when they and all that they run have run. Bodies that
// reach each other touch the same, so each such group is looked at once.
class EffectsClosure {
public:
  struct Node {
    RegionGlobalEffects direct;
    std::set<CalleeKey> invokes;
  };

  explicit EffectsClosure(std::map<CalleeKey, Node> &nodes) {
    for (auto &[key, node] : nodes) {
      if (node.direct.known)
        try {
          node.direct = canonicalRegionGlobalEffects(std::move(node.direct));
        } catch (const std::invalid_argument &) {
          node.direct = {};
        }
      positions.emplace(key, bodies.size());
      bodies.push_back({.node = &node});
    }
    for (Body &body : bodies) {
      // No caller can name what a body lends.
      body.known = body.node->direct.known && body.node->direct.outputs.empty();
      for (const CalleeKey &callee : body.node->invokes) {
        const auto found = positions.find(callee);
        if (found == positions.end())
          body.known = false;
        else
          body.runs.push_back(found->second);
      }
      if (!body.known)
        body.runs.clear();
    }
    number(places, [](const RegionGlobalEffects &row, const auto &add) {
      for (const auto *set : {&row.accesses.reads, &row.accesses.writes})
        for (const auto &place : *set)
          add(place);
    });
    number(obligations, [](const RegionGlobalEffects &row, const auto &add) {
      for (const auto &obligation : row.obligations)
        add(obligation);
    });
  }

  GlobalEffectsTable run() {
    for (std::size_t body = 0; body < bodies.size(); ++body)
      if (!bodies[body].index)
        visit(body);
    std::vector<std::vector<std::size_t>> members(groups.size());
    for (std::size_t body = 0; body < bodies.size(); ++body)
      members[bodies[body].group].push_back(body);
    std::vector<RegionGlobalEffects> rows(bodies.size());
    for (std::size_t group = 0; group < groups.size(); ++group) {
      if (!groups[group].known)
        continue;
      const RegionGlobalEffects shared = rowOf(groups[group]);
      for (const std::size_t body : members[group]) {
        rows[body] = shared;
      }
    }
    GlobalEffectsTable result;
    for (const auto &[key, body] : positions)
      result.emplace_hint(result.end(), key, std::move(rows[body]));
    return result;
  }

private:
  struct Body {
    const Node *node;
    bool known = false;
    std::vector<std::size_t> runs;
    // Tarjan's numbers. Zero is a body that was not visited.
    std::size_t index = 0;
    std::size_t low = 0;
    bool open = false;
    std::size_t group = 0;
  };
  struct Group {
    bool known = true;
    RegionGlobalEffects flags{.known = true};
    std::vector<std::size_t> reads, writes, obligations;
  };

  // Numbers each fact once, in the order that a row lists them.
  template <typename Fact, typename Each>
  void number(std::vector<const Fact *> &facts, const Each &each) {
    for (const Body &body : bodies)
      each(body.node->direct,
           [&](const Fact &fact) { facts.push_back(&fact); });
    std::ranges::sort(facts, {},
                      [](const Fact *fact) -> const Fact & { return *fact; });
    const auto same = std::ranges::unique(
        facts, [](const Fact *a, const Fact *b) { return *a == *b; });
    facts.erase(same.begin(), same.end());
  }

  template <typename Fact>
  static std::size_t numberOf(const std::vector<const Fact *> &facts,
                              const Fact &fact) {
    return static_cast<std::size_t>(
        std::ranges::lower_bound(
            facts, fact, {},
            [](const Fact *one) -> const Fact & { return *one; }) -
        facts.begin());
  }

  // Tarjan's algorithm closes each group after all that it runs. A path
  // through a program can be long, so this keeps its own stack.
  void visit(std::size_t first) {
    std::vector<std::pair<std::size_t, std::size_t>> path{{first, 0}};
    enter(first);
    while (!path.empty()) {
      auto &[body, next] = path.back();
      if (next < bodies[body].runs.size()) {
        const std::size_t callee = bodies[body].runs[next++];
        if (!bodies[callee].index) {
          enter(callee);
          path.emplace_back(callee, 0);
        } else if (bodies[callee].open) {
          bodies[body].low = std::min(bodies[body].low, bodies[callee].index);
        }
        continue;
      }
      const std::size_t done = body;
      path.pop_back();
      if (!path.empty())
        bodies[path.back().first].low =
            std::min(bodies[path.back().first].low, bodies[done].low);
      if (bodies[done].low == bodies[done].index)
        close(done);
    }
  }
  void enter(std::size_t body) {
    bodies[body].index = bodies[body].low = ++visited;
    bodies[body].open = true;
    stack.push_back(body);
  }

  void close(std::size_t root) {
    const std::size_t number = groups.size();
    std::vector<std::size_t> members;
    do {
      members.push_back(stack.back());
      stack.pop_back();
      bodies[members.back()].open = false;
      bodies[members.back()].group = number;
    } while (members.back() != root);

    const std::set<std::size_t> inside(members.begin(), members.end());
    Group group;
    std::set<std::size_t> others;
    for (const std::size_t member : members) {
      const Body &body = bodies[member];
      const RegionGlobalEffects &direct = body.node->direct;
      group.known &= body.known;
      addFlags(group.flags, direct);
      for (const std::size_t callee : body.runs)
        if (!inside.contains(callee))
          others.insert(bodies[callee].group);
      for (const auto &place : direct.accesses.reads)
        group.reads.push_back(numberOf(places, place));
      for (const auto &place : direct.accesses.writes)
        group.writes.push_back(numberOf(places, place));
      for (const auto &obligation : direct.obligations)
        group.obligations.push_back(numberOf(obligations, obligation));
    }
    for (const std::size_t other : others)
      group.known &= groups[other].known;
    if (group.known)
      for (const std::size_t other : others) {
        addFlags(group.flags, groups[other].flags);
        append(group.reads, groups[other].reads);
        append(group.writes, groups[other].writes);
        append(group.obligations, groups[other].obligations);
      }
    once(group.reads, places.size());
    once(group.writes, places.size());
    once(group.obligations, obligations.size());
    groups.push_back(std::move(group));
  }

  static void addFlags(RegionGlobalEffects &into,
                       const RegionGlobalEffects &from) {
    RegionGlobalAccesses flags;
    flags.readsAll = from.accesses.readsAll;
    flags.writesAll = from.accesses.writesAll;
    flags.readsForeign = from.accesses.readsForeign;
    flags.writesForeign = from.accesses.writesForeign;
    flags.chosenElsewhere = from.accesses.chosenElsewhere;
    mergeAccesses(into.accesses, flags);
    into.invokesNativeCallbacks |= from.invokesNativeCallbacks;
    into.invokesFunctionPointers |= from.invokesFunctionPointers;
  }
  static void append(std::vector<std::size_t> &into,
                     const std::vector<std::size_t> &from) {
    into.insert(into.end(), from.begin(), from.end());
  }
  // Sorted, and without repeats. Large groups repeat most facts often.
  static void once(std::vector<std::size_t> &facts, std::size_t count) {
    std::vector<bool> seen(count);
    std::erase_if(facts, [&](const std::size_t fact) {
      const bool again = seen[fact];
      seen[fact] = true;
      return again;
    });
    std::ranges::sort(facts);
  }

  RegionGlobalEffects rowOf(const Group &group) const {
    RegionGlobalEffects row = group.flags;
    const auto list = [](const auto &numbers, const auto &facts, auto &into) {
      into.reserve(numbers.size());
      for (const std::size_t fact : numbers)
        into.push_back(*facts[fact]);
    };
    list(group.reads, places, row.accesses.reads);
    list(group.writes, places, row.accesses.writes);
    list(group.obligations, obligations, row.obligations);
    return row;
  }

  std::map<CalleeKey, std::size_t> positions;
  std::vector<Body> bodies;
  std::vector<const RegionGlobalPlace *> places;
  std::vector<const RegionGlobalObligation *> obligations;
  std::vector<Group> groups;
  std::vector<std::size_t> stack;
  std::size_t visited = 0;
};
} // namespace

namespace {
std::map<CalleeKey, EffectsClosure::Node>
effectNodes(const HirProgram &hir, const MirProgram &program,
            const GlobalEffectsTable &local, const ClosedCalls *calls) {
  std::map<CalleeKey, EffectsClosure::Node> nodes;
  mir_detail::MirInvocationQueries queries(program);
  for (const auto address : enumerateMirBodyAddresses(program)) {
    const MirBody *body = findMirBody(program, address);
    if (!body || address.kind == MirBodyKind::HostedStartup)
      continue;
    const CalleeKey key{address.kind, address.owner};
    auto &node = nodes[key];
    if (const auto found = local.find(key); found != local.end())
      node.direct = found->second;
    else
      node.direct.known = emptyGlobalBody(hir, program, address, *body);
    if (!node.direct.known)
      continue;
    for (const auto &invocation :
         bodyGlobalInvocations(*body, hir, program, queries, calls)) {
      mergeInvokedEffects(node.direct, invocation.direct);
      node.invokes.insert(invocation.invokes.begin(), invocation.invokes.end());
    }
    if (!node.direct.known)
      node.direct = {};
  }
  return nodes;
}
} // namespace

GlobalEffectsTable programGlobalEffects(const HirProgram &hir,
                                        const MirProgram &program,
                                        const GlobalEffectsTable &local,
                                        const ClosedCalls *calls) {
  auto nodes = effectNodes(hir, program, local, calls);
  return EffectsClosure(nodes).run();
}

std::map<CalleeKey, CalleeKey>
unknownEffectSources(const HirProgram &hir, const MirProgram &program,
                     const GlobalEffectsTable &local,
                     const ClosedCalls *calls) {
  const auto nodes = effectNodes(hir, program, local, calls);
  std::map<CalleeKey, std::vector<CalleeKey>> callers;
  std::map<CalleeKey, CalleeKey> sources;
  std::vector<CalleeKey> pending;
  for (const auto &[key, node] : nodes) {
    for (const CalleeKey &callee : node.invokes)
      callers[callee].push_back(key);
    if (!node.direct.known || !node.direct.outputs.empty() ||
        std::ranges::any_of(node.invokes, [&](const CalleeKey &callee) {
          return !nodes.contains(callee);
        })) {
      sources.emplace(key, key);
      pending.push_back(key);
    }
  }
  // All start together, so the first to arrive is the nearest.
  for (std::size_t next = 0; next < pending.size(); ++next) {
    const CalleeKey key = pending[next];
    const CalleeKey source = sources.at(key);
    for (const CalleeKey &caller : callers[key])
      if (sources.emplace(caller, source).second)
        pending.push_back(caller);
  }
  return sources;
}

CallbackSearch::CallbackSearch(const HirProgram &hir, const MirProgram &program,
                               const GlobalEffectsTable &local,
                               const ClosedCalls &calls)
    : hir(hir), program(program), local(local), calls(calls),
      queries(std::make_unique<mir_detail::MirInvocationQueries>(program)) {}
CallbackSearch::~CallbackSearch() = default;

const std::vector<GlobalInvocation> &
CallbackSearch::invocations(const CalleeKey &key) {
  const auto [entry, added] = known.try_emplace(key);
  if (added)
    if (const MirBody *const body =
            findMirBody(program, {.kind = key.first, .owner = key.second}))
      entry->second =
          bodyGlobalInvocations(*body, hir, program, *queries, &calls);
  return entry->second;
}

bool CallbackSearch::touches(const RegionGlobalEffects &effects,
                             std::string_view global, bool reads) const {
  const auto names = [&](const RegionGlobalPlace &place) {
    return place.storage == global;
  };
  return !effects.known || effects.accesses.writesAll ||
         (reads && effects.accesses.readsAll) ||
         std::ranges::any_of(effects.accesses.writes, names) ||
         (reads && std::ranges::any_of(effects.accesses.reads, names));
}

bool CallbackSearch::reaches(const CalleeKey &from, std::string_view global,
                             bool reads) {
  std::set<CalleeKey> met{from};
  std::vector<CalleeKey> pending{from};
  for (std::size_t next = 0; next < pending.size(); ++next) {
    const CalleeKey key = pending[next];
    if (const auto own = local.find(key);
        own != local.end() && touches(own->second, global, reads))
      return true;
    for (const GlobalInvocation &one : invocations(key)) {
      if (touches(one.direct, global, reads))
        return true;
      for (const CalleeKey &callee : one.invokes)
        if (met.insert(callee).second)
          pending.push_back(callee);
    }
  }
  return false;
}

std::vector<CallbackSearch::Call>
CallbackSearch::find(const CalleeKey &body, MirInstructionId operation,
                     std::string_view global, bool reads, std::size_t limit) {
  // All that runs without such a C call. If that reaches the global as well,
  // no `unsafe` helps.
  std::vector<std::pair<CalleeKey, const GlobalInvocation *>> native;
  std::set<CalleeKey> met;
  std::vector<CalleeKey> pending;
  const auto follow = [&](const CalleeKey &key, const GlobalInvocation &one) {
    if (one.callsBackUnlessVouched &&
        (!one.invokes.empty() || one.direct.invokesNativeCallbacks ||
         one.direct.accesses.chosenElsewhere)) {
      native.emplace_back(key, &one);
      return true;
    }
    if (touches(one.direct, global, reads))
      return false;
    for (const CalleeKey &callee : one.invokes)
      if (met.insert(callee).second)
        pending.push_back(callee);
    return true;
  };
  for (const GlobalInvocation &one : invocations(body))
    if (one.instruction == operation && !follow(body, one))
      return {};
  for (std::size_t next = 0; next < pending.size(); ++next) {
    const CalleeKey key = pending[next];
    if (const auto own = local.find(key);
        own != local.end() && touches(own->second, global, reads))
      return {};
    for (const GlobalInvocation &one : invocations(key))
      if (!follow(key, one))
        return {};
  }
  std::vector<Call> result;
  std::map<CalleeKey, bool> answers;
  for (const auto &[caller, one] : native) {
    if (result.size() == limit)
      break;
    if (!calls.closed()) {
      result.push_back({caller, one->instruction, std::nullopt});
      continue;
    }
    for (const CalleeKey &callback : one->invokes) {
      const auto [answer, added] = answers.try_emplace(callback);
      if (added)
        answer->second = reaches(callback, global, reads);
      if (answer->second) {
        result.push_back({caller, one->instruction, callback});
        break;
      }
    }
  }
  return result;
}

std::vector<CalleeKey> unsettledGlobalEffects(const HirProgram &hir,
                                              const MirProgram &program,
                                              const GlobalEffectsTable &local,
                                              const GlobalEffectsTable &rows,
                                              const ClosedCalls *calls) {
  std::vector<CalleeKey> result;
  mir_detail::MirInvocationQueries queries(program);
  const RegionGlobalEffects unknown;
  // An effect is in a row if adding it changes nothing. Rows are sorted.
  const auto lists = [](const auto &all, const auto &some) {
    return std::ranges::all_of(some, [&](const auto &fact) {
      return std::ranges::binary_search(all, fact);
    });
  };
  const auto has = [&](const RegionGlobalEffects &row,
                       const RegionGlobalEffects &effect) {
    if (!effect.known || !effect.outputs.empty() ||
        effect.invokesNativeCallbacks > row.invokesNativeCallbacks ||
        effect.invokesFunctionPointers > row.invokesFunctionPointers)
      return false;
    const auto flags = [](const RegionGlobalAccesses &from) {
      RegionGlobalAccesses only;
      only.readsAll = from.readsAll;
      only.writesAll = from.writesAll;
      only.readsForeign = from.readsForeign;
      only.writesForeign = from.writesForeign;
      only.chosenElsewhere = from.chosenElsewhere;
      return only;
    };
    RegionGlobalAccesses both = flags(row.accesses);
    mergeAccesses(both, flags(effect.accesses));
    return both == flags(row.accesses) &&
           lists(row.accesses.reads, effect.accesses.reads) &&
           lists(row.accesses.writes, effect.accesses.writes) &&
           lists(row.obligations, effect.obligations);
  };
  const auto canonical = [](const RegionGlobalEffects &row) {
    try {
      return canonicalRegionGlobalEffects(row) == row;
    } catch (const std::invalid_argument &) {
      return false;
    }
  };
  // Many bodies have the same row, so whether one has the other is asked once.
  std::vector<const RegionGlobalEffects *> distinct{&unknown};
  std::vector<bool> sound{false};
  std::map<std::tuple<std::size_t, std::size_t, std::size_t, std::string_view>,
           std::vector<std::size_t>>
      alike;
  std::map<CalleeKey, std::size_t> numbers;
  for (const auto &[key, row] : rows) {
    const auto &reads = row.accesses.reads;
    const auto &writes = row.accesses.writes;
    auto &candidates =
        alike[{reads.size(), writes.size(), row.obligations.size(),
               writes.empty() ? std::string_view() : writes.back().storage}];
    const auto same = std::ranges::find_if(
        candidates, [&](std::size_t one) { return *distinct[one] == row; });
    if (same != candidates.end()) {
      numbers.emplace(key, *same);
      continue;
    }
    numbers.emplace(key, distinct.size());
    candidates.push_back(distinct.size());
    distinct.push_back(&row);
    sound.push_back(canonical(row));
  }
  const auto numberOf = [&](const CalleeKey &key) {
    const auto found = numbers.find(key);
    return found == numbers.end() ? std::size_t{0} : found->second;
  };
  std::map<std::pair<std::size_t, std::size_t>, bool> answers;
  const auto hasRow = [&](std::size_t row, std::size_t callee) {
    const auto [found, added] = answers.try_emplace({row, callee}, false);
    if (added)
      found->second = has(*distinct[row], *distinct[callee]);
    return found->second;
  };
  for (const auto address : enumerateMirBodyAddresses(program)) {
    const MirBody *body = findMirBody(program, address);
    if (!body || address.kind == MirBodyKind::HostedStartup)
      continue;
    const CalleeKey key{address.kind, address.owner};
    const std::size_t number = numberOf(key);
    const RegionGlobalEffects &row = *distinct[number];
    // A row that says nothing is refused by whoever reads it.
    if (!row.known)
      continue;
    const auto own = local.find(key);
    bool complete =
        sound[number] &&
        (own == local.end() ? emptyGlobalBody(hir, program, address, *body)
                            : has(row, own->second));
    for (const auto &invocation :
         bodyGlobalInvocations(*body, hir, program, queries, calls)) {
      complete =
          complete && has(row, invocation.direct) &&
          std::ranges::all_of(invocation.invokes, [&](const CalleeKey &callee) {
            return hasRow(number, numberOf(callee));
          });
      if (!complete)
        break;
    }
    if (!complete)
      result.push_back(key);
  }
  return result;
}

std::optional<MirRegionConversions> collectMirRegionConversions(
    const HirProgram &hir, const MirProgram &mir, std::string_view unit,
    const std::map<CalleeKey, std::string> &ownedBodies,
    const RegionConversionTargetLookup &importedTarget) {
  if (unit.empty() || !mir.incompleteBodies().empty())
    return std::nullopt;
  const auto &omitted = mir.assumedPointerTargets();
  if (hir.assumedPointerTargets() != omitted || !omitted.empty() ||
      !omitted.recorded.empty() || omitted.pointerLambdasStorageFree)
    return std::nullopt;
  const auto placeholder = [&](CalleeKey key) {
    switch (key.first) {
    case MirBodyKind::Function:
      if (const auto *f = mir.findFunctionInstance(key.second))
        return f->definitionKind != MirDefinitionKind::Source;
      break;
    case MirBodyKind::Constructor:
      if (const auto *f = mir.findConstructorInstance(key.second))
        return f->definitionKind != MirDefinitionKind::Source;
      break;
    case MirBodyKind::Destructor:
      if (const auto *f = mir.findDestructorInstance(key.second))
        return f->definitionKind != MirDefinitionKind::Source;
      break;
    default:
      break;
    }
    return false;
  };
  std::set<CalleeKey> represented;
  std::map<std::pair<std::string, std::string>, CalleeKey> identities;
  std::map<CalleeKey, RegionConversionBodyIdentity> targets;
  for (const auto &[key, body] : ownedBodies) {
    if (body.empty() || placeholder(key) ||
        !identities.emplace(std::pair{std::string(unit), body}, key).second)
      return std::nullopt;
    targets.emplace(key, RegionConversionBodyIdentity{std::string(unit), body});
  }
  const auto target =
      [&](CalleeKey key) -> std::optional<RegionConversionBodyIdentity> {
    // C functions can call the entire native family; an empty declaration
    // body is not a GTI target with empty effects, even inside unsafe code.
    if (key.first == MirBodyKind::Function) {
      const auto *f = mir.findFunctionInstance(key.second);
      const auto *h = hir.findFunctionInstance(key.second);
      if (!f || !h || f->id != key.second || h->id != f->id ||
          f->linkage != LanguageLinkage::Gti || h->linkage != f->linkage ||
          f->declaration != h->declaration || h->bodyOmitted ||
          f->owner != h->owner || f->returnType != h->returnType ||
          f->parameterTypes != h->parameterTypes ||
          f->typeArguments != h->typeArguments ||
          f->valueArguments != h->valueArguments ||
          (h->source && h->source->runtimeBinding()) ||
          (f->definitionKind == MirDefinitionKind::Source
               ? !h->source || !h->source->body()
               : f->definitionKind != MirDefinitionKind::Declaration ||
                     (h->source && h->source->body()) ||
                     !h->body.values.empty()))
        return std::nullopt;
    } else if (key.first != MirBodyKind::Lambda ||
               !mir.findLambda(key.second)) {
      return std::nullopt;
    }
    if (const auto found = targets.find(key); found != targets.end())
      return found->second;
    if (!placeholder(key) || !importedTarget)
      return std::nullopt;
    auto found = importedTarget(key);
    if (!found || found->unit.empty() || found->body.empty() ||
        found->unit == unit ||
        !identities.emplace(std::pair{found->unit, found->body}, key).second)
      return std::nullopt;
    targets.emplace(key, *found);
    return found;
  };
  // Validate the complete represented tables, not just IDs encountered below.
  std::set<MirNativeCallbackAdapterId> native, seenNative;
  for (const auto &adapter : mir.nativeCallbackAdapters()) {
    const auto *original = hir.findNativeCallbackAdapter(adapter.id);
    if (!adapter.id || !native.insert(adapter.id).second || !original ||
        original->id != adapter.id || original->target != adapter.target ||
        original->type != adapter.type ||
        original->cThreadCallback != adapter.cThreadCallback ||
        mir.findNativeCallbackAdapter(adapter.id) != &adapter ||
        !adapter.type.hasNativeFunctionShape() ||
        !target({MirBodyKind::Function, adapter.target}))
      return std::nullopt;
  }
  if (native.size() != hir.nativeCallbackAdapters().size())
    return std::nullopt;
  std::set<MirThreadTaskAdapterId> tasks, seenTasks;
  for (const auto &adapter : mir.threadTaskAdapters()) {
    const auto *original = hir.findThreadTaskAdapter(adapter.id);
    if (!adapter.id || !tasks.insert(adapter.id).second || !original ||
        original->id != adapter.id ||
        original->functionTarget != adapter.functionTarget ||
        original->lambdaTarget != adapter.lambdaTarget ||
        original->taskType != adapter.taskType ||
        original->spawnValue != adapter.spawnValue ||
        original->invocation != adapter.invocation ||
        original->targetInvocation != adapter.targetInvocation ||
        original->scoped != adapter.scoped ||
        original->scopeArgument != adapter.scopeArgument ||
        mir.findThreadTaskAdapter(adapter.id) != &adapter ||
        adapter.functionTarget.has_value() ==
            adapter.lambdaTarget.has_value() ||
        !target(adapter.functionTarget
                    ? CalleeKey{MirBodyKind::Function, *adapter.functionTarget}
                    : CalleeKey{MirBodyKind::Lambda, *adapter.lambdaTarget}))
      return std::nullopt;
  }
  if (tasks.size() != hir.threadTaskAdapters().size())
    return std::nullopt;
  MirRegionConversions result;
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const CalleeKey key{address.kind, address.owner};
    const auto *body = findMirBody(mir, address);
    if (!body || !represented.insert(key).second)
      return std::nullopt;
    // Omission evidence is checked before classifying declaration
    // placeholders: an omitted source body is not an imported declaration.
    if (key.first == MirBodyKind::Function) {
      const auto *f = hir.findFunctionInstance(key.second);
      if ((f && f->bodyOmitted) || (!f && !placeholder(key)))
        return std::nullopt;
    } else if (key.first == MirBodyKind::Constructor) {
      const auto *f = hir.findConstructorInstance(key.second);
      if ((f && f->bodyOmitted) || (!f && !placeholder(key)))
        return std::nullopt;
    } else if (key.first == MirBodyKind::Destructor) {
      const auto *f = hir.findDestructorInstance(key.second);
      if ((f && f->bodyOmitted) || (!f && !placeholder(key)))
        return std::nullopt;
    } else if (key.first == MirBodyKind::Lambda &&
               !hir.findLambda(key.second)) {
      return std::nullopt;
    }
    if (placeholder(key)) {
      // Verified declarations have one canonical instruction-free block.
      if (body->blocks.size() != 1 ||
          !body->blocks.front().instructions.empty())
        return std::nullopt;
      continue;
    }
    const auto owner = ownedBodies.find(key);
    if (owner == ownedBodies.end())
      return std::nullopt;
    std::set<MirInstructionId> instructions;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if (!instruction.id || !instructions.insert(instruction.id).second)
          return std::nullopt;
        const auto add = [&](std::string_view kind,
                             RegionGlobalObligation::Family family,
                             CalleeKey callee) {
          const auto identity = target(callee);
          return identity &&
                 result
                     .emplace(
                         std::pair{owner->second,
                                   "mir:" + std::to_string(instruction.id) +
                                       ":" + std::string(kind)},
                         RegionConversion{family, identity->unit,
                                          identity->body})
                     .second;
        };
        if (instruction.intrinsic == IntrinsicKind::FunctionPointerFromItem &&
            !instruction.functionPointerFunctionTarget &&
            !instruction.functionPointerLambdaTarget)
          return std::nullopt;
        if (instruction.functionPointerFunctionTarget &&
            instruction.functionPointerLambdaTarget)
          return std::nullopt;
        if (instruction.functionPointerFunctionTarget &&
            !add("pointer", RegionGlobalObligation::Family::FunctionPointers,
                 {MirBodyKind::Function,
                  *instruction.functionPointerFunctionTarget}))
          return std::nullopt;
        if (instruction.functionPointerLambdaTarget &&
            !add("pointer", RegionGlobalObligation::Family::FunctionPointers,
                 {MirBodyKind::Lambda,
                  *instruction.functionPointerLambdaTarget}))
          return std::nullopt;
        if (instruction.operation == MirOperation::NativeCallback &&
            !instruction.nativeCallbackAdapter)
          return std::nullopt;
        if (instruction.nativeCallbackAdapter) {
          const auto *adapter =
              mir.findNativeCallbackAdapter(*instruction.nativeCallbackAdapter);
          if (!adapter || !native.contains(adapter->id))
            return std::nullopt;
          if (instruction.operation == MirOperation::NativeCallback) {
            seenNative.insert(adapter->id);
            if (!add("native", RegionGlobalObligation::Family::NativeCallbacks,
                     {MirBodyKind::Function, adapter->target}))
              return std::nullopt;
          }
        }
        const auto task = [&](MirThreadTaskAdapterId id, bool scoped,
                              std::size_t index) {
          const auto *adapter = mir.findThreadTaskAdapter(id);
          if (!adapter || !tasks.contains(id) || adapter->scoped != scoped ||
              (scoped && adapter->scopeArgument != index) ||
              adapter->sourceBody.kind != address.kind ||
              adapter->sourceBody.owner != address.owner ||
              adapter->spawnInstruction != instruction.id ||
              adapter->spawnValue != instruction.hirValue ||
              !seenTasks.insert(id).second)
            return false;
          return add(
              scoped ? "thread-scope:" + std::to_string(index) : "thread",
              RegionGlobalObligation::Family::NativeCallbacks,
              adapter->functionTarget
                  ? CalleeKey{MirBodyKind::Function, *adapter->functionTarget}
                  : CalleeKey{MirBodyKind::Lambda, *adapter->lambdaTarget});
        };
        if (instruction.threadTaskAdapter &&
            (instruction.intrinsic != IntrinsicKind::ThreadSpawn ||
             !task(*instruction.threadTaskAdapter, false, 0)))
          return std::nullopt;
        if (instruction.intrinsic == IntrinsicKind::ThreadSpawn &&
            !instruction.threadTaskAdapter)
          return std::nullopt;
        if (instruction.intrinsic == IntrinsicKind::ThreadScope &&
            instruction.scopedThreadTasks.size() != instruction.operands.size())
          return std::nullopt;
        for (std::size_t i = 0; i < instruction.scopedThreadTasks.size(); ++i)
          if (instruction.intrinsic != IntrinsicKind::ThreadScope ||
              !task(instruction.scopedThreadTasks[i].adapter, true, i))
            return std::nullopt;
      }
  }
  for (const auto &[key, name] : ownedBodies)
    if (!represented.contains(key))
      return std::nullopt;
  if (seenNative != native || seenTasks != tasks)
    return std::nullopt;
  return result;
}
} // namespace lang::regions
