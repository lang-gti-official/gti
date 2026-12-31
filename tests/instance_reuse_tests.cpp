// Instance reuse: an editor snapshot may reuse a concrete instance analysis
// of a compiler-trusted declaration from an earlier snapshot (see
// InstanceAnalysisCache). Reuse must be invisible: every analysis that reuses
// instances must produce exactly the diagnostics, HIR and MIR of a fresh
// analysis of the same source.
//
// Three kinds of check. The cache container's keys, generations and bounds
// are unit tested directly. Fixtures exercise reuse across an unchanged
// snapshot, an edited entry body, a changed entry declaration set, a changed
// library unit, user-typed (ineligible) instances and complete analysis. The
// corpus gate analyses every example fresh, then twice through one cache, and
// requires identical results each time.
//
// A bounded analysis without a cache also reuses instances within itself
// (FrontendOptions::reuseInstancesWithinAnalysis), so every "fresh" baseline
// here turns that off, and a separate check compares it with the baseline.
#include "gti/frontend.h"
#include "gti/instance_analysis_cache.h"
#include "gti/mir_printer.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <unistd.h>

namespace {
int failures = 0;

void expect(bool valid, const std::string &message) {
  if (!valid) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

struct Caches {
  std::shared_ptr<lang::FrontendCache> frontend =
      std::make_shared<lang::FrontendCache>(lang::FrontendCacheLimits{
          .maximumEntries = 1024,
          .maximumEstimatedBytes = 512U * 1024U * 1024U});
  std::shared_ptr<lang::InstanceAnalysisCache> instances =
      std::make_shared<lang::InstanceAnalysisCache>();
};

enum class Mode {
  // The LSP's snapshot configuration.
  Editor,
  // Reachable analysis through MIR, as an artifact build lowers it.
  Artifact,
};

struct Analysis {
  lang::FrontendResult result;
  lang::FrontendWorkMetrics metrics;
};

// The checker that judges the fixtures. Under the lifetime check an analysis
// doesn't reuse instances of an earlier one yet, so only the results are
// compared there. The counts are the earlier checker's.
bool lifetimes = lang::FrontendOptions{}.borrowCheck.enforce;

void expectReuse(bool condition, const std::string &message) {
  if (!lifetimes)
    expect(condition, message);
}

Analysis
analyze(const std::filesystem::path &root, const std::filesystem::path &entry,
        Mode mode, Caches *caches = nullptr,
        std::optional<std::string> source = std::nullopt,
        const std::unordered_map<std::string, std::string> &overrides = {},
        lang::TrustedBodyAnalysis bodies = lang::TrustedBodyAnalysis::Reachable,
        bool withinAnalysis = false) {
  Analysis analysis;
  lang::FrontendOptions options;
  options.analyzeRecoveredProgram = true;
  options.trustedBodies = bodies;
  options.reuseInstancesWithinAnalysis = withinAnalysis;
  options.workMetrics = &analysis.metrics;
  options.borrowCheck.enforce = lifetimes;
  if (mode == Mode::Editor) {
    options.stopAfter = lang::FrontendPhase::Hir;
    options.lowerEntryUnitOnly = true;
  } else {
    options.stopAfter = lang::FrontendPhase::Mir;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
  }
  if (caches != nullptr) {
    options.cache = caches->frontend;
    options.instanceCache = caches->instances;
  }
  analysis.result = lang::Frontend(options).analyze(
      entry, std::move(source), {root / "stdlib/prelude.gti"}, overrides,
      {root / "stdlib"});
  return analysis;
}

std::string diagnosticKey(const lang::Diagnostic &diagnostic) {
  std::string result = diagnostic.code + '\t' +
                       std::to_string(static_cast<int>(diagnostic.severity)) +
                       '\t' + diagnostic.primary.source + ':' +
                       std::to_string(diagnostic.primary.start) + '-' +
                       std::to_string(diagnostic.primary.end) + '\t' +
                       diagnostic.message;
  for (const lang::RelatedDiagnostic &related : diagnostic.related)
    result += "\n  " + related.span.source + ':' +
              std::to_string(related.span.start) + '\t' + related.message;
  for (const std::string &hint : diagnostic.hints)
    result += "\n  hint " + hint;
  return result;
}

using ConcreteSymbols = std::unordered_map<lang::SymbolId, lang::SymbolId>;
using LocalBindings =
    std::unordered_map<lang::SymbolId, std::vector<lang::HirBindingId>>;

// Cached concrete-only locals retain their original disjoint identity ranges;
// reserving those ranges also shifts locals in subsequently demanded bodies.
// Bind them to the program-wide HIR binding identity, never independently per
// MIR body or merely by source spelling (generic instances can share both).
ConcreteSymbols concreteSymbols(const lang::FrontendResult &result,
                                LocalBindings &localBindings) {
  std::unordered_set<lang::SymbolId> concrete;
  for (const auto &symbol : result.hir.instanceSymbols())
    concrete.insert(symbol.id);
  ConcreteSymbols names;
  ConcreteSymbols owners;
  const auto bindings = [&](const lang::HirBody &body) {
    for (const auto &binding : body.bindings) {
      const auto *source =
          result.semantics.database().findSymbol(binding.info.symbol);
      const bool bodyLocal =
          source && (source->kind == lang::SymbolKind::LocalVariable ||
                     source->kind == lang::SymbolKind::Parameter);
      if (!concrete.contains(binding.info.symbol) && !bodyLocal)
        continue;
      const auto canonical =
          std::numeric_limits<lang::SymbolId>::max() - binding.id;
      const auto [found, inserted] =
          names.emplace(binding.info.symbol, canonical);
      if (concrete.contains(binding.info.symbol)) {
        expect(inserted || found->second == canonical,
               "one concrete symbol has one program-wide binding identity");
      } else {
        // A source declaration can supply bindings to several concrete
        // bodies. Preserve the entire binding set, not one arbitrary body.
        found->second = std::min(found->second, canonical);
        localBindings[binding.info.symbol].push_back(binding.id);
      }
      const auto [owner, unique] =
          owners.emplace(canonical, binding.info.symbol);
      expect(unique || owner->second == binding.info.symbol,
             "distinct concrete symbols cannot share a canonical binding");
      expect(!concrete.contains(canonical) &&
                 !result.semantics.database().findSymbol(canonical),
             "canonical test identities cannot collide with source symbols");
    }
  };
  bindings(result.hir.module());
  for (const auto &owner : result.hir.classInstances()) {
    bindings(owner.fieldInitializers);
    bindings(owner.staticFieldInitializers);
  }
  for (const auto &function : result.hir.functionInstances())
    bindings(function.body);
  for (const auto &constructor : result.hir.constructorInstances())
    bindings(constructor.body);
  for (const auto &destructor : result.hir.destructorInstances())
    bindings(destructor.body);
  for (const auto &lambda : result.hir.lambdaInstances())
    bindings(lambda.body);
  for (auto &[_, ids] : localBindings) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  }
  return names;
}

// Alpha-renaming must not hide a changed declaration behind a matching HIR
// binding. Concrete instance records are checked separately below; ordinary
// body locals retain their exact source identity and declaration role here.
std::string localDeclarationKey(const lang::SymbolRecord &symbol) {
  std::ostringstream key;
  key << static_cast<int>(symbol.kind) << ':' << symbol.sourceUnit << ':'
      << symbol.expansion << ':' << symbol.nameSpan.start << ':'
      << symbol.nameSpan.end << ':' << symbol.declarationSpan.start << ':'
      << symbol.declarationSpan.end << ':' << symbol.name << ':'
      << symbol.qualifiedName << ':' << symbol.mutableBinding << ':'
      << static_cast<int>(symbol.access) << ':' << symbol.staticMember;
  return key.str();
}

void canonicalizeLocalSymbols(lang::MirBody &body,
                              const ConcreteSymbols &names) {
  const auto rename = [&](lang::SymbolId &symbol) {
    if (const auto found = names.find(symbol); found != names.end())
      symbol = found->second;
  };
  // Change typed local-symbol positions only. Binding, place, loan, instance,
  // parameter, literal, field and base-declaration identities remain exact.
  for (auto &place : body.places) {
    rename(place.symbol);
    if (place.key)
      rename(place.key->root);
  }
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions)
      if (instruction.ownership)
        rename(instruction.ownership->place.root);
}

