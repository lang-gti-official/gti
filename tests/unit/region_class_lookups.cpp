// A cold type lookup without a selected consumer must still describe the
// exact class hierarchy consulted by each later user of the cached answer.
#include "../../src/compiler/regions/types.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>

using namespace lang;

namespace {
const std::string declarations = R"(
import std.functional;
import std.memory;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
interface Call<A> { int call(A x); };
class Simple<R(A)> {
public:
  std::unique_ptr<Call<A>> slot;
  Simple() {}
};
class Indirect<A> : public Call<A> {
  mut std::function_ptr<int(A)>* at = nullptr;
public:
  Indirect() {}
  int call(A x) override { return 1; }
};
)";
} // namespace

GTI_UNIT_TEST(region_check_class_lookups) {
  using Table = regions::TypeTable;
  using Key = Table::BodyKey;
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  FrontendOptions options;
  bool checked = false;
  RegionCheckReport observed;
  Key owner{};
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    HirClassInstanceId base = 0, child = 0;
    const SemanticType *carrier = nullptr;
    for (const auto &instance : hir.classInstances()) {
      if (!instance.source)
        continue;
      const auto &name = instance.source->name().lexeme;
      if (name == "Simple")
        carrier = &instance.type;
      if (name == "Call")
        base = instance.id;
      if (name == "Indirect")
        child = instance.id;
    }
    if (!base || !child || !carrier)
      return;
    Table table(mir, schemes, true);
    regions::Typed typed{.type = *carrier};
    typed.regions.resize(table.slots(*carrier), 1);
    const auto flow = [&] {
      return table.flows(
          typed, typed, [](auto, auto) {}, [](auto, auto, auto) {});
    };
    if (typed.regions.empty() || !flow() || !table.classQueries().empty())
      return;
    const Key first{MirBodyKind::Function, 1};
    const Key second{MirBodyKind::Function, 2};
    for (const auto &key : {first, second, first}) {
      table.observeClasses(key);
      if (!flow())
        return;
    }
    table.observeClasses({MirBodyKind::Function, 3});
    auto result = table.classQueries();
    if (result.size() != 2)
      return;
    for (const auto &key : {first, second}) {
      if (!result.contains(key) || result.at(key).incomplete)
        return;
      const auto &local = result.at(key).local;
      if (!local.contains(base) || local.at(base).size() != 1 ||
          !local.at(base).contains(child) || !local.contains(child) ||
          !local.at(child).empty())
        return;
    }
    for (const auto &function : hir.functionInstances())
      if (function.source && function.source->name().lexeme == "main")
        owner = {MirBodyKind::Function, function.id};
    if (!owner.second)
      return;
    observed.classQueries = result;
    observed.classQueries[first].local[base].insert(0);
    settleRegionBodies(hir, mir, schemes, observed);
    const auto &bad = observed.classQueries.at(first);
    const auto &good = observed.classQueries.at(second);
    checked = bad.incomplete && bad.named.empty() && bad.local.empty() &&
              !good.incomplete && good.named.size() == 2 && good.local.empty();
    auto retained = good;
    observed.classQueries.clear();
    observed.classQueries.emplace(owner, std::move(retained));
  };
  auto built = Frontend(options).analyze(
      std::filesystem::current_path() / "classes.gti", declarations + R"(
int main() {
  Simple<int(V<_>)> value{};
  Indirect<V<_>> other{};
  return 0;
}
)",
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : built.diagnostics)
    std::cerr << diagnostic.code << " " << diagnostic.message << '\n';
  if (!checked || !gti_test::accepted(built))
    return 1;
  auto &names = observed.classQueries.at(owner).named;
  const auto verify = [&](bool incomplete, const char *what) {
    const auto log =
        recordRegionRows(built, observed, false, RegionRecordMode::CompareOnly);
    if (log.find("region-check classes: main (") != std::string::npos &&
        (log.find(" incomplete") != std::string::npos) == incomplete &&
        log.find("region-check record:") == std::string::npos)
      return true;
    std::cerr << what << ": " << log;
    return false;
  };
  if (!verify(false, "current hierarchy"))
    return 1;
  for (auto &[name, derived] : names) {
    if (derived.empty())
      continue;
    const auto saved = derived;
    derived.clear();
    if (!verify(true, "new implementation"))
      return 1;
    derived.insert(name);
    if (!verify(true, "different class with the same count"))
      return 1;
    derived = saved;
    derived.insert("missing");
    if (!verify(true, "removed implementation"))
      return 1;
    derived = saved;
    return verify(false, "restored hierarchy") ? 0 : 1;
  }
  return 1;
}

