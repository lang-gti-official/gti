// Global origins follow solver holdings, preserve caller-owned references, and
// widen overlapping alternatives and unknown indexes before persistence.
#include "../../src/compiler/regions/globals.h"
#include "gti/hir.h"
#include "unit_test.h"

namespace {
class Storage : public lang::RegionSchemeProvider {
  lang::RegionScheme empty;

public:
  bool missing = false;
  std::optional<lang::RegionStorageDeclaration>
  storageDeclaration(lang::SymbolId symbol) const override {
    if (missing)
      return std::nullopt;
    return lang::RegionStorageDeclaration{"root" + std::to_string(symbol),
                                          true};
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
  const lang::RegionScheme &lambdaScheme(const lang::SemanticType &) override {
    return empty;
  }
  lang::RegionTypes writtenLocalType(const lang::SchemeOwner &,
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
  HirProgram hir;
  MirProgram mir;
  Storage schemes;
  TypeTable types(mir, schemes);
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
  if (bodyGlobalLoanOrigins(unresolved, solution, types, hir).known)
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
  // Caller-origin holdings carry no ambient root.
  solution.batches[0].callers = true;
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (!effects.known || effects.accesses != RegionGlobalAccesses{})
    return 6;
  // Missing origin information is not checked empty.
  solution.batches.clear();
  effects = bodyGlobalEffects(body, solution, types, hir);
  if (effects.known)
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
