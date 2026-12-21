// The loan receipt revalidates cleanup, immutable sources and static text.
#include "../../src/compiler/mir_body_verification_key.h"
#include "../../src/compiler/mir_carrier_flow.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <string_view>

GTI_UNIT_TEST(mir_loan_receipt_dependencies) {
  using namespace lang;
  auto result = Frontend().analyze("loan-receipt.gti", R"(
    struct Used {
      int value;
      Used(int n) : value(n) {}
      ~Used() { int seen = this.value; }
    };
    struct Unused {
      int value;
      Unused(int n) : value(n) {}
    };
    int main() {
      Used first{1};
      Unused second{2};
      return first.value + second.value;
    }
  )");
  if (!result.mirValid)
    return 1;
  const auto &classes = result.mir.classInstances();
  const auto findClass = [&](std::string_view name) {
    return std::ranges::find_if(classes, [&](const auto &record) {
      const auto *info = result.semantics.findClassType(record.declaration);
      return info && info->qualifiedName == name;
    });
  };
  const auto used = findClass("Used");
  const auto unused = findClass("Unused");
  if (used == classes.end() || unused == classes.end() || !used->destructor ||
      used->lifecycleBoundBorrowCarrier)
    return 1;

  // Hold the lowered body and carrier flow fixed to isolate the program fact
  // queried directly by the loan state verifier.
  for (const auto kind :
       {MirInstructionKind::Drop, MirInstructionKind::CleanupBeforeAssign}) {
    MirBody body;
    auto &inst = body.blocks.emplace_back().instructions.emplace_back();
    inst.kind = kind;
    if (kind == MirInstructionKind::Drop) {
      body.dropObligations.push_back(
          {.id = 1, .dropType = {.destructor = used->destructor}});
      inst.lifecycle.push_back(
          {.kind = MirLifecycleEventKind::Drop, .source = 1});
    } else {
      inst.replacementCleanup = MirDropType{.destructor = used->destructor};
    }
    const MirCarrierFlow flow;
    const auto key = [&] {
      return mir_detail::functionLoanVerificationKey(
          "structure", body, &result.mir, flow, nullptr);
    };
    auto &observed = const_cast<MirClassInstance &>(*used);
    auto &unreferenced = const_cast<MirClassInstance &>(*unused);
    observed.lifecycleBoundBorrowCarrier = false;
    const auto original = key();
    if (original.empty() || mirCleanupObservesContents(&result.mir, body, inst))
      return 1;
    unreferenced.lifecycleBoundBorrowCarrier =
        !unreferenced.lifecycleBoundBorrowCarrier;
    if (key() != original)
      return 1;
    observed.lifecycleBoundBorrowCarrier = true;
    const auto changed = key();
    if (changed.empty() || changed == original ||
        !mirCleanupObservesContents(&result.mir, body, inst))
      return 1;
  }
  return 0;
}

GTI_UNIT_TEST(mir_loan_receipt_storage_dependencies) {
  using namespace lang;
  constexpr SymbolId source = 51;
  constexpr SymbolId destination = 52;
  MirProgram program;
  auto &plan = const_cast<MirProgramInitializationPlan &>(
      program.programInitializationPlan());
  auto &module = const_cast<MirBody &>(program.module());
  module.places.push_back(
      {.id = 1, .root = MirPlaceRootKind::Binding, .symbol = source});
  plan.steps.push_back({.id = 1, .symbol = source, .storagePlace = 1});
  auto &text = const_cast<std::vector<SymbolId> &>(program.textStaticSymbols());

  MirBody body;
  body.places.push_back(
      {.id = 1, .root = MirPlaceRootKind::Symbol, .symbol = source});
  body.loans.push_back({.id = 1, .kind = MirLoanKind::Stored, .source = 1});
  MirCarrierFlow flow;
  flow.storeInputsByTarget[1][{MirPlaceRootKind::Symbol, destination}] =
      std::vector<MirLoanId>{1};
  const auto key = [&] {
    return mir_detail::functionLoanVerificationKey("structure", body, &program,
                                                   flow, nullptr);
  };
  const auto original = key();
  if (original.empty() || mir_detail::immutableStaticLoan(body, 1, &program) ||
      mir_detail::isStaticTextSymbol(&program, destination))
    return 1;

  plan.steps.front().role = ProgramInitializationStepRole::DataOnly;
  const auto immutable = key();
  if (immutable.empty() || immutable == original ||
      !mir_detail::immutableStaticLoan(body, 1, &program))
    return 1;
  plan.steps.front().role = ProgramInitializationStepRole::Initializer;
  if (key() != original)
    return 1;

  text.push_back(99);
  if (key() != original)
    return 1;
  text.push_back(destination);
  const auto staticText = key();
  return staticText.empty() || staticText == original ||
         !mir_detail::isStaticTextSymbol(&program, destination);
}
