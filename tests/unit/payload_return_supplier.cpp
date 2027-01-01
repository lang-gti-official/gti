// A returned address must select the field authorized for this exact variant.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

GTI_UNIT_TEST(payload_return_supplier) {
  gti_unit::useEarlierBorrowCheck(
      "loan records, which the native check does not read");

  using namespace lang;
  const auto frontend = Frontend().analyze("payload.gti", R"(
class Item<lifetime a, lifetime b> {
public:
  int&<a> first;
  int&<b> second;
  Item(int&<a> m, int&<b> n) : first(m), second(n) {}
};
enum class Choice<lifetime a, lifetime b> { left(Item<a,b> x), right(Item<b,a> x) };
int&<b> read<lifetime k, lifetime a, lifetime b>(Choice<a,b>&<k> value) {
  switch (value) {
  case Choice::left(auto& item): { return item.second; }
  case Choice::right(auto& item): { return item.first; }
  }
}
int main() { return 0; }
)");
  if (!frontend.canGenerateCode() || !gti_test::verifyMir(frontend.mir).valid())
    return 1;

  auto changed = frontend.mir;
  auto &functions = const_cast<std::vector<MirFunctionInstance> &>(
      changed.functionInstances());
  for (auto &function : functions) {
    auto &body = function.body;
    std::vector<MirPlaceProjection *> fields;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Borrow ||
            !instruction.loan || instruction.operands.size() != 1 ||
            body.findLoan(*instruction.loan)->kind != MirLoanKind::Return)
          continue;
        const auto &input = instruction.operands.front();
        if (input.kind != MirOperandKind::Loan || !input.place)
          continue;
        auto &steps = body.places.at(input.place - 1).projections;
        if (steps.size() == 3 && steps[1].kind == MirProjectionKind::Field)
          fields.push_back(&steps[1]);
      }
    if (fields.size() != 2 || fields[0]->field == fields[1]->field)
      continue;
    // The representation and owner stay the same. Only the lifetime differs.
    fields[0]->field = fields[1]->field;
    const auto proof = gti_test::verifyMir(changed);
    for (const auto &error : proof.errors)
      if (error.message ==
          "returned payload member has no matching region supplier")
        return 0;
    return 1;
  }
  return 1;
}
