// The loan receipt revalidates cleanup, immutable sources, static text and
// borrows held inside a returned value.
#include "../../src/compiler/mir_body_verification_key.h"
#include "../../src/compiler/mir_carrier_flow.h"
#include "../../src/compiler/mir_verification_queries.h"
#include "../../src/compiler/mir_verification_session.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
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

GTI_UNIT_TEST(mir_loan_receipt_returned_contents) {
  using namespace lang;
  // `Box<int&>` holds a borrow its fields do not name once it has storage.
  SemanticType box{SemanticType::Class};
  box.classId = 7;
  box.arguments.push_back(SemanticType{SemanticType::Reference});
  MirProgram program;
  auto &classes =
      const_cast<std::vector<MirClassInstance> &>(program.classInstances());
  classes.emplace_back().type = box;
  MirBody body;
  body.returnType = box;
  const MirCarrierFlow flow;
  const auto key = [&] {
    return mir_detail::functionLoanVerificationKey("structure", body, &program,
                                                   flow, nullptr);
  };
  const auto original = key();
  if (original.empty() || mir_detail::opaqueBorrowResult(program, box))
    return 1;
  classes.front().declaredFields.emplace_back().type = SemanticType::Int32;
  const auto stored = key();
  return stored.empty() || stored == original ||
         !mir_detail::opaqueBorrowResult(program, box);
}

GTI_UNIT_TEST(mir_loan_receipt_result_parts) {
  using namespace lang;
  // A call that returns `int&` from an object borrows the object's own storage
  // only if the object owns an `int`.
  SemanticType object{SemanticType::Class};
  object.classId = 7;
  MirProgram program;
  auto &classes =
      const_cast<std::vector<MirClassInstance> &>(program.classInstances());
  classes.emplace_back().type = object;
  SemanticType reference{SemanticType::Reference};
  reference.arguments.push_back(SemanticType{SemanticType::Int32});
  classes.front().declaredFields.emplace_back().type = reference;

  MirBody body;
  body.places.push_back({.id = 1, .type = object});
  MirInstruction call;
  call.kind = MirInstructionKind::Call;
  call.loan = 1;
  call.info.type = SemanticType::Int32;
  call.info.category = ValueCategory::Place;
  call.operands.push_back({.kind = MirOperandKind::BorrowRead, .place = 1});
  body.blocks.emplace_back().instructions.push_back(call);
  const MirCarrierFlow flow;
  const auto key = [&] {
    return mir_detail::functionLoanVerificationKey("structure", body, &program,
                                                   flow, nullptr);
  };
  const auto names = [&] {
    return mir_detail::mirCallResultMayNamePart(body, program, call,
                                                call.operands.front());
  };
  const auto original = key();
  if (original.empty() || names())
    return 1;
  classes.front().declaredFields.emplace_back().type = SemanticType::Int32;
  const auto owned = key();
  return owned.empty() || owned == original || !names();
}


namespace {
// Isolate these program facts from both structural identity and carrier-flow
// changes. This is a receipt-key control, not a verifier acceptance test.
int checkLoanReceiptCalleeContract(bool contentsOnly) {
  using namespace lang;
  const auto makeProgram = [&](bool enabled) {
    MirProgram program;
    auto &functions = const_cast<std::vector<MirFunctionInstance> &>(
        program.functionInstances());
    functions.resize(2);
    functions[0].id = 1;
    functions[1].id = 2;
    if (contentsOnly)
      functions[0].resultBorrowsContentsOnly = enabled;
    else if (enabled)
      functions[0].storedOnlyResultParameters = {0};
    return program;
  };
  auto program = makeProgram(false);
  auto &functions = const_cast<std::vector<MirFunctionInstance> &>(
      program.functionInstances());
  const auto setFact = [&](MirFunctionInstance &callee, bool enabled) {
    if (contentsOnly)
      callee.resultBorrowsContentsOnly = enabled;
    else
      callee.storedOnlyResultParameters =
          enabled ? std::vector<std::size_t>{0} : std::vector<std::size_t>{};
  };
  MirBody body;
  body.kind = MirBodyKind::Function;
  auto &call = body.blocks.emplace_back().instructions.emplace_back();
  call.kind = MirInstructionKind::Call;
  call.functionTarget = 1;
  call.loan = 1;
  const MirBody fixedBody = body;
  const MirCarrierFlow fixedFlow;
  const auto key = [&](const MirProgram &current) {
    return mir_detail::functionLoanVerificationKey(
        "fixed-structure", fixedBody, &current, fixedFlow, nullptr);
  };
  const auto original = key(program);
  if (original.empty())
    return 1;
  MirVerificationCache warmCache;
  mir_detail::VerificationSession warm(&warmCache, nullptr);
  warm.rememberVerifiedFunction(original);
  if (!warm.reuseVerifiedFunction(key(program)))
    return 1;

  // A different callee's contract must not invalidate this body's receipt.
  setFact(functions[1], true);
  if (key(program) != original || !warm.reuseVerifiedFunction(key(program)))
    return 1;
  setFact(functions[1], false);

  // Flip only the selected fact. A previously admitted receipt must miss,
  // even though the body, structural key and carrier flow stayed identical.
  setFact(functions[0], true);
  const auto changed = key(program);
  const auto freshChanged = makeProgram(true);
  MirVerificationCache coldCache;
  mir_detail::VerificationSession cold(&coldCache, nullptr);
  if (changed == original) {
    std::cerr << "RECEIPT_CONTROL_KEY_UNCHANGED: "
              << (contentsOnly ? "resultBorrowsContentsOnly"
                               : "storedOnlyResultParameters") << '\n';
    return 1;
  }
  if (changed.empty() || changed != key(freshChanged) ||
      warm.reuseVerifiedFunction(changed) ||
      cold.reuseVerifiedFunction(key(freshChanged)))
    return 1;
  warm.rememberVerifiedFunction(changed);
  cold.rememberVerifiedFunction(key(freshChanged));
  if (!warm.reuseVerifiedFunction(changed) ||
      !cold.reuseVerifiedFunction(key(freshChanged)))
    return 1;

  // Undoing the edit recovers exactly the earlier key in both programs.
  setFact(functions[0], false);
  const auto freshOriginal = makeProgram(false);
  return key(program) != original || key(freshOriginal) != original ||
         !warm.reuseVerifiedFunction(key(program)) ||
         cold.reuseVerifiedFunction(key(freshOriginal));
}
} // namespace

GTI_UNIT_TEST(mir_loan_receipt_stored_only_result_parameters) {
  return checkLoanReceiptCalleeContract(false);
}

GTI_UNIT_TEST(mir_loan_receipt_contents_only_result) {
  return checkLoanReceiptCalleeContract(true);
}
