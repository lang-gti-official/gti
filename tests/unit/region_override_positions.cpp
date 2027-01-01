// Override comparisons must establish the source of each receiver lifetime
// before indexing it.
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
#include <map>
#include <set>
#include <string>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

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
    // Without its guard, the comparison reads far outside of an array. That
    // has to be a failure of this case and not the end of the process.
    const auto refusedApart = [&](TypeTable &types, const SignatureShape &own,
                                  const SignatureShape &base,
                                  const Typed &inner) {
#if defined(_WIN32)
      return refused(compareOverrideShapes(types, own, base, inner));
#else
      const pid_t child = fork();
      if (child == 0)
        _exit(refused(compareOverrideShapes(types, own, base, inner)) ? 0 : 1);
      int status = 0;
      return child > 0 && waitpid(child, &status, 0) == child &&
             WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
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
      require(refusedApart(types, own, shape, inner),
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

GTI_UNIT_TEST(region_check_captured_override_bound_receiver) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  using namespace lang;
  unsigned failures = 0, hooks = 0;
  const auto require = [&](bool ok, const char *what) {
    if (!ok) {
      ++failures;
      std::cerr << "CAPTURED OVERRIDE FAIL " << what << '\n';
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  for (const bool ownerInside : {false, true}) {
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      ++hooks;
      const auto report = checkRegions(hir, mir, schemes, true);
      require(regionInternalErrors(report).empty(),
              "no invalid solver problem");
      unsigned guarded = 0, main = 0;
      for (const auto &body : report.bodies) {
        // The lifetimes that the captured callback takes are part of the
        // model's own type. Its base has the same ones.
        if (body.name == "mut_move_function_model::invoke") {
          require(body.verdict == RegionVerdict::Accepted,
                  "quantified captured receiver is compared");
          ++guarded;
        }
        if (body.name == "main") {
          ++main;
          // What the callback does to its arguments still reaches the caller.
          require(body.verdict == (ownerInside ? RegionVerdict::Rejected
                                               : RegionVerdict::Accepted),
                  "the caller learns that the call ties its arguments");
        }
      }
      require(guarded == 1 && main == 1,
              "actual offending model and caller are both inspected");
    };
    const std::string source = std::string(R"(
import std.functional;
import std.string;
import std.utility;
import std.vector;
extern "C" { void free(void* p); }
using List = std::vector<std::string_view>;
int main() {
  std::function<int(mut List&,mut List&)> first{[](mut List& a,mut List& b)->int { a.swap(b); unsafe { free(nullptr); } return 1; }};
  mut std::move_only_function<int(mut List&,mut List&) mut> call{[first=std::move(first)](mut List& a,mut List& b)->int { return first(a,b); }};
)") + (ownerInside ? "" : "  std::string owner{\"text\"};\n") +
                               R"(
  mut List out{};
  {
)" + (ownerInside ? "    std::string owner{\"text\"};\n" : "") +
                               R"(
    mut List in{};
    in.push_back(owner.view());
    int done = call(out,in);
  }
  return out[0u64] == "text" ? 0 : 1;
}
)";
    const auto result = Frontend(options).analyze(
        std::filesystem::current_path() /
            (ownerInside ? "captured-ended.gti" : "captured-live.gti"),
        source, {root / "prelude.gti"}, {}, {root});
    unsigned errors = 0;
    for (const auto &d : result.diagnostics)
      if (d.severity == DiagnosticSeverity::Error) {
        ++errors;
        require(d.code == "GTI-S2017", "only original ordinary refusal code");
      }
    require(errors == 2, "both original ordinary call refusals retained");
  }
  require(hooks == 2, "both captured lifetime twins inspected normally");
  return static_cast<int>(failures);
}
