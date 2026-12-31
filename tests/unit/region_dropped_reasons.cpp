// Reasons that the check once dropped: whoever got the answer did not read why
// it was not complete.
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

} // namespace
