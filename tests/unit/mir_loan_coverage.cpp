// Escaping loans with incomplete owner information cannot prove that an
// unrelated-looking local is private or that a caller's arguments stay local.
#include "gti/frontend.h"
#include "gti/mir_effects.h"
#include "gti/optimization/alias.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <set>

GTI_UNIT_TEST(mir_incomplete_loan_coverage) {
  using namespace lang;
  MirProgram program;
  auto &body = const_cast<MirBody &>(program.module());
  body.places = {{.id = 1, .root = MirPlaceRootKind::Binding, .binding = 1},
                 {.id = 2, .root = MirPlaceRootKind::Binding, .binding = 2}};
  MirLoan loan;
  loan.id = 1;
  loan.source = 1;
  loan.escapes = true;
  body.loans = {loan};
  const auto retained = [&](MirPlaceId id) {
    const auto aliases = analyzeMirPlaceAliasEscape(program, {});
    const auto *fact = aliases.escape(id);
    return fact && fact->has(MirPlaceEscapeReason::RetainedBorrow);
  };
  int failures = 0;
  const auto expect = [&](bool ok, const char *what) {
    if (!ok) {
      ++failures;
      std::cerr << "protected sources: " << what << '\n';
    }
  };
  expect(retained(1) && !retained(2), "known owner remains precise");
  body.loans[0].storedDependency = 99;
  expect(retained(1) && retained(2), "unknown stored dependency");
  body.loans[0] = loan;
  body.loans[0].additionalDependencies.push_back({.source = 3});
  expect(retained(1) && retained(2), "incomplete owner list");
  body.loans[0].additionalDependencies = {{.source = 0}};
  expect(retained(1) && retained(2), "abstract source without a field");
  body.loans[0].additionalDependencies = {
      {.source = 0, .designatedFields = {42}}};
  expect(retained(1) && !retained(2), "a designated entry field adds no local");
  body.loans[0] = loan;
  body.loans[0].parent = 99;
  expect(retained(1) && retained(2), "unresolved parent");

  auto result = Frontend().analyze("coverage.gti", R"(
int read(int& a, int& b) { return a + b; }
int main() { int a = 1; return read(a,a); }
)");
  if (!result.canGenerateCode())
    return failures + 1;
  const auto found =
      std::ranges::find_if(result.mir.functionInstances(), [](const auto &f) {
        return f.parameterTypes.size() == 2;
      });
  if (found == result.mir.functionInstances().end())
    return failures + 1;
  const auto summary = [&] {
    return deriveMirProgramEffectSummaries(result.mir)
        .functions.at(found->id - 1);
  };
  const auto normal = summary();
  expect(normal.argumentsEscape == std::vector<bool>{false, false},
         "ordinary reads have no escaping arguments");
  auto &callee = const_cast<MirBody &>(found->body);
  loan.id = callee.loans.size() + 1;
  loan.storedDependency = 99;
  callee.loans.push_back(loan);
  const auto conservative = summary();
  expect(conservative.argumentsEscape == std::vector<bool>{true, true} &&
             conservative.traits.readsUnknownMemory &&
             conservative.traits.writesUnknownMemory,
         "incomplete escaping loan reaches every argument and external memory");

  // Two unused binding roots normally need no slots. Incomplete loan
  // facts must keep both resident and prevent them sharing any storage.
  const auto frame = [&](bool unknown) {
    auto async = Frontend().analyze("frame.gti", "int main(){ return 0; }");
    if (!async.canGenerateCode() || async.mir.functionInstances().empty())
      return false;
    const auto target = std::ranges::find_if(
        async.mir.functionInstances(), [](const auto &row) {
          return row.body.entry && row.parameterTypes.empty();
        });
    if (target == async.mir.functionInstances().end())
      return false;
    auto &function = const_cast<MirFunctionInstance &>(*target);
    auto &f = function.body;
    f = {};
    f.kind = MirBodyKind::Function;
    f.async = true;
    f.entry = 1;
    f.blocks.resize(2);
    for (MirBlockId i = 1; i <= 2; ++i) {
      auto &block = f.blocks[i - 1];
      block.id = i;
      block.reachable = true;
    }
    f.blocks[0].terminator.kind = MirTerminatorKind::Suspend;
    f.blocks[0].terminator.target = 2;
    f.blocks[1].terminator.kind = MirTerminatorKind::Return;
    f.places = body.places;
    for (auto &place : f.places)
      place.type = SemanticType::Int32;
    f.loans = {{.id = 1, .source = 1}};
    if (unknown)
      f.loans[0].storedDependency = 99;
    if (lowerMirAsyncFrames(async.mir).empty() || !function.async)
      return false;
    const auto &slots = function.async->frame.slots;
    if (!unknown)
      return slots.empty();
    std::set<std::uint32_t> storage;
    for (const auto &slot : slots)
      storage.insert(slot.storage);
    return f.places[0].frameSlot && f.places[1].frameSlot &&
           slots.size() == 3 && storage.size() == 3;
  };
  expect(frame(false), "unused local slots stay off the frame");
  expect(frame(true), "unknown owners stay resident without sharing slots");
  return failures;
}
