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
FrontendResult analyze(const std::filesystem::path &root,
                       std::shared_ptr<const CheckedPackageEntries> entries,
                       Inspect inspect = {},
                       const std::string &text = application,
                       bool inspectionOnly = true,
                       SourceDebugProfile debug = SourceDebugProfile::None,
                       const std::string &kit = library) {
  const auto file = root / "kit.gti";
  SourceLoader loader;
  auto graph = loader.load(root / "main.gti", text, {}, {{file.string(), kit}},
                           {}, std::nullopt,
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
  options.sourceDebugProfile = debug;
  options.inspectMir = std::move(inspect);
  options.inspectionOnly = inspectionOnly;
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

  explicit Producer(const std::filesystem::path &root,
                    const std::string &text = application) {
    FrontendResult built = analyze(root, nullptr, {}, text);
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

// An analysis for the check alone has every body, so no row stands in for one:
// what `put` stores must show in its callers' verdicts, whatever its row says.
GTI_UNIT_TEST(region_relations_bindings) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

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

  const auto check = [&](std::string_view what, const auto &change) {
    auto entries = std::make_shared<CheckedPackageEntries>(*producer.entries);
    for (const std::string &symbol :
         {producer.put, producer.tagged, producer.constructor,
          producer.destructor})
      change(entries->relations, symbol);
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
            if (mir.checkedPackageDefinition(one->id))
              fail(what, "a function was bound");
          if (mir.regionRelations({MirBodyKind::Function, put->id}))
            fail(what, "a source body has the package's row");
          bool constructed = false, destroyed = false;
          for (const auto &one : hir.constructorInstances())
            constructed |= mir.packageConstructor(one.id) != nullptr;
          for (const auto &one : hir.destructorInstances())
            destroyed |= mir.packageDestructor(one.id) != nullptr;
          if (constructed || destroyed)
            fail(what, "a constructor or destructor was bound");
          int judged = 0;
          for (const auto &body : checkRegions(hir, mir, schemes).bodies) {
            judged += body.name == "alive" || body.name == "changed";
            if (body.name == "alive" && body.verdict != RegionVerdict::Accepted)
              fail(what, "rejected a caller that keeps the owner");
            if (body.name == "changed" &&
                body.verdict != RegionVerdict::Rejected)
              fail(what, "accepted a caller that changes the owner");
          }
          if (judged != 2)
            fail(what, "a caller was not judged");
        },
        application + changing);
    if (!inspected) {
      fail(what, "the application was not analysed");
      for (const Diagnostic &diagnostic : result.diagnostics)
        std::cerr << diagnostic.message << '\n';
    }
  };
  // The row of `put` has the pair that rejects `changed`.
  check("determined", [](PackageRelations &, const std::string &) {});
  check("numbered another way",
        [](PackageRelations &rows, const std::string &symbol) {
          rows[symbol] = determinedRegionRelations("another numbering",
                                                   rows[symbol].pairs);
        });
  check("without its pair",
        [](PackageRelations &rows, const std::string &symbol) {
          rows[symbol] = determinedRegionRelations(numbering, {});
        });
  check("missing", [](PackageRelations &rows, const std::string &symbol) {
    rows.erase(symbol);
  });
  check("undetermined", [](PackageRelations &rows, const std::string &symbol) {
    rows[symbol] = {};
  });

  // Today's compiler binds the entries whatever the rows say.
  auto entries = std::make_shared<CheckedPackageEntries>(*producer.entries);
  entries->relations.clear();
  const FrontendResult today = analyze(root, entries);
  const auto *put = function(today.hir, "put");
  if (!put || !today.mir.checkedPackageDefinition(put->id))
    fail("without the check", "a function was lowered from source");
  return failures;
}

// Where a build's own analysis lacks a body, its row answers for it, if it can.
GTI_UNIT_TEST(region_check_recorded_callees) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  const auto root = gti_test::temporaryDirectory();
  int failures = 0;
  const auto fail = [&](std::string_view what, std::string_view why) {
    std::cerr << what << ": " << why << '\n';
    ++failures;
  };
  // The compiler refuses `wrong` already; the check judges it all the same.
  const std::string text = R"(import "kit.gti";