// Everything a snapshot exposes downstream of semantic analysis, modulo the
// explicitly request-local body-local symbol allocation ranges.
std::string outcome(const lang::FrontendResult &result) {
  std::ostringstream text;
  text << "semantic=" << result.semanticValid << " hir=" << result.hirValid
       << " mir=" << result.mirValid << '\n';
  for (const lang::Diagnostic &diagnostic : result.diagnostics)
    text << diagnosticKey(diagnostic) << '\n';
  text << "functions=" << result.hir.functionInstances().size()
       << " classes=" << result.hir.classInstances().size()
       << " constructors=" << result.hir.constructorInstances().size()
       << " instanceSymbols=" << result.hir.instanceSymbols().size() << '\n';
  // Concrete-only symbol identities are request-local: a reused delta keeps
  // the range it was first analysed with, so only the declarations (and, by
  // HIR verification, their distinctness) must agree.
  LocalBindings localBindings;
  const auto names = concreteSymbols(result, localBindings);
  std::vector<std::string> symbols;
  for (const auto &[id, canonical] : names) {
    if (const auto *symbol = result.semantics.database().findSymbol(id)) {
      std::string identity = "local " + std::to_string(canonical) + ':' +
                             localDeclarationKey(*symbol) + ":bindings=";
      for (const auto binding : localBindings[id])
        identity += std::to_string(binding) + ',';
      symbols.push_back(std::move(identity));
    }
  }
  for (const lang::SymbolRecord &symbol : result.hir.instanceSymbols()) {
    const auto found = names.find(symbol.id);
    symbols.push_back(
        (found == names.end() ? "unbound" : std::to_string(found->second)) +
        ':' + std::to_string(symbol.sourceUnit) + ':' +
        std::to_string(symbol.nameSpan.start) + ' ' + symbol.qualifiedName);
  }
  std::sort(symbols.begin(), symbols.end());
  for (const std::string &symbol : symbols)
    text << "  symbol " << symbol << '\n';
  if (result.mirValid) {
    auto canonical = result.mir;
    for (const auto address : lang::enumerateMirBodyAddresses(canonical)) {
      canonicalizeLocalSymbols(*lang::findMirBody(canonical, address), names);
    }
    std::ostringstream mir;
    lang::MirPrinter().print(canonical, mir);
    text << mir.str();
  }
  return text.str();
}

