// Live interface signatures retain argument origins without inventing origins
// for implementations.
#include "../../src/compiler/regions/override.h"
#include "../../src/compiler/regions/types.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/region_scheme.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {
using namespace lang;

// Supply one intentionally incomplete or inconsistent declaration without
// changing the MIR instance identity or any other provider operation.
class ChangedMethod final : public RegionSchemeProvider {
public:
  ChangedMethod(RegionSchemeProvider &provider, SchemeOwner method)
      : from(provider) {
    changed.emplace(method.id, from.regionScheme(method));
  }
  std::function<void(const SemanticType &, RegionTypes &)> editFresh;
  RegionScheme &replacement() { return changed.begin()->second; }
  PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const override {
    return from.instanceIdentities(program);
  }
  const RegionScheme &regionScheme(const SchemeOwner &owner) override {
    const auto found = changed.find(owner.id);
    return owner.kind == SchemeOwner::Kind::Function && found != changed.end()
               ? found->second
               : from.regionScheme(owner);
  }
  RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) override {
    return from.substituteRegionTypes(types, substitution, repeated, fresh);
  }
  RegionTypes freshRegionType(const SemanticType &type,
                              const RegionSource &fresh) override {
    RegionTypes copy = from.freshRegionType(type, fresh);
    if (editFresh)
      editFresh(type, copy);
    return copy;
  }
  const RegionScheme &lambdaScheme(const SemanticType &type) override {
    return from.lambdaScheme(type);
  }
  RegionTypes writtenLocalType(const SchemeOwner &body,
                               const VariableDecl &local,
                               const RegionSource &fresh) override {
    return from.writtenLocalType(body, local, fresh);
  }
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh) override {
    return from.writtenRegions(body, expression, fresh);
  }

  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind) override {
    return from.intrinsicDeclarations(kind);
  }

  std::vector<const Stmt *> declarations() override {
    return from.declarations();
  }

private:
  std::map<std::size_t, RegionScheme> changed;
  RegionSchemeProvider &from;
};
} // namespace

