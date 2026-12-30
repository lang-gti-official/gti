// A virtual call may touch every global, but its result and what it stores
// borrow none that can change: each body that would do so is rejected itself.
#include "../../src/compiler/regions/globals.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <iostream>
#include <map>

GTI_UNIT_TEST(region_global_virtual_acquisition) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  using namespace lang;
  using namespace lang::regions;
  std::map<std::string, RegionGlobalEffects> effects;
  std::map<std::string, RegionVerdict> lending;
  FrontendOptions options;
  // The older rules refuse these bodies first. Inspect their MIR all the same.
  options.overlook = [](const Diagnostic &diagnostic) {
    return (diagnostic.code == "GTI-S2127" &&
            diagnostic.message.starts_with("The result is declared 'static', "
                                           "but a return does not borrow")) ||
           (diagnostic.code == "GTI-S2045" &&
            diagnostic.message.starts_with(
                "This stores a reference in something that outlives"));
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    // Only the calls count here, not what each body does.
    GlobalEffectsTable local;
    for (const auto address : enumerateMirBodyAddresses(mir))
      local[{address.kind, address.owner}].known = true;
    for (const auto &body : checkRegions(hir, mir, schemes).bodies)
      if (body.name.ends_with("::source") || body.name.ends_with("::fill") ||
          body.name.ends_with("::fillShared"))
        lending.emplace(body.name, body.verdict);
    const auto rows = programGlobalEffects(hir, mir, local);
    for (const auto &function : hir.functionInstances())
      if (function.source)
        if (const auto row = rows.find({MirBodyKind::Function, function.id});
            row != rows.end())
          effects.emplace(function.source->name().lexeme, row->second);
  };
  const auto result = Frontend(options).analyze("virtual-acquisition.gti", R"(
mut int changed = 1;
class View<lifetime a> { public: int&<a> ref; View(int&<a> r) : ref(r) {} };
class Base {
public:
  Base() {}
  virtual int scalar() { return 1; }
  virtual View<static> source() { return View<static>(changed); }
  virtual void fill(mut View<static>& out) { out = View<static>(changed); }
};
class Derived : public Base {
public:
  Derived() : Base() {}
  View<static> source() override { return View<static>(changed); }
  void fill(mut View<static>& out) override { out = View<static>(changed); }
};
// A shared receiver keeps an invariant inner slot through a raw pointer.
// Read-only access to the shell does not prevent writing its pointee.
class SharedBase<lifetime a> {
  View<a>* slot = nullptr;
public:
  SharedBase(View<a>* slot) : slot(slot) {}
  virtual int fillShared() {
    unsafe { *this.slot = View<a>(changed); }
    return 1;
  }
};
int sharedDispatch(SharedBase<static>& base) { return base.fillShared(); }
int scalarDispatch(Base& base) { return base.scalar(); }
View<static> outputDispatch(Base& base) { return base.source(); }
void storeDispatch(Base& base, mut View<static>& out) { base.fill(out); }
int main() { Derived value{}; mut View<static> out{changed};
  storeDispatch(value, out); View<static> result = outputDispatch(value);
  unsafe { SharedBase<static> shared{&out};
    return scalarDispatch(value) + sharedDispatch(shared) + result.ref; } }
)");
  // The legacy post-MIR borrow pass can also reject the deliberate global
  // stores. Permit only those same two established refusals; the complete
  // invocation rows below are the subject of this isolated collector test.
  for (const auto &diagnostic : result.diagnostics)
    if (!options.overlook(diagnostic)) {
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
      return 1;
    }
  if (!effects.contains("outputDispatch") ||
      !effects.contains("storeDispatch") ||
      !effects.contains("scalarDispatch") ||
      !effects.contains("sharedDispatch"))
    return 2;
  for (const auto *name : {"outputDispatch", "storeDispatch", "sharedDispatch",
                           "scalarDispatch"}) {
    const auto &row = effects.at(name);
    if (!row.known || !row.accesses.readsAll || !row.accesses.writesAll)
      return 3;
  }
  int failures = lending.size() == 5 ? 0 : 4;
  for (const auto &[name, verdict] : lending)
    if (verdict != RegionVerdict::Rejected) {
      std::cerr << name << " may lend a global that can change\n";
      failures = 5;
    }
  return failures;
}