void checkConcreteSymbolComparison() {
  const lang::SymbolRecord declaration{.kind = lang::SymbolKind::LocalVariable,
                                       .name = "local",
                                       .qualifiedName = "local",
                                       .sourceUnit = 1,
                                       .nameSpan = {.start = 10, .end = 15}};
  for (int mutation = 0; mutation != 4; ++mutation) {
    auto changed = declaration;
    if (mutation == 0)
      changed.kind = lang::SymbolKind::Parameter;
    if (mutation == 1)
      ++changed.sourceUnit;
    if (mutation == 2)
      ++changed.nameSpan.start;
    if (mutation == 3)
      changed.qualifiedName = "other";
    expect(localDeclarationKey(changed) != localDeclarationKey(declaration),
           "local alpha-renaming preserves declaration identity and role");
  }
  lang::MirBody original;
  original.places = {{.id = 1,
                      .binding = 1,
                      .symbol = 100,
                      .key = lang::PlaceKey{.root = 100}},
                     {.id = 2,
                      .binding = 2,
                      .symbol = 101,
                      .key = lang::PlaceKey{.root = 101}}};
  original.blocks = {
      {.id = 1,
       .instructions = {{.id = 1,
                         .ownership = lang::OwnershipEvent{
                             .place = lang::PlaceKey{.root = 100}}}}}};
  auto renamed = original;
  renamed.places[0].symbol = renamed.places[0].key->root = 900;
  renamed.places[1].symbol = renamed.places[1].key->root = 901;
  renamed.blocks[0].instructions[0].ownership->place.root = 900;
  // The third identity belongs to another body in the same program. The one
  // global bijection must not make an accidental cross-body reference local.
  const ConcreteSymbols fresh{{100, 1000}, {101, 1001}, {102, 1002}};
  const ConcreteSymbols warm{{900, 1000}, {901, 1001}, {902, 1002}};
  canonicalizeLocalSymbols(original, fresh);
  auto equivalent = renamed;
  canonicalizeLocalSymbols(equivalent, warm);
  expect(equivalent == original, "consistent concrete alpha-renaming agrees");
  for (int mutation = 0; mutation != 4; ++mutation) {
    auto malformed = renamed;
    if (mutation == 0)
      malformed.blocks[0].instructions[0].ownership->place.root = 901;
    if (mutation == 1)
      malformed.places[1].symbol = 900;
    if (mutation == 2)
      malformed.places[0].key->root = 902;
    if (mutation == 3)
      malformed.places[0].binding = 900;
    canonicalizeLocalSymbols(malformed, warm);
    expect(malformed != original, "normalization preserves swapped, aliased, "
                                  "foreign and non-symbol differences");
  }
}