GTI_UNIT_TEST(region_check_interface_origin_live) {
  using namespace lang;
  using namespace lang::regions;
  using Place = SignatureShape::InterfaceOccurrence::Place;
  unsigned failures = 0, hooks = 0, roots = 0, implementations = 0, written = 0;
  std::set<GenericParameterId> rootParameters;
  std::set<ClassId> rootDeclarations;
  const auto require = [&](bool ok, const char *what) {
    if (!ok) {
      ++failures;
      std::cerr << "INTERFACE ORIGIN FAIL " << what << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    ++hooks;
    TypeTable types(mir, schemes);
    std::vector<std::string> unavailable;
    types.setReport(
        [&](std::string reason) { unavailable.push_back(std::move(reason)); });
    for (const HirFunctionInstance &source : hir.functionInstances()) {
      if (!source.source)
        continue;
      const auto &name = source.source->name().lexeme;
      if (name != "store" && name != "other" && name != "origin_written")
        continue;
      const auto *function = mir.findFunctionInstance(source.id);
      require(function != nullptr, "selected HIR method has its MIR instance");
      if (!function)
        continue;
      const auto *owner =
          function->owner ? mir.findClassInstance(*function->owner) : nullptr;
      require(!function->owner || owner, "declared method owner resolves");
      if (function->owner && !owner)
        continue;
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, function->declaration},
          MirBodyKind::Function, function->id, owner ? &owner->type : nullptr,
          function->typeArguments, function->parameterTypes,
          &function->returnType);
      require(shape != nullptr, "actual signature is available");
      if (!shape)
        continue;
      if (name == "origin_written") {
        ++written;
        require(!owner && !shape->interfaceDeclaration &&
                    !shape->interfaceOriginsComplete &&
                    shape->interfaceArguments.empty() &&
                    shape->interfaceOccurrences.empty(),
                "ordinary written function has no interface provenance");
        const auto a = std::ranges::find(shape->names, "a");
        require(a != shape->names.end(), "written lifetime a retains its name");
        if (a == shape->names.end())
          continue;
        const auto index = static_cast<std::size_t>(a - shape->names.begin());
        require(index < shape->unwritten.size() && !shape->unwritten[index] &&
                    index < shape->input.size() && shape->input[index] &&
                    shape->parameters.size() == 1 &&
                    shape->parameters[0].regions ==
                        std::vector<Region>{static_cast<Region>(index + 1)},
                "written parameter keeps an ordinary named input position");
        continue;
      }
      require(owner != nullptr, "store/other are owned methods");
      if (!owner)
        continue;
      if (owner->kind != ClassKind::Interface) {
        require(!types.interfaceRelations(function->id),
                "concrete implementations have no interface premises");
        ++implementations;
        require(function->overrideMethod && !function->virtualRoots.empty(),
                "concrete control really implements an interface method");
        require(!shape->interfaceDeclaration &&
                    !shape->interfaceOriginsComplete &&
                    shape->interfaceArguments.empty() &&
                    shape->interfaceOccurrences.empty(),
                "implementation does not inherit or union root origins");
        continue;
      }
      ++roots;
      const std::size_t lanes = name == "store" ? 1 : 2;
      rootDeclarations.insert(owner->declaration);
      const auto &ownerScheme =
          schemes.regionScheme({SchemeOwner::Kind::Class, owner->declaration});
      require(!ownerScheme.incomplete && ownerScheme.typeParameters.size() == 1,
              "each root declares exactly one class type parameter");
      if (ownerScheme.incomplete || ownerScheme.typeParameters.size() != 1)
        continue;
      const auto parameter = ownerScheme.typeParameters[0].id;
      rootParameters.insert(parameter);
      require(parameter != 0 && owner->type.arguments.size() == 1,
              "root has its concrete generic argument");
      require(shape->interfaceDeclaration &&
                  *shape->interfaceDeclaration == owner->type.classId &&
                  shape->interfaceOriginsComplete,
              "inventory belongs to this exact concrete interface type");
      require(shape->interfaceArguments.size() == lanes && shape->receiver &&
                  shape->receiver->regions.size() == lanes + 1 &&
                  shape->parameters.size() == 3 &&
                  shape->parameters[2].regions.size() == 1 &&
                  shape->parameters[0].regions.size() == lanes + 1 &&
                  shape->parameters[1].regions.size() == lanes &&
                  shape->result && shape->result->regions.empty(),
              "View has one source slot; PairView has two; outer borrows are "
              "separate");
      if (shape->interfaceArguments.size() != lanes || !shape->receiver ||
          shape->receiver->regions.size() != lanes + 1 ||
          shape->parameters.size() != 3 ||
          shape->parameters[0].regions.size() != lanes + 1 ||
          shape->parameters[1].regions.size() != lanes)
        continue;
      std::set<Region> identities;
      std::vector<SignatureShape::InterfaceOccurrence> expected;
      for (std::size_t lane = 0; lane < lanes; ++lane) {
        const auto &origin = shape->interfaceArguments[lane];
        require(origin.parameter == parameter && origin.argument == 0 &&
                    origin.slot == lane && !origin.written &&
                    !origin.locallyBound && origin.identity != staticRegion &&
                    origin.identity != boundRegion &&
                    identities.insert(origin.identity).second,
                "ordered source row uses the class parameter and unique raw "
                "identity");
        require(origin.identity < shape->sourcePositions.size(),
                "source identity is retained in the construction map");
        if (origin.identity >= shape->sourcePositions.size())
          continue;
        const Region position = shape->sourcePositions[origin.identity];
        require(position != staticRegion && position != boundRegion &&
                    position == shape->receiver->regions[lane + 1] &&
                    position == shape->parameters[0].regions[lane + 1] &&
                    position == shape->parameters[1].regions[lane],
                "same origin reaches exact receiver, output-referent and input "
                "slots");
      }
      for (std::size_t lane = 0; lane < lanes; ++lane)
        expected.push_back({Place::Receiver, 0, lane + 1, lane,
                            shape->receiver->regions[lane + 1]});
      for (std::size_t lane = 0; lane < lanes; ++lane)
        expected.push_back({Place::Parameter, 0, lane + 1, lane,
                            shape->parameters[0].regions[lane + 1]});
      for (std::size_t lane = 0; lane < lanes; ++lane)
        expected.push_back({Place::Parameter, 1, lane, lane,
                            shape->parameters[1].regions[lane]});
      const SchemeOwner declaration{SchemeOwner::Kind::Function,
                                    function->declaration};
      ChangedMethod broken(schemes, declaration);
      auto &scheme = broken.replacement();
      const auto bound = static_cast<SchemeRegion>(scheme.regions.size());
      scheme.regions.push_back({.kind = SchemeRegionKind::Bound, .name = {}});
      scheme.declared.push_back({bound, staticSchemeRegion});
      TypeTable partial(mir, broken);
      std::vector<std::string> reported;
      partial.setReport(
          [&](std::string reason) { reported.push_back(std::move(reason)); });
      const auto cold = partial.interfaceRelations(function->id);
      require(!reported.empty() && !cold,
              "failed signature cannot give cold relations");
      reported.clear();
      const auto *damaged =
          partial.signature(declaration, MirBodyKind::Function, function->id,
                            &owner->type, function->typeArguments,
                            function->parameterTypes, &function->returnType);
      require(damaged && damaged->interfaceOriginsComplete &&
                  reported.size() == 1 &&
                  reported.front().find("a relation between a lifetime") !=
                      std::string::npos,
              "damaged signature remains populated with a binder diagnostic");
      reported.clear();
      const auto warm = partial.interfaceRelations(function->id);
      require(reported.size() == 1 && !warm,
              "cached failure cannot give warm relations");
      InferredRelations relations;
      if (lanes == 2) {
        const auto a = shape->parameters[1].regions[0] - 1;
        const auto b = shape->parameters[1].regions[1] - 1;
        relations = {{a, b}, {b, a}};
        std::ranges::sort(relations);
      }
      require(types.interfaceRelations(function->id) == relations,
              "mutable referent slots retain both directions within one root");
      require(shape->interfaceOccurrences == expected,
              "exact occurrence bijection; no outer-borrow/result/extra rows");
      require(
          types.signature({SchemeOwner::Kind::Function, function->declaration},
                          MirBodyKind::Function, function->id, &owner->type,
                          function->typeArguments, function->parameterTypes,
                          &function->returnType) == shape &&
              shape->interfaceOccurrences == expected,
          "cached concrete signature retains the same inventory");
    }
    require(unavailable.empty(), "no hidden signature extraction failure");

    // Exercise the real receiver-to-base projection. Each body requirement
    // below is expressed in Both's numbering, never the base's numbering.
    DispatchContracts contracts;
    for (const auto &method : mir.functionInstances())
      if (auto projected = types.interfaceRelations(method.id))
        contracts.emplace(method.id, std::move(*projected));
    unsigned compared = 0;
    for (const auto &method : mir.functionInstances()) {
      if (!method.overrideMethod || !method.owner)
        continue;
      const auto *owner = mir.findClassInstance(*method.owner);
      if (!owner)
        continue;
      const auto *own = types.signature(
          {SchemeOwner::Kind::Function, method.declaration},
          MirBodyKind::Function, method.id, &owner->type, method.typeArguments,
          method.parameterTypes, &method.returnType);
      if (!own || own->parameters.size() != 3 ||
          own->parameters[1].regions.size() != 2)
        continue;
      ++compared;
      require(
          !compareOverride(mir, types, method, &contracts).unsupported.empty(),
          "a missing implementation contract is not empty");
      const auto &slots = own->parameters[1].regions;
      contracts[method.id] = {{slots[0] - 1, slots[1] - 1}};
      const auto proved = compareOverride(mir, types, method, &contracts);
      require(proved.missing.empty() && proved.unsupported.empty() &&
                  !proved.verification,
              "the exact PairView interface permits this body requirement");
      for (auto &[id, relations] : contracts)
        if (id != method.id)
          relations.clear();
      const auto denied = compareOverride(mir, types, method, &contracts);
      require(
          !denied.missing.empty() && denied.unsupported.empty() &&
              !denied.verification,
          "the other interface and the body cannot supply a missing premise");
      if (denied.missing.empty())
        continue;
      require(contracts.erase(denied.missing.front().method) == 1,
              "missing relation identifies the inherited method");
      require(
          !compareOverride(mir, types, method, &contracts).unsupported.empty(),
          "a missing inherited contract is not empty");
    }
    require(compared == 1, "the two-slot implementation was compared once");
    for (const auto &reason : unavailable)
      std::cerr << "  " << reason << '\n';
  };
  // Each override also has an ordinary reference outside the class argument.
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "interface-origin-live.gti", R"(
class View {
  int& value;
public:
  View(int& value) : value(value) {}
  int get() { return this.value; }
};
class PairView {
  int& first;
  int& second;
public:
  PairView(int& first, int& second) : first(first), second(second) {}
  int get() { return this.first + this.second; }
};
interface StoreRoot<T> { void store(mut T& out, T input, int& plain) mut; };
interface OtherRoot<U> { void other(mut U& out, U input, int& plain) mut; };
class Both<T, U> : public StoreRoot<T>, public OtherRoot<U> {
public:
  Both() = default;
  void store(mut T& out, T input, int& plain) mut override {}
  void other(mut U& out, U input, int& plain) mut override {}
};
void origin_written<lifetime a>(int&<a> ordinary) {}
int main() {
  int seed = 0;
  origin_written(seed);
  mut Both<View, PairView> concrete{};
  mut StoreRoot<View>& storing = concrete;
  int owner = 41;
  mut View out{seed};
  storing.store(out, View(owner), seed);
  int first = out.get();
  mut OtherRoot<PairView>& other = concrete;
  int transient = 23;
  mut PairView second{seed, seed};
  { other.other(second, PairView(transient, transient), seed); }
  return first + second.get() - 87;
}
)");
  for (const auto &diagnostic : result.diagnostics) {
    require(diagnostic.severity != DiagnosticSeverity::Error,
            "source reaches inspectMir without a frontend refusal");
    if (diagnostic.severity == DiagnosticSeverity::Error)
      std::cerr << "  " << diagnostic.message << '\n';
  }
  require(hooks == 1 && roots == 2 && implementations == 2 && written == 1 &&
              rootParameters.size() == 2 && rootDeclarations.size() == 2,
          "exactly two distinct root instances, both implementations and "
          "written control");
  return static_cast<int>(failures);
}

