// What a caller's borrow check gets for a body that another object defines
// (RFC 0021, LC-7): the row's text, when a row is enough, and the source body
// when it is not.
#include "gti/region_relations.h"
#include "../temporary_directory.h"
#include "gti/application_functions.h"
#include "gti/compiled_scalar_unit.h"
#include "gti/frontend.h"
#include "gti/persistent_declaration.h"
#include "gti/region_check.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <functional>
#include <iostream>
#include <set>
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

// Each body divides: one that cannot fail gets no native entry.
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
// The compiler refuses this caller already; the check judges it all the same.
const std::string changing = R"(int changed() {
  int x = 1; mut int y = 2;
  mut kit::Slot<_> slot{kit::View<_>(x)};
  kit::put(slot, kit::View<_>(y));
  y = 3;
  return slot.get();
}
)";

using Inspect = std::function<void(RegionSchemeProvider &, const HirProgram &,
                                   const MirProgram &)>;

// Analyses the application against `entries` for the library, if any.
FrontendResult
analyze(const std::filesystem::path &root,
        std::shared_ptr<const CheckedPackageEntries> entries,
        Inspect inspect = {},
        std::set<std::pair<std::string, std::size_t>> sources = {},
        const std::string &text = application) {
  const auto file = root / "kit.gti";
  SourceLoader loader;
  auto graph = loader.load(root / "main.gti", text, {},
                           {{file.string(), library}}, {}, std::nullopt,
                           {{.identity = "kit-1",
                             .name = "kit",
                             .packageRoot = root,
                             .sourceRoot = root}});
  for (const Diagnostic &diagnostic : loader.errors())
    std::cerr << diagnostic.message << '\n';
  if (entries)
    graph.attachPackageEntries(graph.sourceUnitForPath(file.string()),
                               std::move(entries));
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  options.inspectMir = std::move(inspect);
  options.relationSources = std::move(sources);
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

// The library's own entries, with a determined row for each that relates
// nothing, as a producer writes them once every body was checked.
struct Producer {
  std::shared_ptr<CheckedPackageEntries> entries =
      std::make_shared<CheckedPackageEntries>();
  std::string put, tagged, constructor, destructor;

  explicit Producer(const std::filesystem::path &root) {
    FrontendResult built = analyze(root, nullptr);
    for (const Diagnostic &diagnostic : built.diagnostics)
      std::cerr << diagnostic.message << '\n';
    MirProgram mir = built.mir;
    const auto accept = [&](MirBodyKind kind, std::size_t id) {
      mir.recordRegionRelations({kind, id},
                                determinedRegionRelations(numbering, {}));
    };
    for (const auto &row : built.hir.functionInstances())
      accept(MirBodyKind::Function, row.id);
    for (const auto &row : built.hir.constructorInstances())
      accept(MirBodyKind::Constructor, row.id);
    for (const auto &row : built.hir.destructorInstances())
      accept(MirBodyKind::Destructor, row.id);
    if (const auto *store = function(built.hir, "put"))
      mir.recordRegionRelations({MirBodyKind::Function, store->id},
                                determinedRegionRelations(numbering, {{2, 1}}));
    entries->scope = "kit-scope";
    std::map<SymbolId, std::string> roots;
    const auto rows = projectPackageEntries(
        built.sourceGraph, built.semantics, built.hir, mir, entries->scope,
        entries->storage, entries->retentions, entries->relations, roots);
    for (const auto &[id, symbol] : rows.functions) {
      entries->symbols.insert(symbol);
      const auto &row = built.hir.functionInstances()[id - 1];
      if (row.source->name().lexeme == "put")
        put = symbol;
      if (row.source->name().lexeme == "tagged")
        tagged = symbol;
    }
    for (const auto &[id, symbol] : rows.constructors) {
      entries->symbols.insert(symbol);
      constructor = symbol;
    }
    for (const auto &[id, symbol] : rows.destructors) {
      entries->symbols.insert(symbol);
      destructor = symbol;
    }
  }
};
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
  expect(decodeRegionRelations(encodeRegionRelations({})) == RegionRelations{},
         "an undetermined row does not read back");
  for (const std::string &bad :
       {std::string(), std::string("?1:0"), row.positions.substr(1),
        row.positions + " ", row.positions + " 1",
        row.positions + " 1:", row.positions + " 1:x", row.positions + " 01:0",
        row.positions + " 2:0 1:0", row.positions + " 1:0 1:0",
        row.positions + " 18446744073709551615:0",
        row.positions + " 1:18446744073709551615", row.positions + " 1:staticx",
        'G' + row.positions.substr(1)})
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
  // Without a lifetime there is nothing that a body could relate.
  expect(regionRelationsForCall(nullptr, "", 0) == RegionRelationPairs{},
         "a signature without lifetimes needs a row");
  return failures;
}

