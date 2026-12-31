// Guards of the borrow check (RFC 0021) for what the compiler does not make
// today: each case changes a real program, and the check has to notice.
#include "../../src/compiler/regions/globals.h"
#include "../../src/compiler/regions/written.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/mir_effects.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>

namespace {
using namespace lang;
using namespace lang::regions;

using Inspect = std::function<int(RegionSchemeProvider &, const HirProgram &,
                                  const MirProgram &)>;

// The number of failures of `inspect`, or one if nothing was lowered.
int inspect(const std::string &source, const Inspect &inspect) {
  FrontendOptions options;
  int failures = 1;
  options.inspectionOnly = true;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    failures = inspect(schemes, hir, mir);
  };
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const auto result = Frontend(options).analyze(
      "made-up.gti", source, {library / "prelude.gti"}, {}, {library});
  for (const Diagnostic &diagnostic : result.diagnostics)
    std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
  return failures;
}

const HirFunctionInstance *function(const HirProgram &hir,
                                    std::string_view name) {
  for (const HirFunctionInstance &one : hir.functionInstances())
    if (one.source && one.source->name().lexeme == name)
      return &one;
  return nullptr;
}

// Whether a body of this kind has a reason with this text.
bool unproven(const RegionCheckReport &report, MirBodyKind kind,
              std::string_view text) {
  return std::ranges::any_of(report.bodies, [&](const RegionBodyReport &body) {
    return body.address.kind == kind &&
           std::ranges::any_of(body.unsupported, [&](const auto &reason) {
             return reason.first.contains(text);
           });
  });
}

int expect(bool value, std::string_view what) {
  if (!value)
    std::cerr << what << '\n';
  return value ? 0 : 1;
}
} // namespace

// A borrowed temporary needs an end, or nothing would stop its last use.
GTI_UNIT_TEST(region_made_up_temporary_without_an_end) {
  constexpr std::string_view reason = "a temporary whose end is not known";
  return inspect(
      R"(int two() { return 2; }
int read(int& x) { return x; }
int main() { return read(two()) - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        const auto *main = function(hir, "main");
        if (!main)
          return 1;
        for (const MirFunctionInstance &one : changed.functionInstances())
          if (one.id == main->id)
            for (MirBlock &block : const_cast<MirBody &>(one.body).blocks)
              for (MirInstruction &instruction : block.instructions)
                instruction.fullExpressionEnd = 0;
        return expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Function, reason),
                      "the real program has no end") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Function, reason),
                      "a missing end was not noticed");
      });
}

// An initializer that uses a value which its body does not have is not known as
// a whole. What it writes is not judged then.
GTI_UNIT_TEST(region_made_up_initializer_with_a_missing_value) {
  constexpr std::string_view reason = "a lifetime written in the body";
  return inspect(
      R"(class View<lifetime a> { public: int&<a> n; View(int&<a> n) : n(n) {} };
int number = 2;
int kept = View<static>(number).n;
int main() { return kept - 2; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        int failures = expect(!unproven(checkRegions(hir, mir, schemes),
                                        MirBodyKind::Module, reason),
                              "the real initializer is not judged");
        auto &values = const_cast<std::vector<HirValue> &>(hir.module().values);
        for (HirValue &value : values)
          value.sequencedInputs.push_back(values.size() + 100);
        return failures + expect(unproven(checkRegions(hir, mir, schemes),
                                          MirBodyKind::Module, reason),
                                 "a missing value was not noticed");
      });
}

// Destroying an owner of an unknown class runs nobody knows what.
GTI_UNIT_TEST(region_made_up_class_without_a_cleanup) {
  return inspect(
      R"(import std.memory;
interface Base { int id(); };
class Derived : public Base {
public:
  Derived() {}
  ~Derived() {}
  int id() override { return 2; }
};
int main() {
  std::unique_ptr<Base> one =
      std::upcast_unique<Base, Derived>(std::make_unique<Derived>());
  return one->id() - 2;
}
)",
      [&](RegionSchemeProvider &, const HirProgram &hir,
          const MirProgram &mir) {
        const auto named = [&](const MirProgram &program,
                               std::string_view name) {
          return std::ranges::find_if(
              program.classInstances(), [&](const auto &one) {
                const auto &type = hir.classInstances()[one.id - 1];
                return type.source && type.source->name().lexeme == name;
              });
        };
        MirProgram changed = mir;
        const auto base = named(mir, "Base");
        const auto derived = named(changed, "Derived");
        if (base == mir.classInstances().end() ||
            derived == changed.classInstances().end())
          return expect(false, "no classes");
        const auto owner =
            mirUniqueCleanupType(mir, SemanticType::uniqueOwnerOf(base->type));
        if (!owner)
          return expect(false, "no cleanup of the owner");
        // An owner of nothing that its type names.
        const_cast<MirClassInstance &>(*derived).compilerCapability =
            CompilerCapabilityTypeKind::SharedOwner;
        return expect(ClosedCalls(hir, mir).destructors(*owner) != std::nullopt,
                      "the real destructors are not known") +
               expect(!ClosedCalls(hir, changed).destructors(*owner),
                      "a missing cleanup was not noticed");
      });
}

