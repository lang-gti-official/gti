// Projected stores use canonical provider slots; aliases/elision are not
// guessed.
#include "../../src/compiler/projected_store_regions.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "gti/parser.h"
#include "gti/semantic_analyzer.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace lang;
const std::string declarations = R"(
struct View<lifetime a> {
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
struct Pair<lifetime a, lifetime b> {
  mut View<a> first;
  mut View<b> second;
  Pair(int&<a> first, int&<b> second) : first(View<a>(first)), second(View<b>(second)) {}
};
struct Layer<lifetime a, lifetime b> {
  mut Pair<a,b> pair;
  Layer(int&<a> first, int&<b> second) : pair(Pair<a,b>(first,second)) {}
};
using Turned<lifetime p, lifetime q> = Pair<q,p>;
struct Box<T> { mut T item; };
struct Elided<lifetime a> {
  int& value;
  Elided(int& value) : value(value) {}
};
struct Two {
  int& first;
  int& second;
  Two(int& first, int& second) : first(first), second(second) {}
};
namespace canonical {
struct Same<lifetime a, lifetime b> {
  mut View<a> first;
  mut View<b> second;
  Same(int&<a> first, int&<b> second) : first(View<a>(first)), second(View<b>(second)) {}
};
}
namespace aliases {
using Same<lifetime p, lifetime q> = canonical::Same<q,p>;
}
)";

// Damage only an owned copy; all unaffected provider operations stay real.
struct ChangedScheme final : RegionSchemeProvider {
  RegionSchemeProvider &base;
  RegionScheme changed;
  ChangedScheme(RegionSchemeProvider &base, RegionScheme changed)
      : base(base), changed(std::move(changed)) {}
  PersistentInstanceIdentities
  instanceIdentities(const HirProgram &p) const override {
    return base.instanceIdentities(p);
  }
  const RegionScheme &regionScheme(const SchemeOwner &owner) override {
    return owner == changed.owner ? changed : base.regionScheme(owner);
  }
  RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) override {
    return base.substituteRegionTypes(types, substitution, repeated, fresh);
  }
  RegionTypes freshRegionType(const SemanticType &type,
                              const RegionSource &fresh) override {
    return base.freshRegionType(type, fresh);
  }
  RegionTypes instanceRegionType(const SemanticType &type,
                                 const RegionSource &fresh) override {
    return base.instanceRegionType(type, fresh);
  }
  const RegionScheme &lambdaScheme(const SemanticType &type) override {
    return base.lambdaScheme(type);
  }
  WrittenLocal writtenLocalType(const SchemeOwner &owner,
                                const VariableDecl &local,
                                const RegionSource &fresh) override {
    return base.writtenLocalType(owner, local, fresh);
  }
  WrittenRegions writtenRegions(const SchemeOwner &owner, const Expr &expr,
                                const RegionSource &fresh) override {
    return base.writtenRegions(owner, expr, fresh);
  }
  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind) override {
    return base.intrinsicDeclarations(kind);
  }
  std::vector<const Stmt *> declarations() override {
    return base.declarations();
  }
};

