#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <iostream>
GTI_UNIT_TEST(payload_primary_supplier) {
  using namespace lang;
  int failures = 0;
  auto require = [&](bool okay, const char *message) {
    if (!okay) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  auto result = Frontend().analyze("primary.gti",
                                   R"gti(struct Pair<lifetime a, lifetime b> {
 int&<a> first; int&<b> second;
 Pair(int&<a> x, int&<b> y):first(x),second(y){}
};
enum Choice<lifetime a, lifetime b>{none,some(Pair<a,b> value)};
Choice<b,a> wrap<lifetime a,lifetime b>(int&<a>x,int&<b>y){return Choice<b,a>::some(Pair<b,a>(y,x));}
int main(){int x=2;int y=40;auto result=wrap(x,y);switch(result){case Choice::none:return 1;case Choice::some(auto&pair):return pair.first*10+pair.second-402;}}
)gti");
  require(result.canGenerateCode() &&
              lang::verifyMirProgram(result.mir).valid(),
          "swapped payload suppliers did not verify");
  if (!result.canGenerateCode()) {
    for (const auto &d : result.diagnostics)
      std::cerr << d.message << '\n';
    return failures;
  }
  const MirFunctionInstance *main = nullptr;
  for (const auto &f : result.mir.functionInstances()) {
    const auto *d = result.semantics.findFunction(f.declaration);
    if (d && d->qualifiedName == "main")
      main = &f;
  }
  require(main, "missing main");
  if (!main)
    return failures;
  const MirInstruction *call = nullptr;
  for (const auto &b : main->body.blocks)
    for (const auto &i : b.instructions)
      if (i.kind == MirInstructionKind::Call &&
          i.info.type.kind == SemanticType::Enum && i.loan && i.result)
        call = &i;
  require(call, "missing complete enum call");
  if (!call)
    return failures;
  const auto *loan = main->body.findLoan(*call->loan);
  require(loan && loan->additionalDependencies.size() == 1,
          "missing both field suppliers");
  if (!loan || loan->additionalDependencies.size() != 1)
    return failures;

  const auto *target =
      call->functionTarget
          ? result.mir.findFunctionInstance(*call->functionTarget)
          : nullptr;
  require(target && target->completeReturnBorrow &&
              target->completeReturnBorrow->dependencies.size() == 2,
          "missing certified two-field contract");
  if (!target || !target->completeReturnBorrow ||
      target->completeReturnBorrow->dependencies.size() != 2)
    return failures;
  const auto &rows = target->completeReturnBorrow->dependencies;
  const auto exact = [&](const auto &held, const auto &row) {
    if (row.origin != BorrowOriginKind::Argument ||
        row.parameter >= call->operands.size())
      return false;
    const auto &input = call->operands[row.parameter];
    if (input.kind != MirOperandKind::Value)
      return false;
    for (const auto &block : main->body.blocks)
      for (const auto &stage : block.instructions) {
        if (stage.result != input.value)
          continue;
        return stage.kind == MirInstructionKind::CallInput &&
               stage.callSite == call->callSite &&
               stage.callInputRole == MirCallInputRole::Argument &&
               stage.callInputIndex == row.parameter &&
               stage.operands.size() == 1 &&
               stage.operands.front().kind == MirOperandKind::BorrowRead &&
               held.source == stage.operands.front().place &&
               held.designatedFields == row.resultFields &&
               held.conditions == row.resultConditions &&
               held.access == row.access;
      }
    return false;
  };
  require(rows.front().parameter == 1 && rows.back().parameter == 0,
          "lost swapped supplier contract");
  require(
      exact(*loan, rows.front()) &&
          exact(loan->additionalDependencies.front(), rows.back()),
      "result suppliers do not match exact staged inputs and result fields");
  const auto other = loan->additionalDependencies.front();
  require(loan->source != other.source &&
              loan->designatedFields != other.designatedFields &&
              !loan->conditions.empty(),
          "collapsed exact supplier inventory");
  const auto reject = [&](auto mutate, const char *message) {
    auto copy = result.mir;
    auto *b = findMirBody(copy, {MirBodyKind::Function, main->id});
    auto *l = const_cast<MirLoan *>(b->findLoan(loan->id));
    auto *v = const_cast<MirValue *>(b->findValue(*call->result));
    mutate(*l, *v);
    // Only the identical code shows that this is harmless: nothing reads the
    // suppliers noted for a payload any more.
    require(gti_test::refusedOrWithoutEffect(result, copy, message), message);
  };
  reject(
      [&](auto &l, auto &v) {
        l.source = other.source;
        v.borrowDependencies->dependencies.front().source = other.source;
      },
      "coherently forged primary source accepted");
  reject(
      [&](auto &l, auto &v) {
        l.designatedFields = other.designatedFields;
        v.borrowDependencies->dependencies.front().designatedFields =
            other.designatedFields;
      },
      "coherently forged field selector accepted");
  reject(
      [](auto &l, auto &v) {
        l.conditions.clear();
        v.borrowDependencies->dependencies.front().conditions.clear();
      },
      "missing primary variant condition accepted");
  reject(
      [](auto &l, auto &v) {
        l.additionalDependencies.clear();
        v.borrowDependencies->dependencies.resize(1);
      },
      "missing secondary owner accepted");
  reject(
      [](auto &l, auto &v) {
        l.access = AccessMode::Mutable;
        v.borrowDependencies->dependencies.front().access = AccessMode::Mutable;
      },
      "invented primary mutable permission accepted");
  return failures;
}