void right<lifetime a>(mut kit::Slot<a>& slot, kit::View<a> next) {
  kit::put(slot, next);
}
void wrong<lifetime a, lifetime b>(mut kit::Slot<a>& slot, kit::View<b> next) {
  kit::put(slot, next);
}
struct Two { mut int first; mut int second; };
int parts() {
  mut Two two{.first = 1, .second = 2};
  int& kept = two.first;
  two.second = 3;
  return kept;
}
int main() {
  int x = parts();
  mut kit::Slot<_> slot{kit::View<_>(x)};
  right(slot, kit::View<_>(x));
  wrong(slot, kit::View<_>(x));
  return slot.get();
}
)";
  // A program with an error gets no entries.
  std::string producing = text;
  for (const std::string_view line :
       {"void wrong", "  wrong(slot, kit::View<_>(x));\n"}) {
    const auto first = producing.find(line);
    producing.erase(first, line.starts_with("void")
                               ? producing.find("}\n", first) + 2 - first
                               : line.size());
  }
  const Producer producer(root, producing);
  using Verdicts = std::map<std::string, RegionVerdict>;
  const auto judge = [&](std::shared_ptr<const CheckedPackageEntries> entries) {
    std::pair<Verdicts, RegionCheckReport> judged;
    (void)analyze(
        root, entries,
        [&](RegionSchemeProvider &schemes, const HirProgram &hir,
            const MirProgram &mir) {
          std::size_t bound = 0;
          for (const HirFunctionInstance &one : hir.functionInstances())
            bound += bool(mir.checkedPackageDefinition(one.id));
          if (bound != (entries ? 1 : 0))
            fail("the program", "has another number of bound functions");
          judged = {{}, checkRegions(hir, mir, schemes, true)};
          for (const RegionBodyReport &body : judged.second.bodies)
            judged.first[body.name] = body.verdict;
        },
        text, false);
    return judged;
  };
  const auto [whole, report] = judge(nullptr);
  RegionRelations stored;
  std::map<std::string, std::string> constraints;
  for (const RegionBodyReport &body : report.bodies) {
    constraints[body.name] = body.constraints;
    if (body.row.determined != (body.verdict == RegionVerdict::Accepted))
      fail(body.name, "has a row that does not fit its verdict");
    if (body.name == "put")
      stored = body.row;
  }
  if (!stored.determined || stored.pairs != RegionRelationPairs{{2, 1}} ||
      whole.at("right") != RegionVerdict::Accepted ||
      whole.at("wrong") != RegionVerdict::Rejected)
    fail("whole", "wrong verdicts or no row");

  const auto check = [&](std::string_view what, const RegionRelations &row,
                         RegionVerdict right, RegionVerdict wrong) {
    auto entries = std::make_shared<CheckedPackageEntries>(*producer.entries);
    // Only `put` is left out.
    entries->symbols = {producer.put};
    entries->relations = {{producer.put, row}};
    const auto [part, partial] = judge(entries);
    if (!part.contains("right") || !part.contains("wrong"))
      return fail(what, "a caller was not judged");
    if (part.at("right") != right || part.at("wrong") != wrong)
      fail(what, "gives other verdicts");
    if (right == RegionVerdict::Accepted && wrong == RegionVerdict::Rejected)
      for (const RegionBodyReport &body : partial.bodies)
        if (body.constraints.empty() ||
            constraints[body.name] != body.constraints)
          fail(body.name, "was given other constraints");
  };
  // The numbers of symbols change with a declaration that nothing else uses.
  const std::string first = "import \"kit.gti\";\n";
  const std::string moved = first + "struct Unused { int one; int two; };\n" +
                            text.substr(first.size());
  (void)analyze(
      root, nullptr,
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        for (const RegionBodyReport &body :
             checkRegions(hir, mir, schemes, true).bodies)
          if (const auto known = constraints.find(body.name);
              known != constraints.end() && known->second != body.constraints)
            fail(body.name, "has constraints that depend on its program");
      },
      moved, false);
  using enum RegionVerdict;
  check("stored", stored, Accepted, Rejected);
  RegionRelations changed = stored;
  changed.pairs.clear();
  check("without its pair", changed, Accepted, Accepted);
  changed = stored;
  changed.positions = determinedRegionRelations(numbering, {}).positions;
  check("numbered another way", changed, Unsupported, Unsupported);
  check("undetermined", {}, Unsupported, Unsupported);
  // An interface writes out the lifetimes that its source left to elision. A
  // body with written ones leaves nothing to its callers, so such a row only
  // counts without pairs.
  std::string written = library;
  const std::string put = "put(mut Slot<_>& slot, View<_> next) {\n"
                          "  if (100 / next.get() > 0) { slot.set(next); }\n";
  const auto place = written.find(put);
  if (place == std::string::npos)
    return failures + 1;
  written.replace(
      place, put.size(),
      "put<lifetime c, lifetime a, lifetime b>(mut Slot<a>&<c> "
      "slot, View<b> next) {\n  if (100 / next.get() > slot.get()) {}\n");
  RegionRelations named;
  (void)analyze(
      root, nullptr,
      [&](RegionSchemeProvider &schemes, const HirProgram &hir,
          const MirProgram &mir) {
        for (const RegionBodyReport &body :
             checkRegions(hir, mir, schemes, true).bodies)
          if (body.name == "put")
            named = body.row;
      },
      text, true, SourceDebugProfile::None, written);
  if (!named.determined || !named.pairs.empty() ||
      named.positions == stored.positions)
    fail("written lifetimes", "have no numbering of their own");
  check("written out", named, Accepted, Accepted);
  named.pairs = stored.pairs;
  check("written out with a pair", named, Unsupported, Unsupported);
  return failures;
}

