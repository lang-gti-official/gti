// Global origins follow solver holdings, preserve caller-owned references, and
// widen overlapping alternatives and unknown indexes before persistence.
#include "../../src/compiler/regions/globals.h"
#include "gti/hir.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>

namespace {
class Storage : public lang::RegionSchemeProvider {
  lang::RegionScheme empty;

public:
  bool missing = false;
  bool mutableStorage = true;
  bool threadLocal = false;
  bool foreignStorage = false;
  std::optional<lang::RegionStorageDeclaration>
  storageDeclaration(lang::SymbolId symbol) const override {
    if (missing)
      return std::nullopt;
    return lang::RegionStorageDeclaration{"root" + std::to_string(symbol),
                                          mutableStorage, threadLocal,
                                          foreignStorage};
  }
  std::optional<std::string>
  storageMemberIdentity(lang::SymbolId symbol) const override {
    return "field" + std::to_string(symbol);
  }
  lang::PersistentInstanceIdentities
  instanceIdentities(const lang::HirProgram &) const override {
    return {};
  }
  const lang::RegionScheme &regionScheme(const lang::SchemeOwner &) override {
    return empty;
  }
  lang::RegionTypes
  substituteRegionTypes(const std::vector<lang::RegionType> &,
                        const lang::RegionSubstitution &,
                        const std::unordered_set<lang::SchemeRegion> &,
                        const lang::RegionSource &) override {
    return {};
  }
  lang::RegionTypes freshRegionType(const lang::SemanticType &,
                                    const lang::RegionSource &) override {
    return {};
  }
  lang::RegionTypes instanceRegionType(const lang::SemanticType &,
                                       const lang::RegionSource &) override {
    return {};
  }
  const lang::RegionScheme &lambdaScheme(const lang::SemanticType &) override {
    return empty;
  }
  lang::WrittenLocal writtenLocalType(const lang::SchemeOwner &,
                                      const lang::VariableDecl &,
                                      const lang::RegionSource &) override {
    return {};
  }
  lang::WrittenRegions writtenRegions(const lang::SchemeOwner &,
                                      const lang::Expr &,
                                      const lang::RegionSource &) override {
    return {};
  }
  std::vector<lang::SchemeOwner>
  intrinsicDeclarations(lang::IntrinsicKind) override {
    return {};
  }
  std::vector<const lang::Stmt *> declarations() override { return {}; }
};
} // namespace