// A checking analysis binds an entry only if its row is enough. Without it,
// the caller is judged by the source body: it keeps the owner alive or not.
GTI_UNIT_TEST(region_relations_bindings) {
  const auto root = gti_test::temporaryDirectory();
  const Producer producer(root);
  int failures = 0;
  const auto fail = [&](std::string_view what, std::string_view why) {
    std::cerr << what << ": " << why << '\n';
    ++failures;
  };
  for (const auto &[name, symbol] :
       {std::pair("put", producer.put), std::pair("tagged", producer.tagged),
        std::pair("constructor", producer.constructor),
        std::pair("destructor", producer.destructor)})
    if (symbol.empty())
      fail(name, "has no native entry");
  if (producer.entries->relations.size() != producer.entries->symbols.size())
    fail("producer", "an entry has no row");
  if (failures != 0)
    return failures;

  const auto check =
      [&](std::string_view what, const auto &change, bool bound,
          std::set<std::pair<std::string, std::size_t>> sources = {}) {
        auto entries =
            std::make_shared<CheckedPackageEntries>(*producer.entries);
        for (const std::string &symbol :
             {producer.put, producer.tagged, producer.constructor,
              producer.destructor})
          change(entries->relations, symbol);
        const auto expected = entries->relations;
        bool inspected = false;
        const FrontendResult result = analyze(
            root, entries,
            [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                const MirProgram &mir) {
              inspected = true;
              const auto *put = function(hir, "put");
              const auto *tagged = function(hir, "tagged");
              if (!put || !tagged)
                return fail(what, "the application lost a call");
              for (const auto *one : {put, tagged})
                if (mir.checkedPackageDefinition(one->id) != bound)
                  fail(what, bound ? "a function was lowered from source"
                                   : "a function was bound");
              const auto *row =
                  mir.regionRelations({MirBodyKind::Function, put->id});
              if (bound && (!row || *row != expected.at(producer.put)))
                fail(what, "the caller does not see the row");
              if (!bound && row)
                fail(what, "a source body has the package's row");
              if (bound)
                return; // `Tag` is not reached.
              bool constructed = false, destroyed = false;
              for (const auto &one : hir.constructorInstances())
                constructed |= mir.packageConstructor(one.id) != nullptr;
              for (const auto &one : hir.destructorInstances())
                destroyed |= mir.packageDestructor(one.id);
              if (constructed || destroyed)
                fail(what, "a constructor or destructor was bound");
              int judged = 0;
              for (const auto &body : checkRegions(hir, mir, schemes).bodies) {
                judged += body.name == "alive" || body.name == "changed";
                if (body.name == "alive" &&
                    body.verdict != RegionVerdict::Accepted)
                  fail(what, "rejected a caller that keeps the owner");
                if (body.name == "changed" &&
                    body.verdict != RegionVerdict::Rejected)
                  fail(what, "accepted a caller that changes the owner");
              }
              if (judged != 2)
                fail(what, "a caller was not judged");
            },
            std::move(sources), application + changing);
        if (!inspected) {
          fail(what, "the application was not analysed");
          for (const Diagnostic &diagnostic : result.diagnostics)
            std::cerr << diagnostic.message << '\n';
        }
      };
  const auto keep = [](PackageRelations &, const std::string &) {};
  check("determined", keep, true);
  check(
      "missing",
      [](PackageRelations &rows, const std::string &symbol) {
        rows.erase(symbol);
      },
      false);
  check(
      "undetermined",
      [](PackageRelations &rows, const std::string &symbol) {
        rows[symbol] = {};
      },
      false);
  std::set<std::pair<std::string, std::size_t>> sources;
  for (const std::string_view name : {"put(", "tagged(", "Tag(int", "Tag()"})
    sources.emplace((root / "kit.gti").string(), library.find(name));
  check("named by the check", keep, false, sources);

  // Today's compiler binds the entries whatever the rows say.
  auto entries = std::make_shared<CheckedPackageEntries>(*producer.entries);
  entries->relations.clear();
  const FrontendResult today = analyze(root, entries);
  const auto *put = function(today.hir, "put");
  if (!put || !today.mir.checkedPackageDefinition(put->id))
    fail("without the check", "a function was lowered from source");
  return failures;
}

// The check asks for source facts, which a body that another object defines
// does not have. It needs none; a body that is present still does.
GTI_UNIT_TEST(region_relations_source_facts) {
  const auto root = gti_test::temporaryDirectory();
  const Producer producer(root);
  const FrontendResult result = analyze(
      root, producer.entries,
      [](RegionSchemeProvider &, const HirProgram &, const MirProgram &) {});
  int failures = 0;
  const auto expect = [&](bool value, std::string_view what) {
    if (!value) {
      std::cerr << what << '\n';
      ++failures;
    }
  };
  expect(result.mirValid && result.diagnostics.empty(),
         "the program with a bound function is not valid");
  auto &rows = const_cast<std::vector<HirFunctionInstance> &>(
      result.hir.functionInstances());
  HirFunctionInstance *bound = nullptr, *present = nullptr;
  for (HirFunctionInstance &row : rows)
    if (row.source && row.source->body())
      (row.bodyOmitted ? bound : present) = &row;
  if (!bound || !present) {
    std::cerr << "no bound or no present function\n";
    return 1;
  }
  const auto valid = [&] {
    return verifyHirSourceDebug(result.semantics, result.hir).valid();
  };
  expect(!bound->body.sourceDebug.tables && valid(),
         "a bound function needs source facts");
  bound->bodyOmitted = false;
  expect(!valid(), "a present body without source facts was accepted");
  bound->bodyOmitted = true;
  const auto saved = bound->body.sourceDebug;
  bound->body.sourceDebug = present->body.sourceDebug;
  expect(!valid(), "a bound function with source facts was accepted");
  bound->body.sourceDebug = saved;
  return failures;
}

// An incremental build checks a caller again when what it relied on changes:
// a body's facts name its relations.
GTI_UNIT_TEST(region_relations_facts) {
  const auto root = gti_test::temporaryDirectory();
  const FrontendResult built = analyze(root, nullptr);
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