// A closure that no body makes has to be in the initializer of a `thread_local`
// or it has no text to search.
GTI_UNIT_TEST(region_made_up_closure_without_a_maker) {
  constexpr std::string_view reason = "a closure without the body around it";
  return inspect(
      R"(int main() {
  auto two = [](int x) -> int { return x + 1; };
  return two(1) - 2;
}
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        MirProgram changed = mir;
        for (const MirFunctionInstance &one : changed.functionInstances())
          for (MirBlock &block : const_cast<MirBody &>(one.body).blocks)
            for (MirInstruction &instruction : block.instructions)
              instruction.lambdaTarget.reset();
        return expect(!unproven(checkRegions(hir, mir, schemes),
                                MirBodyKind::Lambda, reason),
                      "the real closure has no body around it") +
               expect(unproven(checkRegions(hir, changed, schemes),
                               MirBodyKind::Lambda, reason),
                      "a closure without a maker was not noticed");
      });
}

// The name of a static member can be that of something harmless. The class
// before the `::` has lifetimes all the same.
GTI_UNIT_TEST(region_made_up_member_of_a_class_with_lifetimes) {
  return inspect(
      R"(class many { public: many() {} };
class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  static int many() { return 2; }
};
class Plain { public: Plain() {} static int many() { return 2; } };
int shown() { return View::many(); }
int plain() { return Plain::many(); }
int main() { return shown() - plain(); }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        const auto *shown = function(hir, "shown");
        const auto *plain = function(hir, "plain");
        if (!shown || !plain)
          return expect(false, "no functions");
        const WrittenTypes types(schemes.declarations(), hir, mir.target());
        // Nothing is known to be harmless in advance.
        const auto reason =
            types.reason(shown->source, nullptr, shown->body, {});
        const auto none = types.reason(plain->source, nullptr, plain->body, {});
        return expect(reason && reason->contains("a member of View"),
                      reason.value_or("a member was not noticed")) +
               expect(!none, none.value_or(""));
      });
}

// Only a variable or a field that is called has a name that is no type.
GTI_UNIT_TEST(region_made_up_called_value) {
  return inspect(
      R"(import std.functional;
class Twice<std::copy_constructible F> {
  F call;
public:
  Twice(F call) : call(call) {}
  int again(int x) { return call(call(x)); }
};
int run<std::copy_constructible F>(F call) { Twice<F> two{call}; return two.again(1); }
int main() { return run([](int x) -> int { return x + 1; }) - 3; }
)",
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &) {
        const auto *run = function(hir, "again");
        if (!run)
          return expect(false, "no function");
        // How many of the called names are known to be no type.
        const auto known = [&](const HirBody &body) {
          const auto writes =
              findWrites(body, {SchemeOwner::Kind::Function, run->declaration},
                         hir, schemes);
          int count = 0;
          for (const HirValue &value : body.values)
            if (const auto *call = exprAs<Call>(value.source))
              count += writes.judged.contains(call->callee().get());
          return count;
        };
        HirBody changed = run->body;
        for (HirValue &value : changed.values)
          if (value.kind == HirValueKind::Variable ||
              value.kind == HirValueKind::MemberAccess)
            value.info.category = ValueCategory::Value;
        std::cerr << known(run->body) << " and " << known(changed)
                  << " names\n";
        return expect(known(run->body) == 2,
                      "a called field is taken for a type") +
               expect(known(changed) == 0,
                      "a called value that is no place is taken for a field");
      });
}

// Each `_` beside a written lifetime is one of its own. Two globals must not
// get one between them.
GTI_UNIT_TEST(region_made_up_lifetimes_of_two_initializers) {
  // The lifetimes in the constraints of the module with this many globals.
  const auto regions = [](int globals) {
    std::string source = R"(int number = 2;
class Two<lifetime a, lifetime b> {
public:
  int&<a> m;
  int&<b> n;
  Two(int&<a> m, int&<b> n) : m(m), n(n) {}
};
)";
    for (int i = 0; i < globals; ++i)
      source += "int kept" + std::to_string(i) +
                " = Two<_, static>(number, number).m;\n";
    source += "int main() { return 0; }\n";
    int count = 0;
    inspect(source, [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                        const MirProgram &mir) {
      for (const RegionBodyReport &body :
           checkRegions(hir, mir, schemes).bodies)
        if (body.address.kind == MirBodyKind::Module &&
            body.verdict == RegionVerdict::Accepted)
          count = static_cast<int>(body.regions);
      return 0;
    });
    return count;
  };
  const int none = regions(0), one = regions(1), two = regions(2);
  std::cerr << none << ' ' << one << ' ' << two << " lifetimes\n";
  return expect(one > none && two - one == one - none,
                "the second global shares a lifetime with the first");
}