GTI_UNIT_TEST(region_global_origins) {
  using namespace lang;
  using namespace lang::regions;
  using GlobalKind = RegionGlobalProjection::Kind;
  const std::vector<RegionGlobalPlace> paths{
      {"first", {{GlobalKind::Field, "left"}, {GlobalKind::Field, "x"}}},
      {"first", {{GlobalKind::Field, "left"}, {GlobalKind::Payload, "y"}}},
      {"first", {{GlobalKind::Field, "right"}}},
      {"second", {{GlobalKind::Field, "left"}}},
      {"second", {{GlobalKind::Field, "right"}}},
      {"array", {{GlobalKind::ConstantIndex, "0"}}},
      {"array", {{GlobalKind::ConstantIndex, "1"}}},
      {"array", {}},
      {"owner", {{GlobalKind::Owner, ""}, {GlobalKind::Field, "value"}}},
      {"owner", {}}};
  const auto interned = internGlobalPlaces(paths, 100);
  if (!interned || interned->size() != paths.size() ||
      (*interned)[0].projections.size() != 1 ||
      (*interned)[1].projections.size() != 1)
    return 26;
  for (std::size_t i = 0; i < paths.size(); ++i)
    for (std::size_t j = 0; j < paths.size(); ++j) {
      const bool numeric =
          conflicts({.place = (*interned)[i], .exclusive = true},
                    {.place = (*interned)[j]});
      if (regionGlobalPlacesOverlap(paths[i], paths[j]) && !numeric)
        return 27;
    }
  // Widening at a mixed selector preserves disjoint outer fields and roots.
  for (const auto &[a, b] : {std::pair{0u, 2u}, {0u, 3u}, {3u, 4u}, {5u, 6u}})
    if (conflicts({.place = (*interned)[a], .exclusive = true},
                  {.place = (*interned)[b]}))
      return 28;
  if (internGlobalPlaces(paths, ~std::uint32_t{0}) ||
      internGlobalPlaces(std::vector<RegionGlobalPlace>{{"", {}}}, 0))
    return 29;
  if (internGlobalPlaces({}, 0) != std::vector<Place>{})
    return 30;

  // A branch merges possible reference origins, not access permissions.
  // Original ambient loans stay live through the ordinary child flows; a call
  // affecting one field conflicts only with that field's branch loan.
  Problem branches;
  branches.blocks = {{0, 0, {1, 2}}, {1, 2, {3}}, {3, 4, {3}}, {5, 6, {}}};
  branches.pointCount = 7;
  branches.regions = {
      {.universal = true}, {.variable = 0}, {.variable = 2}, {.variable = 1}};
  branches.variables = {{{1}, {}, {2}, {}, {}, {}},
                        {{3}, {}, {4}, {}, {}, {}},
                        {{2}, {}, {6}, {}, {}, {}}};
  branches.loans = {{1, 1, (*interned)[0]}, {3, 3, (*interned)[2]}};
  branches.flows = {{2, 1, 2}, {4, 3, 2}};
  branches.accesses = {{5, (*interned)[0], AccessKind::Write}};
  auto branchSolution = solve(branches);
  if (verifySolution(branches, branchSolution) ||
      branchSolution.conflicts.size() != 1 ||
      branchSolution.conflicts[0].loan != 0)
    return 31;
  branches.accesses[0].place = (*interned)[2];
  branchSolution = solve(branches);
  if (verifySolution(branches, branchSolution) ||
      branchSolution.conflicts.size() != 1 ||
      branchSolution.conflicts[0].loan != 1)
    return 32;
  branches.accesses[0].place = (*interned)[3];
  branchSolution = solve(branches);
  if (verifySolution(branches, branchSolution) ||
      !branchSolution.conflicts.empty())
    return 33;
  branches.accesses = {{5, (*interned)[0], AccessKind::Write},
                       {5, (*interned)[2], AccessKind::Write}};
  branchSolution = solve(branches);
  if (verifySolution(branches, branchSolution) ||
      branchSolution.conflicts.size() != 2)
    return 34;

  HirProgram hir;
  MirProgram mir;
  Storage schemes;
  TypeTable types(mir, schemes);
  // The constraint helper rebuilds one canonical set and preserves the
  // original global loan through ordinary local-reference child flows.
  GeneratedBody direct;
  direct.problem.blocks = {{0, 5, {}}};
  direct.problem.pointCount = 6;
  direct.problem.regions = {{.universal = true},
                            {.variable = 0},
                            {.variable = 1},
                            {.universal = true}};
  direct.problem.variables = {{{1}, {}, {1}, {}, {}, {}},
                              {{2}, {}, {4}, {}, {}, {}}};
  direct.problem.loans = {{1, 0, {10, {fieldPart(2)}}, false, false, true}};
  direct.problem.flows = {{1, 1, 2}};
  direct.flows = {{10, "a child reference"}};
  direct.loans = {8};
  direct.loanReferences = {{}};
  direct.loanWidenAt = {{}};
  direct.globalRoots = {{10, 1}};
  direct.instructionPoints = {{20, 3}};
  direct.globalAccesses = {
      {3, {10, {fieldPart(3)}}, AccessKind::Write, {}, {}, 9},
      {4,
       {11, {{Projection::Kind::SharedReference, 0}}},
       AccessKind::Read,
       {{0, 2}},
       {},
       10}};
  const RegionGlobalPlace borrowed{"root1", {{GlobalKind::Field, "field2"}}};
  const RegionGlobalPlace unborrowed{"root1", {{GlobalKind::Field, "field3"}}};
  const auto original = solve(direct.problem);
  if (verifySolution(direct.problem, original))
    return 35;
  for (int variant = 0; variant < 6; ++variant) {
    auto checked = direct;
    RegionGlobalEffects call{.known = true};
    if (variant < 2)
      call.accesses.writes = {variant == 0 ? borrowed : unborrowed};
    if (variant == 2)
      call.accesses.writesAll = true;
    if (variant == 3)
      call.accesses.writesForeign = true;
    if (variant == 4)
      call.invokesNativeCallbacks = true;
    if (variant == 5)
      call.invokesFunctionPointers = true;
    if (!constrainGlobalBody(checked, original, {{20, call}}, types, hir))
      return 36;
    const auto solved = solve(checked.problem);
    if (verifySolution(checked.problem, solved) ||
        solved.conflicts.size() != (variant == 1 || variant == 3 ? 0u : 1u) ||
        !solved.missing.empty() || checked.globalSources.size() != 1 ||
        checked.problem.loans[0].place.root <= 11)
      return 37;
    const auto recovered = bodyGlobalLoanOrigins(checked, solved, types, hir);
    if (!recovered.known ||
        recovered.loans[0] != std::vector{GlobalOrigin{borrowed, false}})
      return 38;
    // Derived roots cannot be incrementally extended with a partial place set.
    if (constrainGlobalBody(checked, solved, {}, types, hir))
      return 39;
  }
  for (int variant = 0; variant < 2; ++variant) {
    auto unchanged = direct;
    RegionGlobalEffects unknown;
    unknown.known = variant == 1;
    if (unknown.known)
      unknown.outputs = {{RegionGlobalOutput::Kind::Result, 0, borrowed}};
    if (constrainGlobalBody(unchanged, original, {{20, unknown}}, types, hir) ||
        unchanged.problem.loans[0].place != direct.problem.loans[0].place ||
        unchanged.problem.regions.size() != direct.problem.regions.size() ||
        !unchanged.problem.accesses.empty() || !unchanged.globalSources.empty())
      return 40;
  }
  auto escaping = direct;
  escaping.problem.flows.push_back({3, 2, staticRegion});
  escaping.flows.push_back({30, "a static escape"});
  const auto beforeEscape = solve(escaping.problem);
  if (!constrainGlobalBody(escaping, beforeEscape, {}, types, hir))
    return 41;
  const auto escaped = solve(escaping.problem);
  const Region source = escaping.globalSources.begin()->first;
  if (verifySolution(escaping.problem, escaped) ||
      std::ranges::none_of(escaped.missing, [&](const auto &missing) {
        return missing.longer == source && missing.shorter == staticRegion;
      }))
    return 42;
  auto forged = escaped;
  forged.missing.clear();
  if (!verifySolution(escaping.problem, forged))
    return 43;
  // A direct activation retains only its original loan authority. It cannot
  // authorize an independent live loan of the same ambient place.
  auto authority = direct;
  authority.globalAccesses = {
      {3, {10, {fieldPart(2)}}, AccessKind::Exclusive, {}, {}, 20, 0}};
  authority.problem.loans.push_back(authority.problem.loans[0]);
  authority.loans.push_back(9);
  authority.loanReferences.push_back({});
  authority.loanWidenAt.push_back({});
  const auto beforeAuthority = solve(authority.problem);
  if (!constrainGlobalBody(authority, beforeAuthority, {}, types, hir))
    return 44;
  const auto authorized = solve(authority.problem);
  if (verifySolution(authority.problem, authorized) ||
      authorized.conflicts.size() != 1 || authorized.conflicts[0].loan != 1)
    return 45;
  Storage foreignSchemes;
  foreignSchemes.foreignStorage = true;
  TypeTable foreignTypes(mir, foreignSchemes);
  auto imported = direct;
  RegionGlobalEffects foreignCall{.known = true};
  foreignCall.accesses.writesForeign = true;
  if (!constrainGlobalBody(imported, original, {{20, foreignCall}},
                           foreignTypes, hir))
    return 46;
  const auto foreignSolution = solve(imported.problem);
  if (verifySolution(imported.problem, foreignSolution) ||
      foreignSolution.conflicts.size() != 1)
    return 47;
  Storage fixedSchemes;
  fixedSchemes.mutableStorage = false;
  TypeTable fixedTypes(mir, fixedSchemes);
  auto fixedBorrow = direct;
  if (!constrainGlobalBody(fixedBorrow, original, {}, fixedTypes, hir) ||
      !fixedBorrow.globalSources.empty())
    return 48;
  Storage threadSchemes;
  threadSchemes.mutableStorage = false;
  threadSchemes.threadLocal = true;
  TypeTable threadTypes(mir, threadSchemes);
  auto threadBorrow = direct;
  threadBorrow.problem.loans[0].local = true;
  threadBorrow.problem.flows.push_back({3, 2, 3});
  threadBorrow.flows.push_back({30, "a returned thread borrow"});
  threadBorrow.problem.accesses.push_back({5, {}, AccessKind::EndBody});
  threadBorrow.accesses.push_back({31, "the body's end"});
  const auto threadBase = solve(threadBorrow.problem);
  if (!constrainGlobalBody(threadBorrow, threadBase, {}, threadTypes, hir) ||
      threadBorrow.globalSources.size() != 1 ||
      !threadBorrow.problem.loans[0].local)
    return 49;
  const auto threadEnd = solve(threadBorrow.problem);
  if (verifySolution(threadBorrow.problem, threadEnd) ||
      threadEnd.conflicts.size() != 1 || threadEnd.missing.empty())
    return 50;
  GeneratedBody body;
  Solution solution;
  body.globalRoots.emplace(0, 1);
  body.problem.regions = {{.universal = true}, {}, {.universal = true}};
  body.globalAccesses.push_back(
      {1, {0, {fieldPart(2)}}, AccessKind::Write, {}});
  auto effects = bodyGlobalEffects(body, solution, types, hir);
  const RegionGlobalPlace field{
      "root1", {{RegionGlobalProjection::Kind::Field, "field2"}}};
  if (!effects.known || effects.accesses.writes != std::vector{field})
    return 1;
  // A union/payload selection widens at its containing object, retaining any
  // outer field. A dynamic array element does the same at the array prefix.
  body.globalAccesses[0].place.projections.push_back(fieldPart(3));
  body.globalAccesses[0].widenAt = 1;
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses.writes != std::vector{field})
    return 2;
  body.globalAccesses[0].widenAt.reset();
  body.globalAccesses[0].place.projections[1] = {Projection::Kind::Element, 9};
  body.globalAccesses[0].place.projections.push_back(fieldPart(4));
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses.writes != std::vector{field})
    return 3;
  // Follow a local reference back to its global loan at the access point.
  body.problem.loans.push_back({1, 0, {0, {fieldPart(2)}}, false, false});
  body.loanReferences.push_back({});
  body.loanWidenAt.push_back({});
  solution.batches.push_back({{0}, false, {{1, {0, 2}, 1}}});
  body.globalAccesses = {{1,
                          {1, {{Projection::Kind::SharedReference, 0}}},
                          AccessKind::Read,
                          {{0, 1}},
                          {}}};
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses.reads != std::vector{field} ||
      !effects.accesses.writes.empty())
    return 4;
  // A widened loan must not regain a more precise suffix on a later access.
  body.problem.loans[0].place.projections.push_back(
      {Projection::Kind::Element, 0});
  body.globalAccesses[0].place.projections.push_back(fieldPart(4));
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses.reads != std::vector{field})
    return 5;
  // A copied result region has no numbered input position, but remains
  // caller-visible. Missing acquisition facts cannot become a known row.
  body.problem.regions[1].universal = true;
  if (bodyGlobalEffects(body, solution, types, hir).known)
    return 9;
  body.problem.regions[1].universal = false;
  const auto accesses = bodyGlobalAccessOrigins(body, solution, types, hir);
  if (!accesses.known || accesses.accesses.size() != 1 ||
      accesses.accesses[0].origin != GlobalOrigin{field, true} ||
      accesses.accesses[0].at != 1 ||
      accesses.accesses[0].kind != AccessKind::Read)
    return 17;
  const auto loans = bodyGlobalLoanOrigins(body, solution, types, hir);
  if (!loans.known || loans.loans.size() != 1 || loans.loans[0].size() != 1 ||
      loans.loans[0][0].place != field || !loans.loans[0][0].widened)
    return 10;
  auto unresolved = body;
  unresolved.problem.loans[0].place.projections = {
      {Projection::Kind::SharedReference, 0}};
  unresolved.loanReferences[0] = {{0, staticRegion}};
  // Nothing that changes can be lent for good, so a reference that lives as
  // long as the program does not lead to it.
  const auto lasting = bodyGlobalLoanOrigins(unresolved, solution, types, hir);
  if (!lasting.known || lasting.loans.size() != 1 || !lasting.loans[0].empty())
    return 11;
  auto caller = unresolved;
  caller.loanReferences[0] = {{0, 2}};
  Solution input;
  input.batches.push_back({{2}, true, {{2, {0, 2}, 1}}});
  auto inputOrigins = bodyGlobalLoanOrigins(caller, input, types, hir);
  if (!inputOrigins.known || inputOrigins.loans.size() != 1 ||
      !inputOrigins.loans[0].empty())
    return 12;
  // An explicit ambient lifetime source is not an ordinary caller source.
  caller.globalSources.emplace(2, AmbientGlobalSource{{field, true}, 0});
  if (bodyGlobalLoanOrigins(caller, Solution{}, types, hir).known)
    return 20;
  inputOrigins = bodyGlobalLoanOrigins(caller, input, types, hir);
  if (!inputOrigins.known || inputOrigins.loans[0].size() != 1 ||
      inputOrigins.loans[0][0] != GlobalOrigin{field, true})
    return 13;
  // An identity reborrow must have another source. When present, that
  // source's global path (including widening) survives the feedback edge.
  Solution feedback;
  feedback.batches.push_back({{0}, false, {{2, {0, 2}, 1}}});
  if (bodyGlobalLoanOrigins(caller, feedback, types, hir).known)
    return 30;
  feedback.batches.push_back(input.batches.front());
  const auto grounded = bodyGlobalLoanOrigins(caller, feedback, types, hir);
  if (!grounded.known || grounded.loans != inputOrigins.loans)
    return 31;
  // Ordinary caller inputs cannot hide either ambient path, regardless
  // of whether the feedback edge occurs before or after them.
  auto mixed = caller;
  mixed.problem.regions.push_back({.universal = true});
  mixed.problem.regions.push_back({.universal = true});
  const GlobalOrigin other{{"root2", {}}, false};
  mixed.globalSources.emplace(3, AmbientGlobalSource{other, 0});
  Solution many = feedback;
  many.batches.back().sources = {3, 4, 2};
  many.batches.back().holdings.front().loans = 7;
  for (int order = 0; order != 2; ++order) {
    const auto origins = bodyGlobalLoanOrigins(mixed, many, types, hir);
    if (!origins.known || origins.loans.size() != 1 ||
        origins.loans.front() != std::vector{other, GlobalOrigin{field, true}})
      return 33;
    std::swap(many.batches.front(), many.batches.back());
  }
  auto projected = caller;
  projected.problem.loans[0].place.projections.push_back(fieldPart(4));
  // Each round leads one field deeper, so only the whole global covers it.
  const auto deeper = bodyGlobalLoanOrigins(projected, feedback, types, hir);
  if (!deeper.known || deeper.loans.size() != 1 ||
      std::ranges::find(deeper.loans.front(),
                        GlobalOrigin{{field.storage, {}}, true}) ==
          deeper.loans.front().end())
    return 32;
  // A circle that nothing enters says nothing about where it leads.
  auto circle = feedback;
  circle.batches.pop_back();
  if (bodyGlobalLoanOrigins(projected, circle, types, hir).known)
    return 34;
  auto invalidSource = caller;
  invalidSource.globalSources.emplace(staticRegion,
                                      AmbientGlobalSource{{field, true}, 0});
  if (bodyGlobalLoanOrigins(invalidSource, input, types, hir).known)
    return 14;
  invalidSource = caller;
  invalidSource.globalSources.at(2).origin.place.storage.clear();
  if (bodyGlobalEffects(invalidSource, input, types, hir).known)
    return 18;
  caller.globalAccesses = {{1,
                            {1, {{Projection::Kind::SharedReference, 0}}},
                            AccessKind::Read,
                            {{0, 2}},
                            {},
                            9,
                            0}};
  const auto ambientAccess = bodyGlobalAccessOrigins(caller, input, types, hir);
  if (!ambientAccess.known || ambientAccess.accesses.size() != 1 ||
      ambientAccess.accesses[0].origin != GlobalOrigin{field, true} ||
      ambientAccess.accesses[0].instruction != 9 ||
      ambientAccess.accesses[0].through != 0)
    return 19;
  // Holding a source in itself is not an output; reaching static is.
  caller.globalAccesses.clear();
  if (!bodyGlobalEffects(caller, input, types, hir).known)
    return 15;
  input.batches[0].holdings.push_back({staticRegion, {0, 2}, 1});
  if (bodyGlobalEffects(caller, input, types, hir).known)
    return 16;
  // Loading through a local alias can read a reference stored in an ambient
  // carrier even when the final referent belongs to the caller. Every hop's
  // reference load needs its own prefix read, not only the first and last.
  GeneratedBody hops;
  hops.problem.regions = {
      {.universal = true}, {}, {.universal = true}, {.universal = true}};
  hops.problem.loans.push_back({1, 0, {7, {}}, false, false});
  hops.globalSources.emplace(2, AmbientGlobalSource{{field, false}, 0});
  hops.globalAccesses = {{1,
                          {7,
                           {{Projection::Kind::SharedReference, 0},
                            fieldPart(3),
                            {Projection::Kind::SharedReference, 0}}},
                          AccessKind::Write,
                          {{0, 2}, {2, 3}},
                          {},
                          12}};
  Solution hopSolution;
  hopSolution.batches = {{{2}, true, {{2, {0, 2}, 1}}},
                         {{3}, true, {{3, {0, 2}, 1}}}};
  auto carrier = field;
  carrier.projections.push_back(
      {RegionGlobalProjection::Kind::Field, "field3"});
  auto hopEffects = bodyGlobalEffects(hops, hopSolution, types, hir);
  if (!hopEffects.known || hopEffects.accesses.reads != std::vector{carrier} ||
      !hopEffects.accesses.writes.empty())
    return 21;
  auto missingHop = hopSolution;
  missingHop.batches.erase(missingHop.batches.begin());
  if (bodyGlobalAccessOrigins(hops, missingHop, types, hir).known)
    return 22;
  hops.globalSources.at(2).origin.widened = true;
  hopEffects = bodyGlobalEffects(hops, hopSolution, types, hir);
  if (!hopEffects.known || hopEffects.accesses.reads != std::vector{field})
    return 23;
  auto unorderedHops = hops;
  std::swap(unorderedHops.globalAccesses[0].references[0],
            unorderedHops.globalAccesses[0].references[1]);
  if (bodyGlobalAccessOrigins(unorderedHops, hopSolution, types, hir).known)
    return 25;
  hops.globalSources.clear();
  hopEffects = bodyGlobalEffects(hops, hopSolution, types, hir);
  if (!hopEffects.known || !hopEffects.accesses.reads.empty() ||
      !hopEffects.accesses.writes.empty())
    return 24;

  // Caller-origin holdings carry no ambient root.
  solution.batches[0].callers = true;
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses != RegionGlobalAccesses{})
    return 6;
  // In a verified solution a lifetime that holds nothing came from `static`,
  // which nothing that changes can be lent for.
  solution.batches.clear();
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses != RegionGlobalAccesses{})
    return 7;
  // Missing declaration facts likewise prevent an effect row.
  Storage missing;
  missing.missing = true;
  TypeTable missingTypes(mir, missing);
  body.globalAccesses = {{1, {0, {}}, AccessKind::Read, {}, {}}};
  if (bodyGlobalEffects(body, solution, missingTypes, hir).known)
    return 8;
  return 0;
}

