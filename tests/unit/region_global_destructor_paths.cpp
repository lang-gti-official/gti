// Synthesized destructor writer paths must widen before overlapping payload
// selectors, even when ordinary place resolution never visits those members.
#include "../../src/compiler/regions/body.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/hir.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(region_global_destructor_path_widening) {
  using namespace lang;
  using namespace lang::regions;
  bool found = false, wrong = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    TypeTable types(mir, schemes);
    for (const auto &function : hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "main")
        continue;
      auto generated =
          generateBody(hir, mir, types, {MirBodyKind::Function, function.id},
                       {}, {}, &function.body, {});
      for (const auto &access : generated.globalAccesses) {
        if (access.kind != AccessKind::Exclusive ||
            access.place.projections.size() < 2)
          continue;
        const auto &last = access.place.projections.back();
        if (last.kind != Projection::Kind::Part || last.id % 4 != 2)
          continue;
        found = true;
        wrong |= !access.widenAt || *access.widenAt != 0;
      }
    }
  };
  const auto result = Frontend(options).analyze("destructor-paths.gti", R"(
class Item { public: Item() {} ~Item() {} };
enum class Payload { none, some(Item item) };
class Holder { public: Payload value; Holder() : value(Payload::some(Item())) {} };
int main() { Holder held{}; return 0; }
)");
  if (!gti_test::accepted(result) || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  return found && !wrong ? 0 : 2;
}
