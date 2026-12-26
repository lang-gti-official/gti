// Virtual read/write-all is not a global-origin acquisition contract for a
// borrowed result or a lifetime stored through a mutable input.
#include "../../src/compiler/regions/globals.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "unit_test.h"

#include <iostream>
#include <map>

GTI_UNIT_TEST(region_global_virtual_acquisition) {
  using namespace lang;
  using namespace lang::regions;
  std::map<std::string, RegionGlobalEffects> effects;
  FrontendOptions options;
  // The current frontend cannot summarize these explicit-static virtual
  // results. Inspect their MIR as the region checker past-refusal harness does;
  // this test claims collector incompleteness, never source acceptance.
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
    // Isolate the invocation collector from the local origin pass: even if
    // every visible local body is known, the dynamic boundary still needs its
    // own complete output acquisition contract.
    GlobalEffectsTable local;
    for (const auto address : enumerateMirBodyAddresses(mir))
      local[{address.kind, address.owner}].known = true;
    TypeTable types(mir, schemes);
    const auto rows = programGlobalEffects(hir, mir, types, local);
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
int scalarDispatch(Base& base) { return base.scalar(); }
View<static> outputDispatch(Base& base) { return base.source(); }
void storeDispatch(Base& base, mut View<static>& out) { base.fill(out); }
int main() { Derived value{}; mut View<static> out{changed};
  storeDispatch(value, out); View<static> result = outputDispatch(value);
  return scalarDispatch(value) + result.ref; }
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
      !effects.contains("storeDispatch") || !effects.contains("scalarDispatch"))
    return 2;
  if (effects.at("outputDispatch").known || effects.at("storeDispatch").known)
    return 3;
  const auto &scalar = effects.at("scalarDispatch");
  return scalar.known && scalar.accesses.readsAll && scalar.accesses.writesAll
             ? 0
             : 4;
}
