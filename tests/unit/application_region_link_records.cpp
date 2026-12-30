// Application records carry complete link facts only for the exact producer
// inputs; absent evidence, an empty inventory, and an edited build differ.
#include "../../src/driver/application_records.h"
#include "../../src/driver/sha256.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace lang;
using namespace lang::driver;
using lang::driver::detail::ApplicationRecords;

std::string field(std::string_view text) {
  std::string result;
  const auto size = static_cast<std::uint64_t>(text.size());
  for (int i = 0; i != 8; ++i)
    result.push_back(static_cast<char>(size >> (8 * i)));
  result += text;
  return result;
}

struct Scratch {
  std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("gti-application-region-records-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  Scratch() {
    if (!std::filesystem::create_directory(path))
      throw std::runtime_error("cannot create record test directory");
    path = std::filesystem::canonical(path);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
};
} // namespace

GTI_UNIT_TEST(application_region_link_records) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  Scratch scratch;
  const auto path = scratch.path / "main.gti";
  const auto recordPath = scratch.path / "application.record";
  const auto dependencyPath = scratch.path / "dependency.gti";
  {
    std::ofstream dependency(dependencyPath);
    dependency
        << "export module dependency; export int helper() { return 7; }\n";
  }
  const std::string imports = "import \"dependency.gti\"; ";
  const std::string source = imports + "int main() { return 0; }\n";
  FrontendOptions options;
  options.recordWrittenUses = true;
  std::optional<RegionCheckReport> checked;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    checked = checkRegions(hir, mir, schemes, true);
    settleRegionBodies(hir, mir, schemes, *checked);
  };
  // Model a package dependency whose ordinary source text and parser
  // offsets are omitted from the edit tables. A grammar change must still
  // withhold link evidence even though the normal record loads successfully.
  const auto graphFor = [&](SourceLoader &loader, const std::string &text) {
    auto graph = loader.load(path, text);
    for (const auto &loaded : graph.sourceUnits())
      if (loaded.path == dependencyPath)
        const_cast<SourceUnit &>(loaded).packageIdentity = "dependency";
    return graph;
  };
  SourceLoader producerLoader;
  auto graph = graphFor(producerLoader, source);
  if (producerLoader.hadError())
    return 1;
  auto built = Frontend(options).analyzeLoaded(path, std::move(graph),
                                               producerLoader.sources());
  if (!checked) {
    for (const auto &d : built.diagnostics)
      std::cerr << d.message << std::endl;
    return 1;
  }
  (void)recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  if (!built.canGenerateCode())
    return 1;
  ApplicationRecords producer(recordPath, "producer", false, {});
  producer.save(built, {}, {}, {}, {}, std::nullopt);
  std::ifstream input(recordPath, std::ios::binary);
  std::string original{std::istreambuf_iterator<char>(input), {}};
  const auto [inventory, rows] =
      regionLinkRecordsForUnit(built, applicationScope);
  if (!inventory || rows.empty())
    return 1;
  const auto footer = field(encodeRegionLinkRecords(inventory, rows));
  if (original.size() < footer.size() + 64 ||
      original.substr(original.size() - 64 - footer.size(), footer.size()) !=
          footer) {
    std::cerr << "saved record has no canonical link-record footer\n";
    return 1;
  }
  const auto prefix = original.substr(0, original.size() - 64 - footer.size());
  // Synthetic payloads exercise the private transport, not the producer's
  // proof of coverage. They pass the same outer integrity check as real files.
  const auto write = [&](std::string body) {
    Sha256 hash;
    hash.update(body);
    std::ofstream output(recordPath, std::ios::binary | std::ios::trunc);
    output << body << hash.finishHex();
    output.close();
    return bool(output);
  };
  enum class SourceFacts {
    Complete,
    MissingDependency,
    ChangedLoadedBytes,
    ChangedDependencyBytes,
    ChangedSyntax,
    ChangedPackage,
    ChangedDependencyGrammar
  };
  const auto load = [&](const std::string &text, bool expectedLoad,
                        const std::optional<RegionLinkInventory> &expected,
                        const PackageRelations &expectedRows,
                        const std::string &producerName = "producer",
                        SourceFacts facts = SourceFacts::Complete) {
    SourceLoader loader;
    CompilationInputs inputs;
    inputs.sourceGraph = graphFor(loader, text);
    inputs.sources = loader.sources();
    if (facts == SourceFacts::MissingDependency) {
      inputs.sources.clear();
      for (const auto &name : loader.sources().names())
        if (name != dependencyPath.string())
          inputs.sources.set(name, *loader.sources().find(name));
    } else if (facts == SourceFacts::ChangedLoadedBytes) {
      // Keep the graph's ordinary source digest unchanged, but independently
      // change the bytes submitted for analysis. No collision is constructed.
      inputs.sources.set(path.string(), text + "// changed loaded bytes\n");
    } else if (facts == SourceFacts::ChangedDependencyBytes) {
      inputs.sources.set(
          dependencyPath.string(),
          "export module dependency; export int helper() { return 8; }\n");
    }
    // Keep the same bytes and source digest. A different parser selection
    // or package owner must invalidate the whole producer's link judgment.
    for (const auto &loaded : inputs.sourceGraph.sourceUnits()) {
      if (loaded.path != dependencyPath)
        continue;
      auto &unit = const_cast<SourceUnit &>(loaded);
      if (facts == SourceFacts::ChangedSyntax)
        unit.syntaxDigest ^= 1;
      if (facts == SourceFacts::ChangedPackage)
        unit.packageIdentity = "other";
      if (facts == SourceFacts::ChangedDependencyGrammar)
        unit.proceduralSourceGroups.push_back(13);
    }
    inputs.sourceValid = !loader.hadError();
    ApplicationRecords record(recordPath, producerName, false, {});
    if (record.entries()->regionLinkInventory ||
        !record.entries()->regionLinkRows.empty())
      return false;
    const auto loaded = record.load(inputs);
    const auto entries = record.entries();
    if (loaded != expectedLoad || entries->regionLinkInventory != expected ||
        entries->regionLinkRows != expectedRows) {
      std::cerr << "unexpected load or link records: " << record.outcome()
                << '\n';
      return false;
    }
    // Failure after a successful load must revoke already loaded evidence.
    if (loaded && expected) {
      if (record.miss("test invalidation") ||
          record.entries()->regionLinkInventory ||
          !record.entries()->regionLinkRows.empty())
        return false;
    }
    return true;
  };
  if (!load(source, true, inventory, rows))
    return 15;
  for (auto facts : {SourceFacts::ChangedSyntax, SourceFacts::ChangedPackage,
                     SourceFacts::ChangedDependencyGrammar}) {
    if (!load(source, true, std::nullopt, {}, "producer", facts))
      return 16;
  }
  const auto fixture = [&](const std::optional<RegionLinkInventory> &value,
                           const PackageRelations &valueRows) {
    return write(prefix + field(encodeRegionLinkRecords(value, valueRows)));
  };
  if (!fixture(std::nullopt, {}) || !load(source, true, std::nullopt, {}))
    return 2;
  const RegionLinkInventory empty;
  if (!fixture(empty, {}) || !load(source, true, empty, {}))
    return 3;
  RegionLinkInventory nonempty;
  auto row = determinedRegionRelations("private body signature", {});
  row.globals.known = true;
  const PackageRelations privateRows{{"function:private", row}};
  nonempty.positions.emplace("function:private", row.positions);
  nonempty.conversions.emplace(
      std::pair{"function:private", "conversion:1"},
      RegionConversion{RegionGlobalObligation::Family::FunctionPointers,
                       "application", "function:private"});
  if (!fixture(nonempty, privateRows) ||
      !load(source, true, nonempty, privateRows))
    return 4;
  // No-op loading recompiles main internally, but its identical source still
  // has the complete producer's facts. Every actual edit withholds them.
  if (!load(imports + "int main() { return 1; }\n", true, std::nullopt, {}) ||
      !load("\n" + source, true, std::nullopt, {}) ||
      !load(source, false, std::nullopt, {}, "different producer") ||
      !load(source, true, std::nullopt, {}, "producer",
            SourceFacts::ChangedLoadedBytes) ||
      !load(source, true, std::nullopt, {}, "producer",
            SourceFacts::MissingDependency) ||
      !load(source, true, std::nullopt, {}, "producer",
            SourceFacts::ChangedDependencyBytes))
    return 5;
  // Producer text may also be absent. A record that preserves its ordinary
  // source digests but lacks a strong source identity grants no link evidence.
  for (const auto &file : {path, dependencyPath}) {
    const auto name = field(file.string());
    const auto at = prefix.find(name);
    if (at == std::string::npos)
      return 11;
    // Skip the ordinary 64-bit source digest before the strong identity.
    const auto identityAt = at + name.size() + 8;
    if (identityAt + 72 > prefix.size() ||
        prefix.substr(identityAt, 8) !=
            field(std::string(64, '0')).substr(0, 8))
      return 11;
    auto missingIdentity = prefix;
    missingIdentity.replace(identityAt, 72, field(""));
    if (!write(missingIdentity +
               field(encodeRegionLinkRecords(nonempty, privateRows))) ||
        !load(source, true, std::nullopt, {}))
      return 12;
  }
  if (!write(prefix + field("malformed link records")) ||
      !load(source, false, std::nullopt, {}) || !write(prefix) ||
      !load(source, false, std::nullopt, {}))
    return 6;
  auto truncated = field(encodeRegionLinkRecords(empty, {}));
  truncated.pop_back();
  if (!write(prefix + truncated) || !load(source, false, std::nullopt, {}) ||
      !write(prefix + field(encodeRegionLinkRecords(empty, {})) + "trailing") ||
      !load(source, false, std::nullopt, {}))
    return 7;
  // The outer reader rejects the declared oversized length before allocating
  // or handing any payload to the shared codec.
  std::string oversized;
  const auto limit = static_cast<std::uint64_t>(regionLinkRecordsLimit) + 1;
  for (int i = 0; i != 8; ++i)
    oversized.push_back(static_cast<char>(limit >> (8 * i)));
  if (!write(prefix + oversized) || !load(source, false, std::nullopt, {}))
    return 8;
  auto oldSchema = prefix;
  const auto schemaAt = oldSchema.find("gti-application-records-22");
  if (schemaAt == std::string::npos)
    return 9;
  oldSchema.replace(schemaAt, std::string("gti-application-records-22").size(),
                    "gti-application-records-21");
  if (!write(oldSchema) || !load(source, false, std::nullopt, {}))
    return 10;
  return 0;
}