GTI_UNIT_TEST(region_check_interface_origin_numbering) {
  using namespace lang;
  using Shape = regions::SignatureShape;
  using Place = Shape::InterfaceOccurrence::Place;
  Shape parent;
  parent.interfaceDeclaration = 7;
  parent.interfaceOriginsComplete = true;
  parent.interfaceLanes = {{0, false, false, false, {1}},
                           {1, true, false, true, {0, 1}}};
  parent.interfaceArguments = {{9, 0, 0, 11, false, false},
                               {10, 1, 0, 12, false, false}};
  parent.interfaceOccurrences = {
      {Place::Parameter, 0, 0, 0, regions::boundRegion},
      {Place::Parameter, 1, 0, 1, regions::boundRegion}};
  const auto key = regions::numbering(parent);
  const auto differs = [&](auto edit) {
    auto changed = parent;
    edit(changed);
    return regions::numbering(changed) != key;
  };
  // Both final slots are bound: origin aliasing and occurrence correspondence
  // must still distinguish the rows. Neither can be recovered from final IDs.
  return !(
      differs([](auto &s) { s.interfaceLanes[1].widths = {1, 0}; }) &&
      differs([](auto &s) { s.interfaceLanes[1].held = true; }) &&
      differs([](auto &s) { s.interfaceLanes[1].signature = false; }) &&
      differs([](auto &s) { s.interfaceLanes[1].pack = false; }) &&
      differs([](auto &s) { s.interfaceArguments[1].identity = 11; }) &&
      differs([](auto &s) { s.interfaceOccurrences[0].origin = 1; }) &&
      differs([](auto &s) { s.interfaceArguments[0].parameter = 10; }) &&
      differs([](auto &s) { s.interfaceArguments[0].written = true; }) &&
      differs([](auto &s) { s.interfaceArguments[0].locallyBound = true; }) &&
      differs(
          [](auto &s) { s.interfaceOccurrences[0].place = Place::Result; }) &&
      differs([](auto &s) { s.interfaceOccurrences[0].position = 1; }) &&
      differs([](auto &s) { s.interfaceOriginsComplete = false; }) &&
      differs([](auto &s) { s.interfaceOccurrences.clear(); }));
}

