// A call returns a view that may lie in the storage of the object it is given.
// The object also stores a reference. The verifier rejects a loan for the view
// that leaves out the object, or an owner that the object holds.
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <iostream>
#include <string_view>

GTI_UNIT_TEST(mir_object_storage_results) {
  using namespace lang;
  const FrontendResult frontend = Frontend().analyze("storage.gti", R"(
class View<lifetime a> {
public:
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
class Ref<lifetime a> {
public:
  int&<a> item;
  int own = 4;
  Ref(int&<a> item) : item(item) {}
};
View get(Ref& ref) { return View<_>(ref.own); }
int main() {
  int item = 1;
  Ref<_> ref = Ref<_>(item);
  View<_> view = get(ref);
  return view.value - 4;
}
)");
  if (!frontend.canGenerateCode() || !verifyMirProgram(frontend.mir).valid())
    return 1;

  // The loan of `view`, and the one of `ref` that names `item`.
  const auto forge = [&](auto edit, std::string_view message) {
    MirProgram changed = frontend.mir;
    bool found = false;
    for (const auto &function : changed.functionInstances()) {
      auto &body = const_cast<MirBody &>(function.body);
      for (const auto &block : body.blocks)
        for (const auto &call : block.instructions) {
          if (call.kind != MirInstructionKind::Call || !call.loan ||
              !call.functionTarget)
            continue;
          MirLoan &loan = body.loans[*call.loan - 1];
          if (loan.kind != MirLoanKind::Stored ||
              loan.additionalDependencies.empty())
            continue;
          edit(loan);
          found = true;
        }
    }
    const auto result = verifyMirProgram(changed);
    if (found && !result.valid() &&
        result.errors.front().message.find(message) != std::string::npos)
      return true;
    std::cerr << (found ? "accepted or misreported: " : "no loan for: ")
              << message << '\n';
    if (!result.valid())
      std::cerr << "  got: " << result.errors.front().message << '\n';
    return false;
  };
  const bool object = forge(
      [](MirLoan &loan) {
        loan.source = loan.additionalDependencies.front().source;
      },
      "does not borrow the object");
  const bool owner =
      forge([](MirLoan &loan) { loan.additionalDependencies.clear(); }, "");
  return object && owner ? 0 : 1;
}
