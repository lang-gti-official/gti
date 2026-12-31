// Reasons that the check once dropped: whoever got the answer did not read why
// it was not complete.
#include "../../src/compiler/mir_invocation_queries.h"
#include "../../src/compiler/regions/globals.h"
#include "../../src/compiler/regions/types.h"
#include "region_forged.h"

namespace {

using namespace region_forged;
using Kind = SemanticType::Kind;

// `p` takes a callable. Its signature binds the lifetime of that callable's
// argument, and the changed one names `static` there.
GTI_UNIT_TEST(region_dropped_reason_of_a_pointer_call) {
  return forged("a call through a function pointer: ",
                R"(
import std.functional;
int through(std::function_ptr<int(std::function_ptr<int(int&)>)> p,
            std::function_ptr<int(int&)> q) {
  return p(q);
}
int apply(std::function_ptr<int(int&)> q) { int k = 0; return q(k); }
int read(int& n) { return n; }
int main() {
  std::function_ptr<int(std::function_ptr<int(int&)>)> p{apply};
  std::function_ptr<int(int&)> q{read};
  return through(p, q);
}
)",
                [](Facts &facts) {
                  facts.schemes.instance = [&](const SemanticType &type,
                                               RegionTypes &result) {
                    if (type.kind != Kind::FunctionSignature ||
                        type.arguments.size() != 2 ||
                        type.arguments[1].kind != Kind::Class)
                      return;
                    result.types.front()
                        .arguments[1]
                        .arguments.front()
                        .arguments[1]
                        .regions.front() = staticSchemeRegion;
                    ++facts.changes;
                  };
                });
}

// `Under` writes the lifetime of its base, and nothing writes it at the call.
const std::string inherited = R"(
class Other<lifetime a> {
public:
  static int put(int&<a> x) { return x; }
};
class Keep<lifetime a> {
public:
  static int put(int&<a> x) { return x; }
};
class Under : public Keep<static> {};
int use(int& k) { return Under::put(k); }
int main() { int k = 0; return use(k); }
)";

// The schemes say that `Under` derives from `Other`, so its lifetimes cannot be
// those of the method.
GTI_UNIT_TEST(region_dropped_other_base_of_a_static_method) {
  return inspected(inherited, [](RegionSchemeProvider &schemes,
                                 const HirProgram &hir, const MirProgram &mir) {
    Schemes own(schemes);
    int changes = 0;
    own.scheme = [&](const SchemeOwner &owner, RegionScheme &scheme) {
      if (owner.kind != SchemeOwner::Kind::Class)
        return;
      for (SchemeMember &member : scheme.members)
        if (member.kind == SchemeMember::Kind::Base) {
          --member.type.erased.classId;
          ++changes;
        }
    };
    const bool noticed = unproven(checkRegions(hir, mir, own),
                                  "a static call through a class that does not "
                                  "show the method's");
    if (!noticed)
      std::cerr << "the other base was not noticed\n";
    return (changes == 1 ? 0 : 1) + (noticed ? 0 : 1);
  });
}

// One answer has no lifetimes, and the same question gets them the next time.
// No consistent provider does that; the check must not accept the call even so.
GTI_UNIT_TEST(region_dropped_owner_of_a_static_method) {
  return inspected(inherited, [](RegionSchemeProvider &schemes,
                                 const HirProgram &hir, const MirProgram &mir) {
    int failures = 0;
    for (int target = 0;; ++target) {
      Schemes own(schemes);
      int asked = 0;
      own.substituted = [&](RegionTypes &result) {
        if (asked++ == target)
          result.incomplete = ": forged";
      };
      const bool noticed = !accepted(checkRegions(hir, mir, own));
      if (!noticed) {
        ++failures;
        std::cerr << "answer " << target << " was not noticed\n";
      }
      if (asked <= target)
        return failures + (target == 0 ? 1 : 0);
    }
  });
}