// A borrow-free lane still consumes one parameter between two equal types.
// The infinite loop leaves this compile-only test independent of return
// inference.
GTI_UNIT_TEST(region_check_interface_pack_lanes) {
  using namespace lang;
  using namespace lang::regions;
  using Place = SignatureShape::InterfaceOccurrence::Place;
  unsigned roots = 0, failures = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    types.setReport([&](std::string reason) {
      ++failures;
      std::cerr << reason << '\n';
    });
    for (const auto &method : mir.functionInstances()) {
      if (!method.owner)
        continue;
      const auto *owner = mir.findClassInstance(*method.owner);
      if (!owner || owner->kind != ClassKind::Interface)
        continue;
      const auto *source = hir.findFunctionInstance(method.id);
      if (!source || !source->source)
        continue;
      const auto name = source->source->name().lexeme;
      if (name != "invoke" && name != "inspect")
        continue;
      ++roots;
      const auto *shape = types.signature(
          {SchemeOwner::Kind::Function, method.declaration},
          MirBodyKind::Function, method.id, &owner->type, method.typeArguments,
          method.parameterTypes, &method.returnType);
      if (!shape || !shape->interfaceOriginsComplete) {
        ++failures;
        continue;
      }
      const auto &lanes = shape->interfaceLanes;
      const auto &uses = shape->interfaceOccurrences;
      const auto matches = [&](Place kind, std::size_t param,
                               std::size_t origin) {
        return std::ranges::count_if(uses, [&](const auto &use) {
                 return use.place == kind && use.parameter == param &&
                        use.origin == origin && use.slot == 0;
               }) == 1;
      };
      const auto projection = types.interfaceRelations(method.id);
      InferredRelations expectedRelations;
      if (name == "invoke" && shape->result &&
          shape->result->regions.size() == 1 && shape->parameters.size() == 3 &&
          shape->parameters[0].regions.size() == 1 &&
          shape->parameters[2].regions.size() == 1) {
        for (const auto i : {0, 2})
          expectedRelations.emplace_back(shape->parameters[i].regions[0] - 1,
                                         shape->result->regions[0] - 1);
        std::ranges::sort(expectedRelations);
      }
      if (projection != expectedRelations) {
        std::cerr << "unexpected interface relations for " << name << "\n";
        ++failures;
      }
      if (name == "invoke") {
        if (lanes.size() != 2 || lanes[0].pack || !lanes[1].pack ||
            lanes[0].widths != std::vector<std::size_t>{1} ||
            lanes[1].widths != std::vector<std::size_t>{1, 0, 1} ||
            shape->interfaceArguments.size() != 3 ||
            shape->interfaceArguments[1].identity ==
                shape->interfaceArguments[2].identity ||
            uses.size() != 6 || !matches(Place::Result, 0, 0) ||
            !matches(Place::Parameter, 0, 1) ||
            !matches(Place::Parameter, 2, 2)) {
          ++failures;
          std::cerr << "bad pack mapping " << lanes.size() << " arguments, "
                    << uses.size() << " occurrences\n";
        }
      } else if (lanes.size() != 1 || uses.size() != 2 ||
                 !matches(Place::Parameter, 0, 0) ||
                 std::ranges::any_of(uses, [](const auto &use) {
                   return use.place == Place::Parameter && use.parameter == 1;
                 })) {
        ++failures;
        std::cerr << "written parameter became a generic slot\n";
      }
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "origin-pack.gti", R"(
// A return type and repeated pack types keep separate origin slots; int contributes none.
class View {
  int& value;
public:
  View(int& value) : value(value) {}
  int get() { return this.value; }
};
interface InvokeRoot<R, Args...> { R invoke(Args... args) mut; };
class InvokeModel<R, Args...> : public InvokeRoot<R, Args...> {
public:
  InvokeModel() = default;
  R invoke(Args... args) mut override { while (true) {} }
};
interface NamedRoot<T> {
  void inspect<lifetime a>(T input, int&<a> ordinary) mut;
};
class NamedModel<T> : public NamedRoot<T> {
public:
  NamedModel() = default;
  void inspect<lifetime a>(T input, int&<a> ordinary) mut override {}
};
int main() {
  int owner = 31;
  int ordinary = 7;
  mut NamedModel<View> provider{};
  mut NamedRoot<View>& named = provider;
  named.inspect(View(owner), ordinary);
  int left = 17;
  int right = 23;
  mut InvokeModel<View, View, int, View> concrete{};
  mut InvokeRoot<View, View, int, View>& target = concrete;
  View returned = target.invoke(View(left), 0, View(right));
  return returned.get() - 17;
}

)");
  for (const auto &d : result.diagnostics)
    if (d.severity == DiagnosticSeverity::Error) {
      ++failures;
      std::cerr << d.message << '\n';
    }
  return static_cast<int>(failures + (roots != 2));
}