void compare(const std::string &label, const std::string &expected,
             const std::string &actual) {
  if (expected == actual)
    return;
  ++failures;
  std::cerr << "FAIL: " << label << " differs from a fresh analysis\n";
  std::istringstream left(expected);
  std::istringstream right(actual);
  std::string leftLine;
  std::string rightLine;
  for (std::size_t line = 1, shown = 0; shown < 6; ++line) {
    const bool more = static_cast<bool>(std::getline(left, leftLine));
    const bool other = static_cast<bool>(std::getline(right, rightLine));
    if (!more && !other)
      break;
    if (leftLine != rightLine || more != other) {
      std::cerr << "  line " << line << "\n    fresh:  " << leftLine
                << "\n    reused: " << rightLine << '\n';
      ++shown;
    }
  }
}

std::filesystem::path write(const std::filesystem::path &path,
                            const std::string &source) {
  std::ofstream(path, std::ios::binary | std::ios::trunc) << source;
  return path;
}

void checkContainer(const std::filesystem::path &root,
                    const std::filesystem::path &directory) {
  lang::InstanceAnalysisCache cache({.maximumEntries = 3,
                                     .maximumEstimatedBytes = 1U << 30U,
                                     .maximumGenerations = 2});
  const auto unit = [](std::string path, const lang::Stmt *declaration) {
    return lang::InstanceAnalysisGenerationKey::TrustedUnit{
        .id = 2, .path = std::move(path), .declarations = {declaration}};
  };
  auto syntax = std::make_shared<lang::EmptyStmt>(lang::Token{});
  const lang::InstanceAnalysisGenerationKey first{
      .context = "host",
      .units = {unit("std/a", syntax.get())},
      .registrationFingerprint = 7};
  const auto generation = cache.generation(first, {syntax});
  expect(generation != nullptr, "a generation is created");
  expect(cache.generation(first, {syntax}) == generation,
         "an equal generation key selects the same generation");
  auto renumbered = first;
  renumbered.registrationFingerprint = 8;
  const auto other = cache.generation(renumbered, {syntax});
  expect(other != generation,
         "a different registration fingerprint is another generation");

  const auto key = [](std::size_t declaration,
                      std::vector<lang::SemanticType> types = {}) {
    return lang::InstanceAnalysisKey{.kind =
                                         lang::InstanceAnalysisKind::Function,
                                     .declaration = declaration,
                                     .types = std::move(types)};
  };
  cache.store(other, key(1), {.estimatedBytes = 10});
  expect(cache.lookup(other, key(1)) != nullptr, "a stored entry is found");
  expect(cache.lookup(other, key(1, {lang::SemanticType::Int32})) == nullptr,
         "instance arguments are part of the key");
  expect(cache.lookup(other, key(2)) == nullptr,
         "the declaration is part of the key");
  expect(cache.lookup(generation, key(1)) == nullptr,
         "entries are scoped to their generation");
  cache.store(other, key(2), {.estimatedBytes = 10});
  cache.store(other, key(3), {.estimatedBytes = 10});
  (void)cache.lookup(other, key(1));
  cache.store(other, key(4), {.estimatedBytes = 10});
  expect(cache.stats().entries == 3, "the entry limit is enforced");
  expect(cache.lookup(other, key(2)) == nullptr &&
             cache.lookup(other, key(1)) != nullptr,
         "the least recently used entry is evicted");

  // Same unit paths with other syntax supersede the earlier generation.
  auto replacement = std::make_shared<lang::EmptyStmt>(lang::Token{});
  auto reparsed = renumbered;
  reparsed.units = {unit("std/a", replacement.get())};
  const auto superseding = cache.generation(reparsed, {replacement});
  expect(cache.lookup(other, key(1)) == nullptr &&
             cache.stats().generations <= 2,
         "reparsed library syntax supersedes the earlier generation");
  expect(superseding != nullptr, "the superseding generation is created");
  lang::InstanceAnalysisCache bounded({.maximumEntries = 100,
                                       .maximumEstimatedBytes = 25,
                                       .maximumGenerations = 1});
  const auto only = bounded.generation(first, {syntax});
  bounded.store(only, key(1), {.estimatedBytes = 10});
  bounded.store(only, key(2), {.estimatedBytes = 10});
  bounded.store(only, key(3), {.estimatedBytes = 10});
  expect(bounded.stats().estimatedBytes <= 25, "the byte limit is enforced");
  auto elsewhere = first;
  elsewhere.context = "other target";
  (void)bounded.generation(elsewhere, {syntax});
  expect(bounded.stats().generations == 1 && bounded.stats().entries == 0,
         "the generation limit evicts the oldest generation and its entries");

  // Implicit field-initializer anchors are shared per trusted field.
  const auto path = write(directory / "anchors.gti",
                          "class Holder {\n  int first;\n  int second;\n};\n");
  lang::FrontendOptions parse;
  parse.stopAfter = lang::FrontendPhase::Parsing;
  const lang::FrontendResult parsed =
      lang::Frontend(parse).analyze(path, std::nullopt, {}, {}, {});
  const lang::ClassDecl *holder = nullptr;
  for (const lang::StmtPtr &declaration : parsed.program.declarations())
    if (const auto *candidate =
            lang::stmtAs<lang::ClassDecl>(declaration.get()))
      holder = candidate;
  std::vector<const lang::VariableDecl *> fields;
  if (holder != nullptr)
    for (const lang::StmtPtr &member : holder->members())
      if (const auto *field = lang::stmtAs<lang::VariableDecl>(member.get()))
        fields.push_back(field);
  expect(fields.size() == 2, "the anchor fixture parses two fields");
  if (fields.size() == 2) {
    const auto anchor = cache.implicitFieldInitializer(*fields[0]);
    expect(anchor != nullptr && *anchor != nullptr &&
               cache.implicitFieldInitializer(*fields[0]) == anchor,
           "one field keeps one anchor across snapshots");
    expect(cache.implicitFieldInitializer(*fields[1]) != anchor,
           "distinct fields never share an anchor");
  }
  (void)root;
}

