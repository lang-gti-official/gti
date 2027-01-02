// Every call must use the exact Stored group reaching it, even after
// replacement.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

GTI_UNIT_TEST(reaching_carrier_owner) {
  using namespace lang;
  const auto direct = Frontend().analyze("reaching.gti", R"(
struct Part<lifetime a> {
  int&<a> item;
  mut int own = 4;
  Part(int&<a> item) : item(item) {}
};
int& get(Part& k) { return k.own; }
int main() {
  int p = 1;
  int q = 2;
  mut Part<_> k = Part<_>(p);
  int n = get(k);
  k = Part<_>(q);
  return n + get(k) - 8;
}
)");
  const auto receiver = Frontend().analyze("receiver.gti", R"(
struct Part<lifetime a> {
  int&<a> item;
  mut int own = 4;
  Part(int&<a> item) : item(item) {}
  int& get() { return own; }
};

int main() {
  int p = 1;
  int q = 2;
  mut Part<_> k = Part<_>(p);
  int n = k.get();
  k = Part<_>(q);
  return n + k.get() - 8;
}
)");
  for (const auto *fixture : {&direct, &receiver}) {
    const auto &frontend = *fixture;
    if (!frontend.canGenerateCode() ||
        !lang::verifyMirProgram(frontend.mir).valid())
      return 1;
    enum class Damage { Stale, Future, Owner, Permission, Parent, Missing };
    for (auto damage : {Damage::Stale, Damage::Future, Damage::Owner,
                        Damage::Permission, Damage::Parent, Damage::Missing}) {
      auto changed = frontend.mir;
      auto &functions = const_cast<std::vector<MirFunctionInstance> &>(
          changed.functionInstances());
      bool exercised = false;
      for (auto &function : functions) {
        auto &body = function.body;
        std::vector<MirLoan *> calls;
        for (auto &loan : body.loans)
          if (loan.kind == MirLoanKind::CallResult && loan.storedDependency)
            calls.push_back(&loan);
        if (calls.size() != 2)
          continue;
        auto &first = body.loans.at(calls.front()->storedDependency - 1);
        auto &second = body.loans.at(calls.back()->storedDependency - 1);
        if (first.id == second.id || first.source == second.source)
          return 1;
        switch (damage) {
        case Damage::Missing:
          calls.back()->storedDependency = 0;
          break;
        case Damage::Stale:
          calls.back()->storedDependency = first.id;
          break;
        case Damage::Future:
          calls.front()->storedDependency = second.id;
          break;
        case Damage::Owner:
          second.source = first.source;
          break;
        case Damage::Permission:
          second.access = AccessMode::Mutable;
          break;
        case Damage::Parent:
          second.parent = first.id;
          break;
        }
        exercised = true;
      }
      // Only the identical code shows that this is harmless: nothing reads the
      // owner noted for a carrier any more.
      if (!exercised || !gti_test::refusedOrWithoutEffect(frontend, changed))
        return 1;
    }
  }
  const auto nested = Frontend().analyze("nested.gti", R"(
struct Part<lifetime a> {
  int&<a> item;
  mut int own = 4;
  Part(int&<a> item) : item(item) {}
};
int& get(Part& k) { return k.own; }
struct View<lifetime x> {
  int&<x> value;
  View(int&<x> v) : value(v) {}
};
int read(View& v) { return v.value; }
int& via(int& v) { return v; }
int main() {
  int p = 1;
  int q = 2;
  mut Part<_> k = Part<_>(via(p));
  View<_> kept = View<_>(get(k));
  int n = read(kept);
  k = Part<_>(q);
  return n + get(k) - 8;
}
)");
  if (!nested.canGenerateCode() || !lang::verifyMirProgram(nested.mir).valid())
    return 1;
  enum class Change { Source, Permission, Secondary, Handoff };
  for (auto damage : {Change::Source, Change::Permission, Change::Secondary,
                      Change::Handoff}) {
    auto changed = nested.mir;
    auto &functions = const_cast<std::vector<MirFunctionInstance> &>(
        changed.functionInstances());
    bool exercised = false;
    for (auto &function : functions) {
      auto &body = function.body;
      for (auto &view : body.loans) {
        if (view.kind != MirLoanKind::Stored || !view.storedDependency ||
            !view.parent)
          continue;
        const auto &group = body.loans.at(view.storedDependency - 1);
        if (!group.parent)
          continue;
        auto &origin = body.loans.at(group.parent - 1);
        if (origin.kind != MirLoanKind::CallResult)
          continue;
        for (const auto &other : body.loans) {
          if (other.kind != MirLoanKind::Stored || other.id == group.id ||
              other.source == group.source || other.carriers != group.carriers)
            continue;
          switch (damage) {
          case Change::Source:
            origin.source = other.source;
            break;
          case Change::Permission:
            origin.access = AccessMode::Mutable;
            break;
          case Change::Secondary:
            origin.additionalDependencies.push_back({.source = other.source});
            break;
          case Change::Handoff:
            view.storedDependency = other.id;
            break;
          }
          exercised = true;
        }
      }
    }
    // Only the identical code shows that this is harmless: see above.
    if (!exercised || !gti_test::refusedOrWithoutEffect(nested, changed))
      return 1;
  }
  return 0;
}