// A resolved virtual root is discharged only after its signature is available.
GTI_UNIT_TEST(region_check_override_missing_base_signature) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, hooks = 0, compared = 0;
  const auto require = [&](bool ok, const char *what) {
    if (!ok) {
      ++failures;
      std::cerr << "OVERRIDE ROOT FAIL " << what << '\n';
    }
  };
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    ++hooks;
    for (const auto &own : mir.functionInstances()) {
      if (!own.overrideMethod)
        continue;
      for (const auto &base : mir.functionInstances()) {
        if (base.declaration == own.declaration ||
            std::ranges::find(own.virtualRoots, base.declaration) ==
                own.virtualRoots.end())
          continue;
        ++compared;
        const auto *owner =
            base.owner ? mir.findClassInstance(*base.owner) : nullptr;
        require(owner && base.parameterTypes.size() == 1,
                "actual base owner and one parameter are available");
        if (!owner || base.parameterTypes.size() != 1)
          continue;
        TypeTable healthy(mir, schemes);
        const auto ordinary = compareOverride(mir, healthy, own);
        require(ordinary.missing.empty() && ordinary.unsupported.empty() &&
                    !ordinary.verification,
                "healthy hierarchy comparison remains compatible");
        ChangedMethod missing(schemes,
                              {SchemeOwner::Kind::Function, base.declaration});
        missing.replacement().incomplete = "missing base signature";
        TypeTable incomplete(mir, missing);
        // Prime with a real extraction failure for the canonical request.
        const auto *absent = incomplete.signature(
            {SchemeOwner::Kind::Function, base.declaration},
            MirBodyKind::Function, base.id, &owner->type, base.typeArguments,
            base.parameterTypes, &base.returnType);
        require(!absent, "malformed base row is genuinely unavailable");
        if (absent)
          continue;
        const auto unavailable = compareOverride(mir, incomplete, own);
        require(
            !unavailable.verification &&
                std::ranges::find(
                    unavailable.unsupported,
                    "an override without the signature of its base method") !=
                    unavailable.unsupported.end(),
            "missing base signature is explicitly unavailable");
        require(
            std::ranges::find(unavailable.unsupported,
                              "an override without the method it overrides") !=
                unavailable.unsupported.end(),
            "missing base signature does not discharge virtual roots");
      }
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "override-missing-base-signature.gti",
      R"(
interface Base { int get(int value); };
struct Impl : public Base { Impl() = default; int get(int value) override { return value; } };
int send(Base& value) { return value.get(2); }
int main() { Impl value{}; return send(value); }
)");
  for (const auto &d : result.diagnostics)
    require(d.severity != DiagnosticSeverity::Error,
            "well-formed hierarchy frontend");
  require(hooks == 1 && compared == 1, "one actual inherited method compared");
  return static_cast<int>(failures);
}