using SlotNames = std::vector<std::pair<std::string, std::string>>;
int check(std::string_view what, const std::string &function,
          std::vector<std::string> destinationFields,
          std::vector<std::string> sourceFields, const SlotNames &expected,
          bool expectMayRetain = true, bool distinctElided = false,
          std::size_t expectedObservations = 1,
          std::optional<std::size_t> canonicalSourceSlot = std::nullopt) {
  int failures = 0;
  const auto fail = [&](std::string_view why) {
    ++failures;
    std::cerr << what << ": " << why << '\n';
  };
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.recordProjectedStores = true;
  // The mapping is inspectable for a known lifetime rejection too. This is not
  // an acceptance test: all ordinary diagnostics and borrow checks stay owed.
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2045" || error.code == "GTI-S2127";
  };
  std::size_t found = 0;
  options.inspectSemantics = [&](SemanticVisitor &semantics,
                                 const FrontendResult &) {
    const auto &model = semantics.model();
    if (expectMayRetain) {
      bool retained = false;
      for (const auto *declaration : semantics.declarations()) {
        const auto *function = stmtAs<FunctionDecl>(declaration);
        if (!function || function->name().lexeme != "store")
          continue;
        const auto *info = model.findFunction(*function);
        retained =
            info && std::ranges::any_of(
                        info->declaredStores, [](const DeclaredStore &store) {
                          return store.destination == 1 && store.source == 2 &&
                                 store.permitted && store.assumed;
                        });
      }
      if (!retained)
        fail("conservative may-retain missing even when observation withheld");
    }

    for (const auto &[expression, row] : model.projectedStoreObservations()) {
      if (!row.owner || row.owner->name().lexeme != "store")
        continue;
      ++found;
      if (row.assignment != expression || !row.value ||
          row.destination.parameter != 1)
        fail("wrong assignment or destination identity");
      const auto names = [](const auto &fields) {
        std::vector<std::string> result;
        for (const auto *field : fields)
          result.push_back(field->name().lexeme);
        return result;
      };
      if (names(row.destination.fields) != destinationFields ||
          row.destination.fieldOwners.size() != destinationFields.size())
        fail("wrong destination projection");
      if (!sourceFields.empty() &&
          (!row.source || row.source->parameter != 2 ||
           names(row.source->fields) != sourceFields ||
           row.source->fieldOwners.size() != sourceFields.size()))
        fail("wrong source projection");
      const auto mapped = mapProjectedStoreRegions(semantics, model, row);
      if (mapped.has_value() != !expected.empty()) {
        fail("wrong mapping availability");
      } else if (mapped) {
        const auto &body = semantics.regionScheme(mapped->owner);
        const auto label = [&](SchemeRegion region) {
          if (region >= body.regions.size())
            return std::string("<foreign>");
          const auto &info = body.regions[region];
          return info.kind == SchemeRegionKind::Static ? std::string("static")
                 : info.kind == SchemeRegionKind::Elided
                     ? std::string("<elided>")
                     : info.name;
        };
        SlotNames actual;
        for (const auto &slot : mapped->slots) {
          actual.emplace_back(label(slot.source), label(slot.destination));
          if (distinctElided && actual.back().first == "<elided>" &&
              actual.back().second == "<elided>" &&
              slot.source == slot.destination)
            fail("independent elided slots were merged");
        }
        if (actual != expected)
          fail("canonical alias/elision slot identities differ");
        // Assert IDs and paths independently of display names. Whole-object
        // controls must enumerate exactly the canonical parameter referents.
        if (distinctElided) {
          const auto inner = [](const RegionType *type) {
            while (type->erased.kind == SemanticType::Reference) {
              if (type->arguments.size() != 1)
                return static_cast<const RegionType *>(nullptr);
              type = &type->arguments.front();
            }
            return type;
          };
          if (body.parameters.size() != 2) {
            fail("wrong canonical parameter count");
          } else {
            const auto *out = inner(&body.parameters[0]);
            const auto *in = inner(&body.parameters[1]);
            if (!out || !in || !out->arguments.empty() ||
                !in->arguments.empty() ||
                out->regions.size() != expected.size() ||
                in->regions.size() != expected.size() ||
                mapped->slots.size() != expected.size()) {
              fail("whole-object canonical slot shape differs");
            } else {
              std::vector<SchemeRegion> fresh;
              for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto &slot = mapped->slots[i];
                if (!slot.arguments.empty() || slot.slot != i ||
                    slot.source != in->regions[i] ||
                    slot.destination != out->regions[i])
                  fail("wrong canonical occurrence path or ID");
                for (auto id : {slot.source, slot.destination})
                  if (id < body.regions.size() &&
                      body.regions[id].kind == SchemeRegionKind::Elided) {
                    if (id == staticSchemeRegion ||
                        std::ranges::find(fresh, id) != fresh.end())
                      fail(
                          "fresh field slots collided with static or siblings");
                    fresh.push_back(id);
                  }
              }
            }
          }
        } else if (mapped->slots.size() == 1) {
          const auto &slot = mapped->slots.front();
          if (canonicalSourceSlot) {
            const RegionType *input =
                body.parameters.size() > 1 ? &body.parameters[1] : nullptr;
            while (input && input->erased.kind == SemanticType::Reference)
              input = input->arguments.size() == 1 ? &input->arguments.front()
                                                   : nullptr;
            if (!input || *canonicalSourceSlot >= input->regions.size() ||
                slot.source != input->regions[*canonicalSourceSlot])
              fail("fresh source did not preserve its exact canonical input "
                   "slot");
          }
          if (!slot.arguments.empty() || slot.slot != 0)
            fail("View slot has wrong canonical path");
          const auto exactNamed = [&](const std::string &name,
                                      SchemeRegion id) {
            if (name == "static")
              return id == staticSchemeRegion;
            if (name == "<elided>")
              return id != staticSchemeRegion && id < body.regions.size() &&
                     body.regions[id].kind == SchemeRegionKind::Elided;
            std::optional<SchemeRegion> canonical;
            for (SchemeRegion i = 0; i < body.regions.size(); ++i)
              if (body.regions[i].name == name) {
                if (canonical)
                  return false;
                canonical = i;
              }
            return canonical && *canonical == id;
          };
          if (!exactNamed(expected.front().first, slot.source) ||
              !exactNamed(expected.front().second, slot.destination))
            fail("wrong static/fresh/named canonical ID");
        }
        // Replay with the same provider must not allocate new identities.
        const auto repeated = mapProjectedStoreRegions(semantics, model, row);
        if (!repeated || repeated->source != mapped->source ||
            repeated->destination != mapped->destination ||
            repeated->slots.size() != mapped->slots.size() ||
            !std::equal(repeated->slots.begin(), repeated->slots.end(),
                        mapped->slots.begin(),
                        [](const auto &a, const auto &b) {
                          return a.arguments == b.arguments &&
                                 a.slot == b.slot && a.source == b.source &&
                                 a.destination == b.destination;
                        }))
          fail("mapping allocated or changed canonical regions");
        if (body.parameters.size() < 2 ||
            body.parameters[1].arguments.empty() ||
            body.parameters[1].erased.arguments.empty()) {
          fail("missing reference parameter for damaged shape controls");
        } else {
          ChangedScheme damaged(semantics, body);
          auto &nested = damaged.changed.parameters[1].arguments.front();
          auto &description = const_cast<RegionBinder::Description &>(
              nested.binder.printable());
          description.bounds.push_back(
              {staticSchemeRegion, staticSchemeRegion});
          if (!nested.binder.empty() ||
              mapProjectedStoreRegions(damaged, model, row))
            fail("empty binder with nonempty bounds was mapped");
          damaged.changed = body;
          damaged.changed.parameters[1].erased.arguments.front() =
              SemanticType::Int32;
          if (mapProjectedStoreRegions(damaged, model, row))
            fail("nested erased shape mismatch was mapped");
        }
        auto changed = row;
        if (mapProjectedStoreRegions(semantics, model, changed))
          fail("a detached copy was treated as a fresh observation");
        if (what == "nested sibling mismatch") {
          changed.source->fields = row.destination.fields;
          if (mapProjectedStoreRegions(semantics, model, changed))
            fail("a same-typed sibling was substituted");
          changed = row;
        }
        changed.source->parameter = body.parameters.size() + 1;
        if (mapProjectedStoreRegions(semantics, model, changed))
          fail("nonexistent source parameter was mapped");
        if (!row.source->fields.empty()) {
          changed = row;
          changed.source->fieldOwners.front() = SemanticType::Unknown;
          if (mapProjectedStoreRegions(semantics, model, changed))
            fail("wrong concrete field owner was mapped");
          changed = row;
          changed.source->fields.front() = nullptr;
          if (mapProjectedStoreRegions(semantics, model, changed))
            fail("missing field declaration was mapped");
        }
      }
      const auto *info = model.findFunction(*row.owner);
      if (!info || (expectMayRetain &&
                    !std::ranges::any_of(
                        info->declaredStores, [](const DeclaredStore &store) {
                          return store.destination == 1 && store.source == 2 &&
                                 store.permitted && store.assumed;
                        })))
        fail("conservative root-level may-retain row changed");
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "projected_store_slots.gti",
      declarations + function + "\nint main() { return 0; }\n",
      {root / "prelude.gti"}, {}, {root});
  if (!result.semanticValid)
    fail("unexpected semantic refusal before inspection");
  if (found != expectedObservations)
    fail("wrong number of store observations");
  return failures;
}
} // namespace