// Each invocation makes a separate frontend program. Only another
// function changes. Compare the earlier report with the newly linked
// class inventory without installing any rows from that report.
GTI_UNIT_TEST(region_check_class_lookups_across_analyses) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto build = [&](std::string stmt, RegionCheckReport &report) {
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      report = checkRegions(hir, mir, schemes, true);
      settleRegionBodies(hir, mir, schemes, report);
    };
    const auto source = declarations + R"(
interface Observer { void use(Simple<int(V<_>)>& boxed); };
class Empty : public Observer {
public:
  Empty() {}
  void use(Simple<int(V<_>)>& boxed) override {}
};
int apply<T>(Simple<int(T)>& s, T x) { return 1; }
int unchanged<lifetime a>(Simple<int(V<_>)>& s, V<a> x) {
  return apply(s, x);
}
int extra() {
  Empty e{};
)" + stmt + R"(
  return 0;
}
int main() {
  int here = 3;
  Simple<int(V<_>)> value{};
  return unchanged(value, V<_>(here)) - 1 + extra();
}
)";
    return Frontend(options).analyze(
        std::filesystem::current_path() / "observer.gti", source,
        {root / "prelude.gti"}, {}, {root});
  };
  RegionCheckReport first, other, added;
  auto original = build("", first);
  auto unrelated = build("Indirect<int> item{};", other);
  auto target = build("Indirect<V<_>> item{};", added);
  const auto check = [](FrontendResult &program,
                        const RegionCheckReport &report, bool incomplete) {
    if (!gti_test::accepted(program))
      return false;
    const auto log =
        recordRegionRows(program, report, false, RegionRecordMode::CompareOnly);
    for (const auto *name : {"unchanged", "use"}) {
      const auto begin =
          log.find(std::string("region-check classes: ") + name + " (");
      const auto line = begin == std::string::npos
                            ? std::string{}
                            : log.substr(begin, log.find('\n', begin) - begin);
      if (line.empty() ||
          (line.find(" incomplete") != std::string::npos) != incomplete ||
          (std::string_view(name) == "use" &&
           line.find("body=signature-only") == std::string::npos)) {
        std::cerr << "expected incomplete=" << incomplete << " for " << name
                  << ": " << line << '\n';
        return false;
      }
    }
    return true;
  };
  return !(check(original, first, false) && check(unrelated, first, false) &&
           check(target, first, true) && check(target, added, false) &&
           check(original, added, true) && check(original, other, false));
}

// Suggestion trials repeat the callable lookup in a rejected body. They must
// not attach it to the last override checked, even a signature-only method.
GTI_UNIT_TEST(region_check_class_lookup_suggestions) {
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  FrontendOptions options;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  bool checked = false;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    const auto report = checkRegions(hir, mir, schemes, true);
    bool rejected = false, applied = false, signature = false;
    for (const auto &body : report.bodies) {
      const bool queried =
          report.classQueries.contains({body.address.kind, body.address.owner});
      if (body.name == "broken")
        rejected = queried && body.verdict == RegionVerdict::Rejected;
      if (body.name == "apply")
        applied = queried && body.verdict == RegionVerdict::Accepted;
    }
    for (const auto &fn : hir.functionInstances()) {
      if (!fn.source || (fn.source->name().lexeme != "call" &&
                         fn.source->name().lexeme != "listen"))
        continue;
      signature = true;
      if (report.classQueries.contains({MirBodyKind::Function, fn.id})) {
        std::cerr
            << "diagnostic trial attributed a lookup to an unrelated method\n";
        return;
      }
    }
    checked = rejected && applied && signature;
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "suggest.gti", declarations + R"(
int apply<T>(Simple<int(T)>& s, T x) { return 1; }
class Box<T> {
  mut T item;
public:
  Box(T item) : item(item) {}
  void set(T next) mut { this.item = next; }
};
void broken<lifetime a>(Simple<int(V<_>)>& s, V<a> x, mut Box<V<a>>& dest) {
  int local = apply(s, x);
  dest.set(V<_>(local));
}
interface Listener { int listen(); };
class Unrelated : public Listener {
public:
  Unrelated() {}
  int listen() override { return 2; }
};
int main() { Unrelated u{}; return u.listen(); }
)",
      {root / "prelude.gti"}, {}, {root});
  if (!checked)
    for (const auto &d : result.diagnostics)
      std::cerr << d.code << " " << d.message << '\n';
  return checked ? 0 : 1;
}