// A populated signature is not proof when constructing it reported failure.
GTI_UNIT_TEST(region_check_dispatch_standalone_signature_failure) {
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
    const MirFunctionInstance *target = nullptr;
    for (const auto &method : mir.functionInstances()) {
      if (!method.virtualMethod || method.pureVirtual)
        continue;
      require(!target, "exactly one concrete virtual method");
      target = &method;
    }
    require(target && target->owner && !target->overrideMethod,
            "real standalone virtual method without override path");
    if (!target || !target->owner)
      return;
    const auto *owner = mir.findClassInstance(*target->owner);
    require(owner && owner->bases.empty(), "standalone owner has no bases");
    if (!owner)
      return;
    const SchemeOwner declaration{SchemeOwner::Kind::Function,
                                  target->declaration};
    const DispatchContracts verified{{target->id, {}}};
    const auto lookup = [&](TypeTable &types) {
      return types.signature(declaration, MirBodyKind::Function, target->id,
                             &owner->type, target->typeArguments,
                             target->parameterTypes, &target->returnType);
    };
    const auto restored = [&](TypeTable &types,
                              std::vector<std::string> &reports) {
      const auto before = reports.size();
      types.defect("dispatch fixture callback marker");
      require(reports.size() == before + 1 &&
                  reports.back().find("dispatch fixture callback marker") !=
                      std::string::npos,
              "helper restores caller's TypeTable reporting callback");
    };
    {
      TypeTable clean(mir, schemes);
      std::vector<std::string> reports;
      clean.setReport(
          [&](std::string reason) { reports.push_back(std::move(reason)); });
      const auto first = projectDispatchRequirements(hir, mir, clean, verified);
      const auto second =
          projectDispatchRequirements(hir, mir, clean, verified);
      require(first && *first == verified && second == first && reports.empty(),
              "clean standalone signature works cold and warm");
      restored(clean, reports);
    }
    for (const bool prime : {false, true}) {
      ChangedMethod broken(schemes, declaration);
      auto &scheme = broken.replacement();
      const auto bound = static_cast<SchemeRegion>(scheme.regions.size());
      scheme.regions.push_back({.kind = SchemeRegionKind::Bound, .name = {}});
      scheme.declared.push_back({bound, staticSchemeRegion});
      TypeTable damaged(mir, broken);
      std::vector<std::string> reports;
      damaged.setReport(
          [&](std::string reason) { reports.push_back(std::move(reason)); });
      if (prime) {
        const auto *shape = lookup(damaged);
        require(shape && !reports.empty(),
                "warm setup caches populated shape with a reported failure");
        reports.clear();
      }
      require(!projectDispatchRequirements(hir, mir, damaged, verified),
              prime ? "warm failed shape is refused"
                    : "cold failed shape is refused");
      // Direct lookup establishes that refusal was not just an absent shape.
      reports.clear();
      const auto *shape = lookup(damaged);
      require(shape && !reports.empty() &&
                  std::ranges::any_of(
                      reports,
                      [](const std::string &reason) {
                        return reason.find("a relation between a lifetime") !=
                               std::string::npos;
                      }),
              "damaged shape stays populated and replays its binder failure");
      require(!projectDispatchRequirements(hir, mir, damaged, verified),
              "repeated projection cannot turn cached failure into success");
      restored(damaged, reports);
    }
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "dispatch-standalone-failure.gti", R"(
class Alone {
public:
  Alone() {}
  virtual int get(int& value) { return value; }
};
int main() { Alone object{}; int value=7; return object.get(value); }
)");
  for (const auto &diagnostic : result.diagnostics)
    require(diagnostic.severity != DiagnosticSeverity::Error,
            diagnostic.message.c_str());
  require(result.mirValid && inspected == 1,
          "one real standalone virtual fixture");
  return static_cast<int>(failures);
}