GTI_UNIT_TEST(projected_store_slots) {
  gti_unit::useEarlierBorrowCheck(
      "loan records, which the native check does not read");

  int failures = 0;
  failures += check("nested sibling mismatch", R"(
void store<lifetime a, lifetime b>(mut Layer<a,b>& out, Layer<a,b>& input) {
  out.pair.first = input.pair.second;
})",
                    {"pair", "first"}, {"pair", "second"}, {{"b", "a"}});
  failures += check("grouping preserves a deep source projection",
                    "void store<lifetime a, lifetime b>(mut Layer<a,b>& out, "
                    "Layer<a,b>& input) { out.pair.first = " +
                        std::string(32, '(') + "input.pair.second" +
                        std::string(32, ')') + "; }",
                    {"pair", "first"}, {"pair", "second"}, {{"b", "a"}});
  failures += check("same precise slot", R"(
void store<lifetime a, lifetime b>(mut Layer<a,b>& out, Layer<a,b>& input) {
  out.pair.second = input.pair.second;
})",
                    {"pair", "second"}, {"pair", "second"}, {{"b", "b"}});
  failures += check("alias reverses its written parameters", R"(
void store<lifetime a, lifetime b>(mut Pair<a,b>& out, Turned<a,b>& input) {
  out.first = input.first;
})",
                    {"first"}, {"first"}, {{"b", "a"}});
  failures += check("same-spelled alias still reverses parameters", R"(
void store<lifetime a, lifetime b>(mut canonical::Same<a,b>& out,
                                 aliases::Same<a,b>& input) {
  out.first = input.first;
})",
                    {"first"}, {"first"}, {{"b", "a"}});
  failures += check("concrete nested type substitution", R"(
void store<lifetime a, lifetime b>(mut Box<Pair<a,b>>& out,
                                 Box<Turned<a,b>>& input) {
  out.item.first = input.item.first;
})",
                    {"item", "first"}, {"item", "first"}, {{"b", "a"}});
  failures += check("placeholder has a canonical fresh identity", R"(
void store<lifetime a, lifetime b>(mut Layer<a,b>& out, Layer<a,_>& input) {
  out.pair.first = input.pair.second;
})",
                    {"pair", "first"}, {"pair", "second"}, {{"<elided>", "a"}},
                    true, false, 1, 1);
  failures += check("unnamed field is not the written class lifetime", R"(
void store<lifetime a>(mut Elided<a>& out, Elided<a>& input) { out = input; }
)",
                    {}, {}, {{"a", "a"}, {"<elided>", "<elided>"}}, true, true);
  failures +=
      check("two unnamed storage slots remain independent", R"(
void store(mut Two& out, Two& input) { out = input; }
)",
            {}, {}, {{"<elided>", "<elided>"}, {"<elided>", "<elided>"}}, false,
            true);
  failures += check("genuinely static source", R"(
void store<lifetime a>(mut View<a>& out, Pair<a,static>& input) {
  out = input.second;
})",
                    {}, {"second"}, {{"static", "a"}});
  failures += check("constructor transfer remains pending", R"(
void store<lifetime a, lifetime b>(mut View<a>& out, Pair<a,b>& input)
    requires outlives<b,a> { out = View<_>(input.second.value); }
)",
                    {}, {}, {}, true, false, 0);
  failures += check("inferred local remains pending", R"(
void store<lifetime a, lifetime b>(mut View<a>& out, Pair<a,b>& input)
    requires outlives<b,a> {
  View<_> temporary = View<_>(input.second.value);
  out = temporary;
})",
                    {}, {}, {});
  failures += check("mutable local retains every possible source", R"(
void store<lifetime a, lifetime b>(mut View<a>& out, Pair<a,b>& input) {
  mut View<_> temporary = View<_>(input.first.value);
  temporary = View<_>(input.second.value);
  out = temporary;
})",
                    {}, {}, {});
  failures += check("empty mapping gives no authorization", R"(
struct Empty {};
void store(mut Empty& out, Empty& input) { out = input; }
)",
                    {}, {}, {}, false);
  failures +=
      check("same-type operator assignment does not prove slot transfer", R"(
struct Replacing<lifetime a> {
  int&<a> value;
  Replacing(int&<a> value) : value(value) {}
  void operator=(Replacing<a>& other) mut {}
};
void store<lifetime a>(mut Replacing<a>& out, Replacing<a>& input) {
  out = input;
})",
            {}, {}, {}, false, false, 0);
  failures += check("same-type projected operator assignment is excluded", R"(
struct Replacing<lifetime a> {
  int&<a> value;
  Replacing(int&<a> value) : value(value) {}
  void operator=(Replacing<a>& other) mut {}
};
struct Holder<lifetime a> {
  mut Replacing<a> field;
  Holder(Replacing<a> source) : field(source) {}
};
void store<lifetime a>(mut Holder<a>& out, Holder<a>& input) {
  out.field = input.field;
})",
                    {}, {}, {}, false, false, 0);
  failures +=
      check("local reference alias cannot supply parameter identity", R"(
void store<lifetime a>(mut View<a>& out, View<a>& input) {
  View<a>& alias = input;
  out = alias;
})",
            {}, {}, {});
  return failures;
}

