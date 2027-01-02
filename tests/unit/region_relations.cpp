// What a caller's borrow check gets for a body that another object defines
// (RFC 0021, LC-7): the row's text, and when a row is enough.
#include "gti/region_relations.h"
#include "../temporary_directory.h"
#include "gti/application_functions.h"
#include "gti/frontend.h"
#include "gti/persistent_declaration.h"
#include "gti/region_check.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace lang;

const std::string numbering = "1 of a signature with three positions";

bool rejects(const std::string &text) {
  try {
    (void)decodeRegionRelations(text);
  } catch (const std::invalid_argument &) {
    return true;
  }
  return false;
}

const std::string library = R"(export module kit;
export namespace kit {
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
class Slot<lifetime a> {
  mut View<a> item;
public:
  Slot(View<a> item) : item(item) {}
  void set(View<a> next) mut { this.item = next; }
  int get() { return this.item.get(); }
};
class Tag {
  mut int value;
public:
  Tag(int value) : value(100 / value) {}
  ~Tag() { this.value = 1 / this.value; }
  int get() { return this.value; }
};
void put(mut Slot<_>& slot, View<_> next) {
  if (100 / next.get() > 0) { slot.set(next); }
}
int tagged(int value) { Tag tag{value}; return 100 / tag.get(); }
}
)";
const std::string application = R"(import "kit.gti";
int alive() {
  int x = 1; int y = 2;
  mut kit::Slot<_> slot{kit::View<_>(x)};
  kit::put(slot, kit::View<_>(y));
  return slot.get();
}
int main() { return alive() + kit::tagged(1); }
)";

FrontendResult analyze(const std::filesystem::path &root) {
  const auto file = root / "kit.gti";
  SourceLoader loader;
  auto graph = loader.load(root / "main.gti", application, {},
                           {{file.string(), library}}, {}, std::nullopt,
                           {{.identity = "kit-1",
                             .name = "kit",
                             .packageRoot = root,
                             .sourceRoot = root}});
  for (const Diagnostic &diagnostic : loader.errors())
    std::cerr << diagnostic.message << '\n';
  FrontendOptions options;
  options.lowerReachableOnly = true;
  return Frontend(options).analyzeLoaded(root / "main.gti", std::move(graph),
                                         loader.sources());
}

const HirFunctionInstance *function(const HirProgram &hir,
                                    std::string_view name) {
  for (const HirFunctionInstance &instance : hir.functionInstances())
    if (instance.source && instance.source->name().lexeme == name)
      return &instance;
  return nullptr;
}

} // namespace

// Only a determined row in the caller's own numbering answers for a body.
GTI_UNIT_TEST(region_relations_rows) {
  int failures = 0;
  const auto expect = [&](bool value, std::string_view what) {
    if (!value) {
      std::cerr << what << '\n';
      ++failures;
    }
  };
  const RegionRelations row = determinedRegionRelations(
      numbering, {{2, 0}, {1, staticRelationPosition}, {2, 0}});
  const RegionRelationPairs pairs{{1, staticRelationPosition}, {2, 0}};
  expect(row.pairs == pairs, "pairs are not in one order");
  const std::string text = encodeRegionRelations(row);
  expect(text == row.positions + " 1:static 2:0", text);
  expect(decodeRegionRelations(text) == row, "a row does not read back");
  RegionRelations lending = row;
  lending.lends = true;
  const std::string lent = encodeRegionRelations(lending);
  expect(lent == text + " lends", lent);
  expect(decodeRegionRelations(lent) == lending,
         "a row that lends does not read back");
  expect(decodeRegionRelations(encodeRegionRelations({})) == RegionRelations{},
         "an undetermined row does not read back");
  for (const std::string &bad :
       {std::string(), std::string("?1:0"), row.positions.substr(1),
        row.positions + " ", row.positions + " 1",
        row.positions + " 1:", row.positions + " 1:x", row.positions + " 01:0",
        row.positions + " 2:0 1:0", row.positions + " 1:0 1:0",
        row.positions + " 18446744073709551615:0",
        row.positions + " 1:18446744073709551615", row.positions + " 1:staticx",
        row.positions + " lend", row.positions + " lends 1:0",
        row.positions + " lends lends", 'G' + row.positions.substr(1)})
    expect(rejects(bad), "read: " + bad);

  expect(regionRelationsForCall(&row, numbering, 3) == pairs,
         "a determined row is not used");
  expect(!regionRelationsForCall(nullptr, numbering, 3), "no row was enough");
  const RegionRelations unknown;
  expect(!regionRelationsForCall(&unknown, numbering, 3),
         "an undetermined row was enough");
  expect(!regionRelationsForCall(&row, "2 of three positions", 3),
         "a row with another numbering was used");
  expect(!regionRelationsForCall(&row, numbering, 2),
         "a row that names a missing position was used");
  // No positions and a checked empty set differ from a missing judgment.
  const auto closed = determinedRegionRelations("no positions", {});
  expect(regionRelationsForCall(&closed, "no positions", 0) ==
             RegionRelationPairs{},
         "a checked body without lifetimes lost its row");
  expect(!regionRelationsForCall(nullptr, "no positions", 0),
         "a missing body with no positions was trusted");
  expect(!regionRelationsForCall(&unknown, "no positions", 0),
         "an undetermined body with no positions was trusted");
  expect(!regionRelationsForCall(&closed, "another signature", 0),
         "a body with no positions used a different signature");
  expect(!regionRelationsForCall(&row, numbering, 0),
         "a body with no positions used a row that refers to one");
  return failures;
}

// An incremental build checks a caller again when what it relied on changes:
// a body's facts name its relations.
GTI_UNIT_TEST(region_relations_facts) {
  const auto root = gti_test::temporaryDirectory();
  const FrontendResult built = analyze(root);
  const auto facts = [&](const RegionRelations &row) {
    MirProgram mir = built.mir;
    for (const auto &one : built.hir.functionInstances())
      mir.recordRegionRelations({MirBodyKind::Function, one.id}, row);
    for (const auto &one : built.hir.constructorInstances())
      mir.recordRegionRelations({MirBodyKind::Constructor, one.id}, row);
    for (const auto &one : built.hir.destructorInstances())
      mir.recordRegionRelations({MirBodyKind::Destructor, one.id}, row);
    return applicationBodies(built.semantics, built.sourceGraph, built.hir,
                             mir);
  };
  const auto before = facts(determinedRegionRelations(numbering, {}));
  const auto same = facts(determinedRegionRelations(numbering, {}));
  int failures = 0;
  for (const RegionRelations &row :
       {determinedRegionRelations(numbering, {{2, 1}}),
        determinedRegionRelations(numbering, {}, true),
        determinedRegionRelations("another numbering", {}),
        RegionRelations{}}) {
    const auto after = facts(row);
    const auto *put = function(built.hir, "put");
    if (!put || before.functions.at(put->id).facts.empty() ||
        before.functions.at(put->id).facts !=
            same.functions.at(put->id).facts ||
        before.functions.at(put->id).facts ==
            after.functions.at(put->id).facts ||
        before.constructors.empty() || before.destructors.empty() ||
        before.constructors.begin()->second ==
            after.constructors.begin()->second ||
        before.destructors.begin()->second ==
            after.destructors.begin()->second) {
      std::cerr << "changed relations left a body's facts unchanged\n";
      ++failures;
    }
  }
  return failures;
}