const char *const kLibraryUser = R"(import std.string;
import std.vector;
import std.set;
import std.format;

class Point {
  int x;
  int y;
public:
  Point(int x, int y) : x(x), y(y) {}
  int sum() { return this.x + this.y; }
};

int main() {
  mut std::vector<std::string> names{};
  names.push_back(std::string("ada"));
  names.push_back(std::string("grace"));
  mut std::set<std::string> seen{};
  for (auto& name : names) {
    [[discard]] seen.insert(name.clone());
  }
  mut std::vector<Point> points{};
  points.push_back(Point(1, 2));
  auto text = std::format("{} {}", names.size(), seen.size());
  return text.size() > std::size_t(0) && points[std::size_t(0)].sum() == 3 ? 0 : 1;
}
)";

// Relays and field-level text contracts (L-OWN-02) are decided when the
// request finalizes. An instance analysis's own finalization must not look up
// the functions they name: a user function it consulted would make every
// later library instance unreusable.
const char *const kViewRelayUser = R"(import std.string;
import std.vector;
import std.format;

class Token {
public:
  std::string_view text;
  int kind;
  Token(std::string_view text, int kind) : text(text), kind(kind) {}
  uint64_t width() { return this.text.size(); }
};

mut std::string_view kept = "";
uint64_t measure(Token token) { return token.text.size(); }
uint64_t total(Token token) { return measure(token) + token.width(); }
void keep(Token token) {
  Token copy = token;
  kept = copy.text;
}

int main() {
  std::string input{"token text"};
  Token token = Token(input.view(), 3);
  mut std::vector<uint64_t> sizes{};
  sizes.push_back(measure(token));
  sizes.push_back(total(token));
  keep(Token("literal", 1));
  auto text = std::format("{} {}", sizes.size(), kept.size());
  return text.size() > std::size_t(0) ? 0 : 1;
}
)";