// The declarations of an atomic load differ in the memory order only, so each
// fits the call. Whichever has no lifetimes, the call can mean it.
GTI_UNIT_TEST(region_dropped_declaration_of_an_operation) {
  return inspected(
      R"(
import std.thread;
import std.atomic;
int main() { std::atomic<int> a{1}; return a.load() - 1; }
)",
      [](RegionSchemeProvider &schemes, const HirProgram &hir,
         const MirProgram &mir) {
        int failures = accepted(checkRegions(hir, mir, schemes)) ? 0 : 1;
        const auto all =
            schemes.intrinsicDeclarations(IntrinsicKind::AtomicLoad);
        for (const SchemeOwner &one : all) {
          Schemes own(schemes);
          own.scheme = [&](const SchemeOwner &owner, RegionScheme &scheme) {
            if (owner.kind == one.kind && owner.id == one.id)
              scheme = RegionScheme{.owner = owner, .incomplete = "forged"};
          };
          if (unproven(checkRegions(hir, mir, own),
                       "a declaration without lifetimes: forged"))
            continue;
          ++failures;
          std::cerr << "declaration " << one.id << " was not noticed\n";
        }
        return failures + (all.size() > 1 ? 0 : 1);
      });
}

// An editor looks at one file, so the program has no instance of a class that
// only another module declares and a static call names. The lifetime that the
// class writes for its base counts even so.
GTI_UNIT_TEST(region_static_call_through_a_class_of_another_module) {
  const auto root = std::filesystem::current_path() / "static-call-fixture";
  const auto keeper = root / "keeper.gti";
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const SourceOwnerDescriptor owner{.identity = "test",
                                    .name = "test",
                                    .packageRoot = root,
                                    .sourceRoot = root,
                                    .modules = {{"keeper", keeper}}};
  FrontendOptions options;
  options.lowerEntryUnitOnly = true;
  options.borrowCheck.enforce = true;
  const auto valid = [&](const std::string &main) {
    const auto result = Frontend(options).analyze(
        root / "main.gti", "import keeper;\n" + main, {library / "prelude.gti"},
        {{keeper.string(), R"(
export module keeper;
export class Keep<lifetime a> {
public:
  static int put(int&<a> value) { return value; }
};
export class Under : public Keep<static> {};
)"}},
        {library}, {owner});
    for (const Diagnostic &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ' ' << diagnostic.message << '\n';
    return result.mirValid;
  };
  const bool good =
      valid("int one = 1;\nint main() { return Under::put(one) - 1; }\n");
  const bool bad =
      valid("int main() { int k = 1; return Under::put(k) - 1; }\n");
  if (!good)
    std::cerr << "a reference to a global was refused\n";
  if (bad)
    std::cerr << "a reference to a local was accepted\n";
  return (good ? 0 : 1) + (bad ? 1 : 0);
}

} // namespace

// The compiler can leave out a class that the program only names. What the
// check then does not know is no "no". Each case takes away the instance of a
// class, or an enum, that the program has.
namespace {
void withoutClass(Facts &facts, std::string_view name) {
  if (const MirClassInstance *one = classOf(facts, name)) {
    const_cast<MirClassInstance *>(one)->type = SemanticType::Unknown;
    ++facts.changes;
  }
}

} // namespace

GTI_UNIT_TEST(region_missing_class_of_a_field) {
  return forged("a field that its class does not have", R"(
class Keep { public: mut int n; Keep(int n) : n(n) {} };
int main() { mut Keep keep{1}; keep.n = 2; return keep.n - 2; }
)",
                [](Facts &facts) { withoutClass(facts, "Keep"); });
}

GTI_UNIT_TEST(region_missing_class_behind_an_owner) {
  // Another class may stand behind it, whose destructor uses what it holds.
  return inspected(R"(
import std.memory;
class Step { public: Step() {} };
int main() { std::unique_ptr<Step> one = std::make_unique<Step>(); return 0; }
)",
                   [](RegionSchemeProvider &schemes, const HirProgram &hir,
                      const MirProgram &mir) {
                     MirProgram changed = mir;
                     Schemes own(schemes);
                     Facts facts{hir, changed, own};
                     const MirClassInstance *step = classOf(facts, "Step");
                     if (!step)
                       return 1;
                     const auto owner = SemanticType::uniqueOwnerOf(step->type);
                     regions::TypeTable all(mir, schemes);
                     withoutClass(facts, "Step");
                     regions::TypeTable without(changed, schemes);
                     return (all.writingParts(owner).empty() ? 0 : 1) +
                            (without.writingParts(owner).empty() ? 1 : 0);
                   });
}