// Whoever writes through a raw pointer in a global reads the pointer first.
// The body is made by hand and has the write only. No program was found: in
// the five that get to the line (regions/globals.cpp:380), MIR also has a load
// of the pointer, which is a read by itself.
GTI_UNIT_TEST(region_global_pointer_in_an_access) {
  using namespace lang;
  using namespace lang::regions;
  HirProgram hir;
  MirProgram mir;
  Storage schemes;
  TypeTable types(mir, schemes);
  GeneratedBody body;
  body.problem.blocks = {{0, 3, {}}};
  body.problem.pointCount = 4;
  body.problem.regions = {{.universal = true}};
  body.globalRoots = {{10, 1}};
  body.instructionPoints = {{20, 2}};
  body.globalAccesses = {
      {2,
       {10, {fieldPart(3), {Projection::Kind::Raw, 0}, fieldPart(2)}},
       AccessKind::Write,
       {},
       {},
       20}};
  const auto found =
      bodyGlobalAccessOrigins(body, solve(body.problem), types, hir);
  const RegionGlobalPlace pointer{
      "root1", {{RegionGlobalProjection::Kind::Field, "field3"}}};
  int reads = 0;
  for (const auto &access : found.accesses)
    reads += access.kind == AccessKind::Read && access.origin.place == pointer;
  if (!found.known || reads != 1) {
    std::cerr << "known=" << found.known << " reads=" << reads << " of "
              << found.accesses.size() << '\n';
    return 1;
  }
  return 0;
}