std::string replaceOnce(std::string text, const std::string &from,
                        const std::string &to) {
  const auto found = text.find(from);
  if (found != std::string::npos)
    text.replace(found, from.size(), to);
  return text;
}

void checkFixtures(const std::filesystem::path &root,
                   const std::filesystem::path &directory) {
  const auto entry = write(directory / "library-user.gti", kLibraryUser);
  for (const Mode mode : {Mode::Editor, Mode::Artifact}) {
    const std::string label =
        mode == Mode::Editor ? "editor snapshot" : "reachable artifact";
    const Analysis fresh = analyze(root, entry, mode);
    expect(fresh.result.diagnostics.empty() && fresh.result.hirValid,
           label + ": the fixture is valid");
    Caches caches;
    const Analysis cold = analyze(root, entry, mode, &caches);
    compare(label + " (first analysis through the cache)",
            outcome(fresh.result), outcome(cold.result));
    expectReuse(cold.metrics.semanticInstanceReuseHits == 0 &&
                    cold.metrics.semanticInstanceReuseStores > 0,
                label + ": a first analysis stores reusable instances");
    expectReuse(cold.metrics.semanticInstanceReuseIneligible > 0,
                label + ": an instance of a user-defined type is not reusable");
    const Analysis warm = analyze(root, entry, mode, &caches);
    compare(label + " (unchanged snapshot)", outcome(fresh.result),
            outcome(warm.result));
    expect(warm.metrics.semanticInstanceReuseHits ==
                   cold.metrics.semanticInstanceReuseStores &&
               warm.metrics.semanticInstanceReuseMisses == 0,
           label + ": an unchanged snapshot reuses every stored instance (" +
               std::to_string(warm.metrics.semanticInstanceReuseHits) + " of " +
               std::to_string(cold.metrics.semanticInstanceReuseStores) + ")");

    // An edited body: new locals and calls renumber body-local identities
    // the stored analyses read; each reuse is validated or re-analysed.
    const std::string edited = replaceOnce(
        kLibraryUser, "  mut std::vector<std::string> names{};",
        "  auto extra = std::string(\"x\");\n"
        "  mut std::vector<int> numbers{};\n"
        "  numbers.push_back(extra.size() > std::size_t(0) ? 1 : 2);\n"
        "  mut std::vector<std::string> names{};");
    const Analysis editedFresh = analyze(root, entry, mode, nullptr, edited);
    const Analysis editedWarm = analyze(root, entry, mode, &caches, edited);
    compare(label + " (edited entry body)", outcome(editedFresh.result),
            outcome(editedWarm.result));
    expectReuse(editedWarm.metrics.semanticInstanceReuseHits > 0,
                label + ": an edited body still reuses instances");

    // A changed declaration set renumbers registration identities.
    const std::string declared = replaceOnce(
        kLibraryUser, "class Point {",
        "class Extra { int value; };\nint helper() { return 1; }\nclass "
        "Point {");
    const Analysis declaredFresh =
        analyze(root, entry, mode, nullptr, declared);
    const Analysis declaredWarm = analyze(root, entry, mode, &caches, declared);
    compare(label + " (changed entry declarations)",
            outcome(declaredFresh.result), outcome(declaredWarm.result));

    // A changed library unit is another generation: nothing is reused.
    const std::filesystem::path vectorUnit = root / "stdlib/std/vector.gti";
    std::ifstream input(vectorUnit, std::ios::binary);
    std::ostringstream library;
    library << input.rdbuf();
    const std::unordered_map<std::string, std::string> overrides{
        {vectorUnit.string(),
         library.str() + "\nnamespace std { int edited_unit() { return 1; } "
                         "}\n"}};
    const Analysis libraryFresh =
        analyze(root, entry, mode, nullptr, std::nullopt, overrides);
    const Analysis libraryWarm =
        analyze(root, entry, mode, &caches, std::nullopt, overrides);
    compare(label + " (edited library unit)", outcome(libraryFresh.result),
            outcome(libraryWarm.result));
    expectReuse(libraryWarm.metrics.semanticInstanceReuseHits == 0 &&
                    libraryWarm.metrics.semanticInstanceReuseStores > 0,
                label + ": editing a library unit invalidates every instance");
    const Analysis restored = analyze(root, entry, mode, &caches);
    compare(label + " (restored library unit)", outcome(fresh.result),
            outcome(restored.result));
  }

  // Complete analysis (`gti check`) never consults the cache.
  Caches caches;
  const Analysis complete =
      analyze(root, entry, Mode::Editor, &caches, std::nullopt, {},
              lang::TrustedBodyAnalysis::Complete);
  expect(complete.metrics.semanticInstanceReuseHits == 0 &&
             complete.metrics.semanticInstanceReuseStores == 0 &&
             caches.instances->stats().entries == 0,
         "complete analysis neither reuses nor stores instances");
}

