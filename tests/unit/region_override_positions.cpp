// An unavailable base signature cannot discharge a virtual root.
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
        TypeTable incomplete(mir, schemes);
        // Deliberately cache an unavailable signature with malformed parameter
        // inventory, then exercise the actual hierarchy lookup of that row.
        const auto *absent = incomplete.signature(
            {SchemeOwner::Kind::Function, base.declaration},
            MirBodyKind::Function, base.id, &owner->type, base.typeArguments,
            {}, &base.returnType);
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

// A concrete implementation hidden behind a declaration needs body evidence.
GTI_UNIT_TEST(region_check_override_omitted_target) {
  using namespace lang;
  unsigned failures = 0, targets = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    const auto expect = [&](const HirProgram &source, const MirProgram &program,
                            RegionVerdict expected) {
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