GTI_UNIT_TEST(projected_store_diagnostic_parity) {
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto analyze = [&](bool record, bool invalid) {
    FrontendOptions options;
    options.stopAfter = FrontendPhase::Semantics;
    options.recordProjectedStores = record;
    const auto source = declarations + R"(
void store<lifetime a, lifetime b>(mut Layer<a,b>& out, Layer<a,b>& input) {
  out.pair.second = input.pair.second;
}
)" +
                        (invalid ? "int main() { return missing_value; }"
                                 : "int main() { return 0; }");
    return Frontend(options).analyze(
        std::filesystem::current_path() / "store_parity.gti", source,
        {root / "prelude.gti"}, {}, {root});
  };
  for (bool invalid : {false, true}) {
    const auto plain = analyze(false, invalid);
    const auto recorded = analyze(true, invalid);
    if (plain.semanticValid == invalid ||
        plain.semanticValid != recorded.semanticValid ||
        plain.diagnostics != recorded.diagnostics) {
      std::cerr << "Projected store diagnostic parity failed, invalid="
                << invalid << '\n';
      for (const auto &d : plain.diagnostics)
        std::cerr << d.code << " " << d.message << '\n';
      return 1;
    }
  }
  return 0;
}

GTI_UNIT_TEST(projected_store_request_isolation) {
  SourceLoader loader;
  const auto graph = loader.load("projected-request.gti", std::string{});
  if (loader.hadError())
    return 1;
  const auto path = graph.findUnit(graph.entryUnit())->path.string();
  Lexer lexer;
  Parser parser(lexer.scan(R"(
struct Box { mut int n = 0; };
void store(mut Box& target, Box& input) { target.n = input.n; }
int main() { return 0; }
)",
                           path));
  auto program = parser.parse();
  Lexer nextLexer;
  Parser nextParser(nextLexer.scan("int main() { return 0; }", path));
  auto next = nextParser.parse();
  SemanticVisitor semantic(TargetInfo::host(), &graph);
  semantic.setProjectedStoreRecording(true);
  if (!semantic.check(program) ||
      semantic.model().projectedStoreObservations().size() != 1) {
    std::cerr << "Expected one fresh store observation\n";
    std::cerr << "Rows " << semantic.model().projectedStoreObservations().size()
              << "\n";
    for (const auto &e : semantic.errors())
      std::cerr << e.message << "\n";
    return 1;
  }
  int failures = 0;
  SemanticModel worker = semantic.model();
  if (!worker.projectedStoreObservations().empty()) {
    std::cerr << "Copied model inherited store evidence\n";
    ++failures;
  }
  worker = semantic.model();
  if (!worker.projectedStoreObservations().empty()) {
    std::cerr << "Assigned model inherited store evidence\n";
    ++failures;
  }
  if (!semantic.check(next) ||
      !semantic.model().projectedStoreObservations().empty()) {
    std::cerr << "Recheck retained old assignment evidence\n";
    ++failures;
  }
  if (!semantic.check(program) ||
      semantic.model().projectedStoreObservations().size() != 1)
    ++failures;
  return failures;
}
