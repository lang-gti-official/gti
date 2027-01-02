// Shared projections retain the exact field and its complete parameter group.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(mir_entry_field_inventory) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool condition, const char *name) {
    if (!condition) {
      std::cerr << name << '\n';
      ++failures;
    }
  };
  const auto analyze = [&](const char *source) {
    return Frontend().analyze("projected-stages.gti", source,
                              {library / "prelude.gti"}, {}, {library});
  };
  for (const auto *source : {R"gti(
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
struct Pair<lifetime a> { int&<a> first; int&<a> second; Pair(int&<a> x, int&<a> y) : first(x), second(y) {} };
int read<lifetime a>(Pair<a>& pair) { View<_> first{pair.first}; View<_> second{pair.second}; return first.value + second.value; }
int main() { int x=3; int y=4; Pair<_> pair{x,y}; return read(pair)-7; }
)gti",
                             R"gti(
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
struct Pair<lifetime a, lifetime b> { int&<a> first; int&<b> second; Pair(int&<a> x, int&<b> y) : first(x), second(y) {} };
int read<lifetime a, lifetime b>(Pair<a,b>& pair) { View<_> first{pair.first}; View<_> second{pair.second}; return first.value + second.value; }
int main() { int x=3; int y=4; Pair<_,_> pair{x,y}; return read(pair)-7; }
)gti",
                             R"gti(
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
struct Pair<lifetime a> { mut int&<a> value; Pair(mut int&<a> value) : value(value) {} };
int read<lifetime a>(Pair<a>& pair) { View<_> view{pair.value}; return view.value; }
int main() { mut int n=7; Pair<_> pair{n}; return read(pair)-7; }
)gti"}) {
    const auto result = analyze(source);
    require(result.canGenerateCode() &&
                lang::verifyMirProgram(result.mir).valid(),
            "shared parameter projection did not verify");
    if (!result.canGenerateCode())
      continue;
    size_t checked = 0;
    for (const auto &fn : result.mir.functionInstances()) {
      const auto *declaration = result.semantics.findFunction(fn.declaration);
      if (!declaration || declaration->qualifiedName != "read")
        continue;
      const auto &body = fn.body;
      std::vector<MirLoanId> children;
      for (const auto &candidate : body.loans) {
        if (candidate.kind != MirLoanKind::Stored || !candidate.parent)
          continue;
        auto *param = body.findLoan(candidate.parent);
        if (!param || param->kind != MirLoanKind::Parameter)
          continue;
        auto *group = body.findLoan(param->storedDependency);
        auto *place = body.findPlace(candidate.source);
        require(group && group->entry &&
                    candidate.storedDependency == group->id &&
                    candidate.access == AccessMode::ReadOnly && place &&
                    place->projections.size() == 3,
                "missing exact shared child");
        if (!group || group->designatedFields.empty() || !place ||
            place->projections.size() != 3)
          continue;
        const auto field = place->projections[1].field;
        require(children.empty()
                    ? field == group->designatedFields.front()
                    : group->additionalDependencies.size() == 1 &&
                          !group->additionalDependencies.front()
                               .designatedFields.empty() &&
                          group->additionalDependencies.front()
                                  .designatedFields.front() == field,
                "wrong field selected");
        auto reject = [&](auto change, const char *message) {
          auto copy = result.mir;
          auto *modified = findMirBody(copy, {MirBodyKind::Function, fn.id});
          auto &child =
              *const_cast<MirLoan *>(modified->findLoan(candidate.id));
          auto &stored = *const_cast<MirLoan *>(modified->findLoan(group->id));
          change(child, stored);
          // For all but the structural changes, only the identical code shows
          // that they are harmless: nothing reads the fields noted in a stored
          // loan.
          require(gti_test::refusedOrWithoutEffect(result, copy, message),
                  message);
        };
        reject([](auto &child, auto &) { child.access = AccessMode::Mutable; },
               "mutable result through shared entry");
        reject(
            [](auto &, auto &stored) {
              stored.access = stored.access == AccessMode::Mutable
                                  ? AccessMode::ReadOnly
                                  : AccessMode::Mutable;
            },
            "changed declared field access");
        reject([](auto &child, auto &) { child.storedDependency = 0; },
               "missing group dependency");
        if (!group->additionalDependencies.empty()) {
          reject([](auto &,
                    auto &stored) { stored.additionalDependencies.clear(); },
                 "omitted sibling");
          reject(
              [](auto &, auto &stored) {
                stored.additionalDependencies.front().designatedFields =
                    stored.designatedFields;
              },
              "duplicate entry field");
          reject(
              [](auto &, auto &stored) {
                stored.additionalDependencies.front().access =
                    AccessMode::Mutable;
              },
              "changed sibling access");
        }
        if (!children.empty()) {
          auto sibling = body.findLoan(children.front())->source;
          reject([&](auto &child, auto &) { child.source = sibling; },
                 "published sibling instead of staged source");
        }
        children.push_back(candidate.id);
        ++checked;
      }
    }
    require(checked == (std::string_view(source).find("pair.second") !=
                                std::string_view::npos
                            ? 2u
                            : 1u),
            "missing field cases");
  }
  return failures;
}
