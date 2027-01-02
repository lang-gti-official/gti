// A mapped call result keeps the selected entry even with equal pack types.
#include "../compiler_test_fixture.h"
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "unit_test.h"

GTI_UNIT_TEST(copied_pack_result) {
  const auto result = lang::Frontend().analyze("copied-pack.gti", R"(
class View {
  int& value;
public:
  View(int& v) : value(v) {}
  int get() { return this.value; }
};
View<a> choose<lifetime a, lifetime b>(int prefix, View<a> x, int m, View<b> y) {
  return x;
}
int read<Args...>(Args... args) {
  View v = choose(0, args...);
  return v.get();
}
int main() {
  int x = 1;
  int y = 2;
  return read(View(x), 0, View(y));
}
)");
  if (!result.canGenerateCode() || !lang::verifyMirProgram(result.mir).valid())
    return 1;
  auto changed = result.mir;
  for (const auto &function : changed.functionInstances()) {
    auto &body = const_cast<lang::MirFunctionInstance &>(function).body;
    lang::MirPlaceId first = 0, last = 0;
    for (const auto &entry : body.loans) {
      const auto *place = body.findPlace(entry.source);
      if (!entry.entry || entry.kind != lang::MirLoanKind::Stored || !place ||
          place->projections.size() != 1 ||
          place->projections.front().kind !=
              lang::MirProjectionKind::PackElement)
        continue;
      const auto index = place->projections.front().constantIndex;
      if (index == 0)
        first = entry.source;
      if (index == 2)
        last = entry.source;
    }
    if (!first || !last || first == last)
      continue;
    for (auto &loan : body.loans) {
      if (loan.entry || loan.kind != lang::MirLoanKind::Stored)
        continue;
      if (loan.source != first)
        return 2;
      loan.source = last;
      // Only the identical code shows that this is harmless: nothing reads the
      // source of a stored loan any more.
      return gti_test::refusedOrWithoutEffect(result, changed) ? 0 : 3;
    }
  }
  return 4;
}