void checkViewRelays(const std::filesystem::path &root,
                     const std::filesystem::path &directory) {
  const auto entry = write(directory / "view-relays.gti", kViewRelayUser);
  for (const Mode mode : {Mode::Editor, Mode::Artifact}) {
    const std::string label =
        std::string("view relays ") +
        (mode == Mode::Editor ? "editor snapshot" : "reachable artifact");
    const Analysis fresh = analyze(root, entry, mode);
    expect(fresh.result.diagnostics.empty() && fresh.result.hirValid,
           label + ": the fixture is valid");
    Caches caches;
    const Analysis cold = analyze(root, entry, mode, &caches);
    expectReuse(
        cold.metrics.semanticInstanceReuseStores > 0 &&
            cold.metrics.semanticInstanceReuseStores ==
                cold.metrics.semanticInstanceReuseMisses,
        label + ": every eligible instance analysis is stored (" +
            std::to_string(cold.metrics.semanticInstanceReuseStores) + " of " +
            std::to_string(cold.metrics.semanticInstanceReuseMisses) + ")");
    const Analysis warm = analyze(root, entry, mode, &caches);
    compare(label + " (unchanged snapshot)", outcome(fresh.result),
            outcome(warm.result));
    expect(warm.metrics.semanticInstanceReuseHits ==
                   cold.metrics.semanticInstanceReuseStores &&
               warm.metrics.semanticInstanceReuseMisses == 0,
           label + ": an unchanged snapshot reuses every stored instance (" +
               std::to_string(warm.metrics.semanticInstanceReuseHits) + " of " +
               std::to_string(cold.metrics.semanticInstanceReuseStores) + ", " +
               std::to_string(warm.metrics.semanticInstanceReuseRejected) +
               " rejected)");
  }
}

// Without a cache, a bounded analysis keeps its own concrete instance
// analyses, of user-defined types too, and HIR reuses those the
// program-effect sweep already made. The result must equal an analysis
// without that reuse. The reflection entries expand member loops inside
// generic instances, whose synthesized syntax the sweep's worker owns; the
// project test `instance_reuse_reflection` builds such a program through the
// driver, where an analysis naming that freed syntax would be caught.
void checkWithinAnalysis(const std::filesystem::path &root,
                         const std::filesystem::path &directory) {
  const std::vector<std::filesystem::path> entries{
      write(directory / "within-library-user.gti", kLibraryUser),
      write(directory / "within-view-relays.gti", kViewRelayUser),
      root / "tests/ui/reflection/deferred_range.gti",
      root / "examples/141-reflected-json.gti"};
  for (const std::filesystem::path &entry : entries)
    for (const Mode mode : {Mode::Editor, Mode::Artifact}) {
      const std::string label =
          entry.filename().string() +
          (mode == Mode::Editor ? " editor snapshot" : " reachable artifact");
      const Analysis fresh = analyze(root, entry, mode);
      expect(fresh.result.diagnostics.empty() && fresh.result.hirValid,
             label + ": the fixture is valid");
      expect(fresh.metrics.semanticInstanceReuseHits == 0,
             label + ": the baseline reuses nothing");
      const Analysis local =
          analyze(root, entry, mode, nullptr, std::nullopt, {},
                  lang::TrustedBodyAnalysis::Reachable, true);
      compare(label + " (reuse within one analysis)", outcome(fresh.result),
              outcome(local.result));
      expect(local.metrics.semanticInstanceReuseHits > 0,
             label + ": HIR reuses the sweep's instance analyses");
    }
  // A bounded analysis with a cross-snapshot cache keeps that cache's
  // trusted-only rule; complete analysis reuses nothing.
  const auto entry = directory / "within-library-user.gti";
  const Analysis complete =
      analyze(root, entry, Mode::Artifact, nullptr, std::nullopt, {},
              lang::TrustedBodyAnalysis::Complete, true);
  expect(complete.metrics.semanticInstanceReuseHits == 0 &&
             complete.metrics.semanticInstanceReuseStores == 0,
         "complete analysis does not reuse instances within itself");
}