GTI_UNIT_TEST(region_check_private_receiver_rejects_external_nested_bound) {
  using namespace lang;
  using namespace lang::regions;
  unsigned failures = 0, inspected = 0, ordinaryErrors = 0, controls = 0;
  const auto require = [&](bool ok, const char *why) {
    if (!ok) {
      ++failures;
      std::cerr << why << '\n';
    }
  };
  FrontendOptions options;
  // This exact captured fixture has two ordinary S2017 reports; do not
  // silently permit any additional diagnostic category to reach inspection.
  options.overlook = [&](const Diagnostic &d) {
    if (d.code != "GTI-S2017")
      return false;
    return true;
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &mir) {
    ++inspected;
    TypeTable ordinary(mir, schemes);
    for (const auto &method : mir.functionInstances()) {
      if (!method.overrideMethod || method.pureVirtual || !method.owner)
        continue;
      const auto *owner = mir.findClassInstance(*method.owner);
      if (!owner)
        continue;
      const SchemeOwner declaration{SchemeOwner::Kind::Function,
                                    method.declaration};
      const auto lookup = [&](TypeTable &types) {
        return types.signature(declaration, MirBodyKind::Function, method.id,
                               &owner->type, method.typeArguments,
                               method.parameterTypes, &method.returnType);
      };
      const auto *plain = lookup(ordinary);
      if (!plain || plain->privateReceiverBinders.empty())
        continue;
      ++controls;
      const InferredRelations none;
      const auto good =
          projectOverrideRequirements(mir, ordinary, method, none);
      require(good && projectOverrideRequirements(mir, ordinary, method,
                                                  none) == good,
              "ordinary captured evidence projects repeatedly");
      for (const bool prime : {false, true}) {
        ChangedMethod changed(schemes, declaration);
        unsigned edited = 0;
        changed.editFresh = [&](const SemanticType &actual, RegionTypes &copy) {
          if (actual != owner->type)
            return;
          std::function<void(RegionType &)> visit = [&](RegionType &type) {
            // The returned fresh RegionType owns this Description by value.
            // Mutating the test-local copy never alters provider-owned schemes.
            auto &description = const_cast<RegionBinder::Description &>(
                type.binder.printable());
            if (!description.regions.empty()) {
              const auto q = description.regions.front();
              require(q != staticSchemeRegion,
                      "selected actual bound identity");
              description.bounds.push_back({q, staticSchemeRegion});
              ++edited;
            }
            for (auto &argument : type.arguments)
              visit(argument);
          };
          for (auto &type : copy.types)
            visit(type);
        };
        TypeTable damaged(mir, changed);
        std::vector<std::string> reported;
        damaged.setReport(
            [&](std::string why) { reported.push_back(std::move(why)); });
        if (prime)
          (void)lookup(damaged);
        require(
            !projectOverrideRequirements(mir, damaged, method, none),
            "nested binder connected to static cannot prove private receiver");
        require(edited > 0,
                "negative must actually mutate a fresh nested binder");
        require(!projectOverrideRequirements(mir, damaged, method, none),
                "cached damaged receiver also refuses");
        const auto *shape = lookup(damaged);
        require(
            !shape || shape->privateReceiverBinders.empty(),
            "external bound must not retain closed private-binder evidence");
      }
      require(projectOverrideRequirements(mir, ordinary, method, none) == good,
              "ordinary provider and its cached evidence remain unchanged");
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "captured-nested-bound.gti",
      R"fixture(// #1092: The owner outlives both lists.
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
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics) {
    if (diagnostic.severity == DiagnosticSeverity::Error)
      ++ordinaryErrors;
    require(diagnostic.severity != DiagnosticSeverity::Error ||
                diagnostic.code == "GTI-S2017",
            "no unexpected ordinary diagnostic");
  }
  require(ordinaryErrors == 2,
          "exactly the two expected captured-fixture S2017 diagnostics");
  require(inspected == 1 && controls == 1,
          "verified captured fixture contains an ordinary private receiver "
          "control");
  return static_cast<int>(failures);
}
