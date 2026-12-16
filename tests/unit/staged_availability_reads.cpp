// The comparison that decides whether a staged closure or result may be
// reused: each recorded completion fact must still read the same.
#include "../../src/compiler/staged_availability_reads.h"
#include "unit_test.h"

#include <cstdio>
#include <set>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", message.c_str());
  }
}

struct World {
  std::set<const lang::Stmt *> analyzedFunctions;
  std::set<const lang::Stmt *> analyzedConstructors;
  std::set<const lang::Stmt *> visible;
  lang::StagedCompletionState completion;
  [[nodiscard]] lang::StagedDeclarationView view() const {
    return {.analyzed =
                [this](const lang::Stmt *declaration, bool constructor) {
                  return (constructor ? analyzedConstructors
                                      : analyzedFunctions)
                      .contains(declaration);
                },
            .visible =
                [this](const lang::Stmt *declaration) {
                  return visible.contains(declaration);
                }};
  }
};

} // namespace

GTI_UNIT_TEST(staged_availability_reads_refuse_each_changed_fact) {
  // Opaque declaration identities: only their addresses are compared.
  const int storage[3] = {};
  const auto *callee = reinterpret_cast<const lang::Stmt *>(&storage[0]);
  const auto *constructor = reinterpret_cast<const lang::Stmt *>(&storage[1]);
  const auto *unrelated = reinterpret_cast<const lang::Stmt *>(&storage[2]);
  World recorded;
  recorded.analyzedFunctions = {callee, unrelated};
  recorded.analyzedConstructors = {constructor};
  recorded.visible = {callee, constructor};
  recorded.completion = {.functions = {4, 7},
                         .visibleFunctions = {4},
                         .constructors = {2},
                         .visibleConstructors = {2}};
  const auto reads = lang::stagedAvailabilityReadsOf(
      {{callee, false}, {constructor, true}, {callee, false}},
      {{false, 4}, {true, 2}, {false, 9}}, recorded.view(),
      recorded.completion);
  expect(reads.declarations.size() == 2 && reads.completions.size() == 3,
         "repeated reads are recorded once");
  expect(lang::stagedAvailabilityReadsHold(reads, recorded.view(),
                                           recorded.completion),
         "unchanged facts hold");

  // A fact nothing read may change.
  World other = recorded;
  other.analyzedFunctions.erase(unrelated);
  other.completion.functions = {4, 7, 11};
  expect(
      lang::stagedAvailabilityReadsHold(reads, other.view(), other.completion),
      "completing or dropping an unread definition keeps the entry");

  // Each read fact, changed alone, refuses the entry.
  const auto refused = [&](World changed, const std::string &what) {
    expect(!lang::stagedAvailabilityReadsHold(reads, changed.view(),
                                              changed.completion),
           what + " refuses the entry");
  };
  World changed = recorded;
  changed.analyzedFunctions.erase(callee);
  refused(changed, "a consulted definition that is no longer analysed");
  changed = recorded;
  changed.analyzedConstructors.erase(constructor);
  refused(changed, "a consulted constructor that is no longer analysed");
  changed = recorded;
  changed.visible.erase(callee);
  refused(changed, "a consulted definition that is no longer visible");
  changed = recorded;
  changed.visible.insert(unrelated);
  expect(lang::stagedAvailabilityReadsHold(reads, changed.view(),
                                           changed.completion),
         "visibility of an unread definition keeps the entry");
  changed = recorded;
  changed.completion.functions = {4, 7, 9};
  refused(changed, "an HIR callee that becomes complete");
  changed = recorded;
  changed.completion.functions = {7};
  changed.completion.visibleFunctions = {};
  refused(changed, "an HIR callee that is no longer complete");
  changed = recorded;
  changed.completion.visibleFunctions = {};
  refused(changed, "an HIR callee that is no longer visible");
  changed = recorded;
  changed.completion.constructors = {};
  refused(changed, "an HIR constructor that is no longer complete");
  changed = recorded;
  changed.completion.visibleConstructors = {};
  refused(changed, "an HIR constructor that is no longer visible");

  auto inexact = reads;
  inexact.exact = false;
  expect(!lang::stagedAvailabilityReadsHold(inexact, recorded.view(),
                                            recorded.completion),
         "inexact reads never hold by themselves");
  return failures == 0 ? 0 : 1;
}