// LC-10 also applies to a bound package function that takes and returns int.
GTI_UNIT_TEST(region_check_closed_callee) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  const auto root = gti_test::temporaryDirectory();
  const Producer producer(root);
  int failures = 0;
  const auto run = [&](const char *what, const PackageRelations *rows,
                       RegionVerdict expected) {
    std::shared_ptr<CheckedPackageEntries> entries;
    if (rows) {
      entries = std::make_shared<CheckedPackageEntries>(*producer.entries);
      entries->symbols = {producer.tagged};
      entries->relations = *rows;
    }
    RegionRelations checked;
    bool judged = false;
    (void)analyze(
        root, entries,
        [&](RegionSchemeProvider &schemes, const HirProgram &hir,
            const MirProgram &mir) {
          const auto *tagged = function(hir, "tagged");
          if (!tagged ||
              bool(mir.checkedPackageDefinition(tagged->id)) != bool(entries)) {
            std::cerr << what << ": unexpected package binding\n";
            ++failures;
            return;
          }
          for (const auto &body : checkRegions(hir, mir, schemes).bodies) {
            if (body.name == "tagged")
              checked = body.row;
            if (body.name == "main" && body.verdict == expected)
              judged = true;
          }
        },
        application, false);
    if (!judged) {
      std::cerr << what << ": unexpected verdict for the caller\n";
      ++failures;
    }
    return checked;
  };
  using enum RegionVerdict;
  const auto row = run("source", nullptr, Accepted);
  if (!row.determined || !row.pairs.empty())
    return failures + 1;
  PackageRelations rows;
  run("missing", &rows, Unsupported);
  rows[producer.tagged] = {};
  run("undetermined", &rows, Unsupported);
  rows[producer.tagged] = determinedRegionRelations(numbering, {});
  run("other signature", &rows, Unsupported);
  rows[producer.tagged] = row;
  run("checked", &rows, Accepted);
  return failures;
}

// An analysis for source facts can bind a body that another object defines. It
// has none and needs none; a body that is present still does.
GTI_UNIT_TEST(region_relations_source_facts) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  const auto root = gti_test::temporaryDirectory();
  const Producer producer(root);
  const FrontendResult result = analyze(root, producer.entries, {}, application,
                                        true, SourceDebugProfile::LexicalV1);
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
        before.constructors.begin()->second.facts ==
            after.constructors.begin()->second.facts ||
        before.destructors.begin()->second.facts ==
            after.destructors.begin()->second.facts) {
      std::cerr << "changed relations left a body's facts unchanged\n";
      ++failures;
    }
  }
  return failures;
}