std::size_t corpusHits = 0;

void checkCorpusEntry(const std::filesystem::path &root,
                      const std::filesystem::path &entry) {
  for (const Mode mode : {Mode::Editor, Mode::Artifact}) {
    const std::string label =
        entry.filename().string() +
        (mode == Mode::Editor ? " editor snapshot" : " reachable artifact");
    const std::string fresh = outcome(analyze(root, entry, mode).result);
    compare(label + " (reuse within one analysis)", fresh,
            outcome(analyze(root, entry, mode, nullptr, std::nullopt, {},
                            lang::TrustedBodyAnalysis::Reachable, true)
                        .result));
    Caches caches;
    compare(label + " (first analysis through the cache)", fresh,
            outcome(analyze(root, entry, mode, &caches).result));
    const Analysis warm = analyze(root, entry, mode, &caches);
    compare(label + " (reused instances)", fresh, outcome(warm.result));
    corpusHits += warm.metrics.semanticInstanceReuseHits;
  }
}
} // namespace

// --partition i/n keeps every n-th corpus entry (sorted), so one binary can be
// registered as several CTest entries that together cover the corpus once.
// Fixture checks run in every partition. An entry filter still applies.
static void applyPartition(std::vector<std::filesystem::path> &entries,
                           int argc, char *argv[]) {
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string(argv[i]) != "--partition")
      continue;
    const std::string spec = argv[i + 1];
    const auto slash = spec.find('/');
    if (slash == std::string::npos) {
      std::cerr << "--partition expects i/n\n";
      std::exit(2);
    }
    const int index = std::stoi(spec.substr(0, slash));
    const int count = std::stoi(spec.substr(slash + 1));
    if (count < 1 || index < 0 || index >= count) {
      std::cerr << "--partition index out of range\n";
      std::exit(2);
    }
    std::vector<std::filesystem::path> kept;
    for (std::size_t n = 0; n < entries.size(); ++n)
      if (static_cast<int>(n % static_cast<std::size_t>(count)) == index)
        kept.push_back(entries[n]);
    entries.swap(kept);
    return;
  }
}

int main(int argc, char *argv[]) {
  checkConcreteSymbolComparison();
  const std::filesystem::path root =
      argc > 1 ? std::filesystem::path(argv[1])
               : std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::filesystem::path scratch =
      std::filesystem::temp_directory_path() /
      ("gti-instance-reuse-" + std::to_string(::getpid()));
  std::filesystem::create_directories(scratch);
  checkContainer(root, scratch);
  for (const bool checker : {!lifetimes, lifetimes}) {
    lifetimes = checker;
    checkFixtures(root, scratch);
    checkViewRelays(root, scratch);
  }
  checkWithinAnalysis(root, scratch);
  std::filesystem::remove_all(scratch);

  std::vector<std::filesystem::path> entries;
  for (const char *directory : {"examples", "examples/transit-planner/src"}) {
    const std::filesystem::path path = root / directory;
    if (!std::filesystem::is_directory(path))
      continue;
    for (const auto &item : std::filesystem::directory_iterator(path))
      if (item.is_regular_file() && item.path().extension() == ".gti")
        entries.push_back(item.path());
  }
  std::sort(entries.begin(), entries.end());
  applyPartition(entries, argc, argv);
  // An optional second argument restricts the corpus to matching entries.
  if (argc > 2 && std::string(argv[2]) != "--partition")
    std::erase_if(entries, [&](const std::filesystem::path &entry) {
      return entry.filename().string().find(argv[2]) == std::string::npos;
    });
  for (const std::filesystem::path &entry : entries)
    checkCorpusEntry(root, entry);
  expectReuse(corpusHits > 0, "the corpus reuses instances");
  std::cout << "checked " << entries.size() << " corpus entries with "
            << corpusHits << " reused instances\n";
  return failures == 0 ? 0 : 1;
}
