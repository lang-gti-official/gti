// Direct task retention is bound to each exact staged MIR input occurrence.
#include "../../src/compiler/mir_async_hir_call_observer.h"
#include "../native_check_test_support.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <functional>
#include <set>

GTI_UNIT_TEST(mir_async_ramp_call_observer) {
  using namespace lang;
  using namespace lang::mir_detail;
  int failures = 0;
  std::set<std::string> seen;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &source : hir.functionInstances()) {
      if (!source.source)
        continue;
      const auto &name = source.source->name().lexeme;
      if (name != "launch" && name != "member_launch" &&
          name != "lambda_launch" && name != "aggregate_launch" &&
          name != "mutable_launch")
        continue;
      const MirBodyAddress caller{MirBodyKind::Function, source.id};
      const auto *body = findMirBody(mir, caller);
      if (!body) {
        ++failures;
        continue;
      }
      for (const auto &block : body->blocks)
        for (const auto &call : block.instructions) {
          if (call.kind != MirInstructionKind::Call)
            continue;
          const auto *function =
              call.functionTarget
                  ? mir.findFunctionInstance(*call.functionTarget)
                  : nullptr;
          const auto *lambda =
              call.lambdaTarget ? mir.findLambda(*call.lambdaTarget) : nullptr;
          if (!(function && function->body.async) &&
              !(lambda && lambda->body.async))
            continue;
          seen.insert(name);
          const auto observed =
              observeDirectAsyncRampCall(mir, caller, call.id);
          if (!observed) {
            ++failures;
            continue;
          }
          failures +=
              observeDirectAsyncRampCall(mir, caller, call.id) != observed;
          if (observed->occurrences.empty()) {
            ++failures;
            continue;
          }
          failures += observed->occurrences.size() !=
                      call.operands.size() + bool(call.receiver);
          if (observed->retained.size() != observed->contract.inputs.size() ||
              std::ranges::any_of(observed->retained, [&](std::size_t index) {
                return index >= observed->occurrences.size();
              })) {
            ++failures;
            continue;
          }
          for (std::size_t i = 0; i < observed->retained.size(); ++i) {
            const auto &occurrence =
                observed->occurrences[observed->retained[i]];
            failures += occurrence.formal != observed->contract.inputs[i].type;
            failures += occurrence.borrowedAccess !=
                        observed->contract.inputs[i].access;
          }
          const auto reject =
              [&](const std::function<void(MirBody &, MirInstruction &)>
                      &edit) {
                MirProgram changed = mir;
                auto *edited = findMirBody(changed, caller);
                MirInstruction *target = nullptr;
                for (auto &b : edited->blocks)
                  for (auto &i : b.instructions)
                    if (i.id == call.id)
                      target = &i;
                if (!target) {
                  ++failures;
                  return;
                }
                edit(*edited, *target);
                failures += observeDirectAsyncRampCall(changed, caller, call.id)
                                .has_value();
              };
          const std::size_t testedOccurrence =
              observed->retained.empty() ? 0 : observed->retained.front();
          if (testedOccurrence >= observed->occurrences.size()) {
            ++failures;
            continue;
          }
          const auto editStage =
              [&](const std::function<void(MirInstruction &)> &edit) {
                reject([&](MirBody &edited, MirInstruction &) {
                  for (auto &b : edited.blocks)
                    for (auto &i : b.instructions)
                      if (i.id == observed->occurrences[testedOccurrence].stage)
                        edit(i);
                });
              };
          reject([](MirBody &, MirInstruction &i) {
            i.functionTarget.reset();
            i.lambdaTarget.reset();
          });
          reject([](MirBody &, MirInstruction &i) {
            i.dispatch = CallDispatch::Virtual;
          });
          reject([](MirBody &, MirInstruction &i) {
            i.info.type = SemanticType::Int32;
          });
          editStage([](MirInstruction &i) { i.tombstone = true; });
          editStage([](MirInstruction &i) { ++i.callSite; });
          editStage([](MirInstruction &i) { ++i.callInputIndex; });
          editStage([](MirInstruction &i) {
            i.callInputKind = HirCallInputKind::RetainedReceiver;
          });
          editStage([](MirInstruction &i) {
            if (!i.operands.empty())
              i.operands.front().place = 0;
          });
          editStage([](MirInstruction &i) {
            if (!i.operands.empty())
              i.operands.front().type = SemanticType::Bool;
          });
          reject([](MirBody &edited, MirInstruction &i) {
            const auto site = i.callSite;
            for (auto &b : edited.blocks)
              for (auto &stage : b.instructions)
                if (stage.callSite == site)
                  ++stage.callSite;
          });
          if (observed->occurrences.size() > 1)
            reject([&](MirBody &edited, MirInstruction &) {
              for (auto &b : edited.blocks) {
                MirInstruction *first = nullptr, *second = nullptr;
                for (auto &i : b.instructions) {
                  if (i.id == observed->occurrences[0].stage)
                    first = &i;
                  if (i.id == observed->occurrences[1].stage)
                    second = &i;
                }
                if (first && second)
                  std::swap(*first, *second);
              }
            });
          if (name == "launch") {
            if (observed->occurrences.size() != 2 ||
                observed->occurrences[0].source.kind != MirOperandKind::Loan ||
                observed->occurrences[1].source.kind != MirOperandKind::Loan) {
              ++failures;
              continue;
            }
            editStage([&](MirInstruction &i) {
              i.operands.front().loan = observed->occurrences[1].source.loan;
            });
            editStage([](MirInstruction &i) { i.operands.front().loan = 0; });
            const auto &first = observed->occurrences[0];
            const auto &second = observed->occurrences[1];
            const auto *other = body->findLoan(second.source.loan);
            if (!other) {
              ++failures;
              continue;
            }
            editStage([&](MirInstruction &i) {
              i.operands.front().place = second.source.place;
            });
            const auto damageLoan = [&](auto edit) {
              reject([&](MirBody &changed, MirInstruction &) {
                auto *loan =
                    const_cast<MirLoan *>(changed.findLoan(first.source.loan));
                if (!loan) {
                  ++failures;
                  return;
                }
                edit(*loan);
              });
            };
            damageLoan([&](MirLoan &loan) { loan.source = other->source; });
            damageLoan([](MirLoan &loan) { loan.entry = false; });
            damageLoan([](MirLoan &loan) { loan.producedBy = 1; });
            damageLoan(
                [&](MirLoan &loan) { loan.storedDependency = other->id; });
            damageLoan(
                [](MirLoan &loan) { loan.access = AccessMode::Mutable; });
            failures += observeAsyncRampCallFromHir(hir, mir, caller,
                                                    call.id) != observed;
            MirProgram swapped = mir;
            auto *changed = findMirBody(swapped, caller);
            for (auto &b : changed->blocks)
              for (auto &op : b.instructions)
                if (op.id == first.stage)
                  op.operands.front() = second.source;
                else if (op.id == second.stage)
                  op.operands.front() = first.source;
            failures += !observeDirectAsyncRampCall(swapped, caller, call.id);
            failures +=
                observeAsyncRampCallFromHir(hir, swapped, caller, call.id)
                    .has_value();
            // Matching cached runtime keys cannot change either entry origin.
            auto *left =
                const_cast<MirPlace *>(changed->findPlace(first.source.place));
            auto *right =
                const_cast<MirPlace *>(changed->findPlace(second.source.place));
            if (!left || !right || left->key == right->key) {
              ++failures;
              continue;
            }
            std::swap(left->key, right->key);
            failures += !observeDirectAsyncRampCall(swapped, caller, call.id);
            failures +=
                observeAsyncRampCallFromHir(hir, swapped, caller, call.id)
                    .has_value();
            reject([&](MirBody &edited, MirInstruction &) {
              const auto *loan = edited.findLoan(first.source.loan);
              auto *origin =
                  loan ? const_cast<MirPlace *>(edited.findPlace(loan->source))
                       : nullptr;
              if (!origin) {
                ++failures;
                return;
              }
              origin->initiallyAvailable = false;
            });
            failures += observed->occurrences.size() != 2;
            failures += observed->retained != std::vector<std::size_t>{0, 1};
            reject([](MirBody &, MirInstruction &i) {
              if (i.operands.size() == 2)
                std::swap(i.operands[0], i.operands[1]);
            });
          }
          if (name == "aggregate_launch")
            failures += observed->retained != std::vector<std::size_t>{1};
          if (name == "mutable_launch")
            editStage([](MirInstruction &i) {
              i.callInputKind = HirCallInputKind::ReadBorrow;
              if (!i.operands.empty())
                i.operands.front().kind = MirOperandKind::BorrowRead;
            });
          if (name == "lambda_launch")
            failures += observed->retained != std::vector<std::size_t>{0, 1};
          if (call.receiver)
            reject([](MirBody &, MirInstruction &i) { i.receiver.reset(); });
          // A further live stage for the same site must not be silently
          // omitted.
          reject([&](MirBody &edited, MirInstruction &) {
            MirInstruction extra;
            for (const auto &b : edited.blocks)
              for (const auto &i : b.instructions)
                if (i.id == observed->occurrences.front().stage)
                  extra = i;
            MirInstructionId next = 1;
            for (const auto &b : edited.blocks)
              for (const auto &i : b.instructions)
                next = std::max(next, i.id + 1);
            extra.id = next;
            // Distinct result avoids making duplicate SSA the only failing
            // condition.
            MirValueId fresh = 1;
            for (const auto &value : edited.values)
              fresh = std::max(fresh, value.id + 1);
            const auto *original =
                extra.result ? edited.findValue(*extra.result) : nullptr;
            if (!original) {
              ++failures;
              return;
            }
            MirValue result = *original;
            result.id = fresh;
            result.definition = next;
            result.definitionBlock = edited.blocks.front().id;
            extra.result = fresh;
            edited.values.push_back(std::move(result));
            edited.blocks.front().instructions.push_back(extra);
          });
        }
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = gti_test::analyzeAdmitted(
      options, std::filesystem::current_path() / "async-ramp-call.gti", R"gti(
import std.async;
async int32_t read_pair(int32_t& a, int32_t& b) { return a + b; }
std::task<int32_t> launch(int32_t& a, int32_t& b) { return read_pair(a, b); }
class Counter {
  mut int32_t value = 0;
public:
  Counter() = default;
  async int32_t read() { return this.value; }
};
std::task<int32_t> member_launch(Counter& counter) { return counter.read(); }
async int32_t lambda_launch(int32_t a) {
  auto f = async [a](int32_t& x) -> int32_t { return a + x; };
  int32_t b = 3;
  auto pending = f(b);
  return await pending;
}
struct View { int32_t& value; View(int32_t& value) : value(value) {} };
async int32_t aggregate(int32_t n, View view) { return n + view.value; }
std::task<int32_t> aggregate_launch(int32_t& value) {
  View view{value};
  return aggregate(1, view);
}
async int32_t modify(mut int32_t& value) { value += 1; return value; }
std::task<int32_t> mutable_launch(mut int32_t& value) { return modify(value); }
int main() { return 0; }
)gti",
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics)
    failures += diagnostic.severity == DiagnosticSeverity::Error;
  failures +=
      seen != std::set<std::string>{"launch", "member_launch", "lambda_launch",
                                    "aggregate_launch", "mutable_launch"};
  return failures;
}