GTI_UNIT_TEST(region_missing_class_given_to_c) {
  // It could hold a function that C then calls.
  return inspected(R"(
[[c_abi]] struct Table { int n; };
extern "C" { void install(const Table* table); }
void give(Table table) { unsafe { install(&table); } }
int main() { return 0; }
)",
                   [](RegionSchemeProvider &schemes, const HirProgram &hir,
                      const MirProgram &mir) {
                     const auto known = [&](const MirProgram &program) {
                       mir_detail::MirInvocationQueries queries(program);
                       bool all = true;
                       for (const auto &one : program.functionInstances())
                         if (!one.parameterTypes.empty() &&
                             one.parameterTypes[0].kind == Kind::Class)
                           for (const auto &call :
                                regions::bodyGlobalInvocations(
                                    one.body, hir, program, queries))
                             all &= !call.direct.accesses.chosenElsewhere;
                       return all;
                     };
                     MirProgram changed = mir;
                     Schemes own(schemes);
                     Facts facts{hir, changed, own};
                     withoutClass(facts, "Table");
                     return (known(mir) ? 0 : 1) + (known(changed) ? 1 : 0);
                   });
}

GTI_UNIT_TEST(region_missing_enum_of_a_result) {
  // It could hold a function pointer that nothing in the program made.
  return inspected(
      R"(
import std.functional;
enum class Color { Red, Green };
Color pick() { return Color::Red; }
void bump(int n) { }
int main() {
  std::function_ptr<void(int)> p{bump};
  p(1);
  return pick() == Color::Red ? 0 : 1;
}
)",
      [](RegionSchemeProvider &, const HirProgram &hir, const MirProgram &mir) {
        MirProgram changed = mir;
        int changes = 0;
        // As one of a library that is compiled already.
        for (const auto &one : changed.functionInstances())
          if (one.returnType.kind == Kind::Enum && ++changes)
            const_cast<MirFunctionInstance &>(one).definitionKind =
                MirDefinitionKind::Declaration;
        const bool before = regions::ClosedCalls(hir, changed).closed();
        for (const auto &one : changed.integralEnums())
          const_cast<MirIntegralEnum &>(one).type = SemanticType::Unknown;
        const bool after = regions::ClosedCalls(hir, changed).closed();
        if (changes != 0 && before && !after)
          return 0;
        std::cerr << changes << ' ' << before << ' ' << after << '\n';
        return 1;
      });
}

GTI_UNIT_TEST(region_missing_class_that_is_destroyed) {
  // It could be storage that destroys what is in it.
  return inspected(R"(
[[unsafe_drop_unobserved]] class Silent {
public:
  Silent() {}
  ~Silent() {}
};
int main() { Silent one{}; return 0; }
)",
                   [](RegionSchemeProvider &schemes, const HirProgram &hir,
                      const MirProgram &mir) {
                     MirProgram changed = mir;
                     Schemes own(schemes);
                     Facts facts{hir, changed, own};
                     const MirClassInstance *silent = classOf(facts, "Silent");
                     if (!silent)
                       return 1;
                     const SemanticType type = silent->type;
                     const auto reasons = [&](const MirProgram &program) {
                       int count = 0;
                       regions::TypeTable types(program, schemes);
                       types.setReport([&](const std::string &reason) {
                         count += reason.contains("without its instance");
                       });
                       (void)types.writingParts(type);
                       return count;
                     };
                     const int before = reasons(mir);
                     withoutClass(facts, "Silent");
                     const int after = reasons(changed);
                     return (before == 0 ? 0 : 1) + (after != 0 ? 0 : 1);
                   });
}
