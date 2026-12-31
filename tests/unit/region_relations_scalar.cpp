// A scalar interface has no source body, so its producer refuses a function
// that requires more of its callers than its signature says (RFC 0021, LC-7).
#include "../../src/compiler/mir_staged_program_codec.h"
#include "../temporary_directory.h"
#include "gti/compiled_interface_types.h"
#include "gti/compiled_scalar_unit.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/persistent_declaration.h"
#include "gti/region_check.h"
#include "gti/region_relations.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <stdexcept>

GTI_UNIT_TEST(region_relations_scalar_interface) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  using namespace lang::driver;
  int failures = 0;
  const auto expect = [&](bool value, std::string_view what) {
    if (!value) {
      std::cerr << what << '\n';
      ++failures;
    }
  };
  const auto root = gti_test::temporaryDirectory();
  auto built = Frontend().analyze(
      root / "numbers.gti",
      "export module numbers; export int read(int& x) { return x; }\n");
  if (!built.canGenerateCode())
    throw std::runtime_error("invalid producer");
  const auto &read = built.hir.functionInstances().front();
  // The interface that a producer writes when the check left `row`.
  const auto select = [&](const std::optional<RegionRelations> &row) {
    MirProgram mir = built.mir;
    if (row)
      mir.recordRegionRelations({MirBodyKind::Function, read.id}, *row);
    auto lowered = LoweredProgramBuilder().build(
        built.program, built.semantics, built.hir, mir, mir, {},
        TargetInfo::host(), {}, built.nativeRegionProof());
    if (!lowered.valid())
      throw std::runtime_error("the producer did not lower");
    const std::vector<std::string> names{"read"};
    auto selected = CompiledScalarUnitBuilder().selectExports(
        *lowered.program, read.sourceUnit,
        {"numbers", "numbers", "numbers", ""}, names);
    // A producer that starts with the keys alone has to say the same.
    auto listed = selected;
    listed.front().relationPositions = "not from the check";
    CompiledScalarUnitBuilder::addRelations(
        CompiledScalarUnitBuilder().bindExports(*lowered.program,
                                                read.sourceUnit, selected),
        listed);
    expect(listed == selected, "two producers describe one function apart");
    return selected;
  };
  const auto accepted = determinedRegionRelations("one position", {});
  const auto known = select(accepted);
  const auto bytes = encodeCompiledLibraryInterface(known);
  expect(known.front().relationPositions == accepted.positions,
         "an accepted function lost its numbering");
  expect(bytes.starts_with("gti.callable-interface.6\n"), bytes);
  expect(decodeCompiledLibraryInterface(bytes) == known,
         "the interface does not read back");
  // A macro can call the function, and its saved program keeps the row.
  {
    using Codec = mir_detail::StagedProgramCodec;
    mir_detail::StagedLocals locals;
    (void)mir_detail::stagedInputKey(built.hir, built.failureMetadata,
                                     built.sourceGraph, built.semantics,
                                     locals);
    MirProgram mir = built.mir;
    const auto row = determinedRegionRelations(
        "two positions", {{0, 1}, {1, staticRelationPosition}});
    mir.recordRegionRelations({MirBodyKind::Function, read.id}, row);
    const auto saved = Codec::encode(mir, built.semantics, locals);
    const auto restored = Codec::decode(saved, built.hir, built.failureMetadata,
                                        built.semantics, locals);
    const RegionRelations *kept =
        restored ? restored->regionRelations({MirBodyKind::Function, read.id})
                 : nullptr;
    expect(kept && *kept == row, "a staged program lost its row");
    const auto place = saved.find(row.positions);
    expect(place != std::string::npos, "the row is not in the staged program");
    if (place != std::string::npos) {
      auto changed = saved;
      changed[place + row.positions.size()] = '?';
      expect(!Codec::decode(changed, built.hir, built.failureMetadata,
                            built.semantics, locals),
             "read a damaged row");
    }
  }
  auto damaged = bytes;
  damaged.replace(damaged.find(accepted.positions), 1, "x");
  try {
    (void)decodeCompiledLibraryInterface(damaged);
    expect(false, "read a damaged numbering");
  } catch (const std::invalid_argument &) {
  }
  try {
    (void)select(determinedRegionRelations("one position",
                                           {{0, staticRelationPosition}}));
    expect(false, "exported a function that requires more of its callers");
  } catch (const std::invalid_argument &) {
  }
  // The numbering alone is no proof: the check did not settle this function.
  auto unsettled = accepted;
  unsettled.determined = false;
  expect(select(unsettled).front().relationPositions.empty(),
         "exported what the check did not settle");
  // Without the check nothing changes, and nothing is claimed.
  const auto unknown = select(std::nullopt);
  const auto today = encodeCompiledLibraryInterface(unknown);
  expect(encodeCompiledLibraryInterface(select(RegionRelations{})) == today &&
             !today.starts_with("gti.callable-interface.6\n") &&
             unknown.front().relationPositions.empty(),
         "an unchecked producer changed its interface");

  for (const auto *signatures : {&known, &unknown}) {
    std::string source = "export module numbers;\n";
    CompiledDeclarationFacts facts;
    appendCompiledInterfaceSource(source, *signatures, facts);
    const auto facade = root / "api.gti";
    SourceLoader loader;
    auto graph = loader.load(
        root / "main.gti",
        "import \"api.gti\"; int main() { int x = 0; return read(x); }", {},
        {{facade.string(), source}});
    graph.markCompiledScalarInterface(graph.sourceUnitForPath(facade.string()),
                                      std::move(facts));
    const auto client = Frontend().analyzeLoaded(
        root / "main.gti", std::move(graph), loader.sources());
    for (const Diagnostic &diagnostic : client.diagnostics)
      std::cerr << diagnostic.message << '\n';
    const RegionRelations *row = nullptr;
    for (const auto &one : client.hir.functionInstances())
      if (one.source && one.source->name().lexeme == "read")
        row = client.mir.regionRelations({MirBodyKind::Function, one.id});
    if (signatures == &known)
      expect(row && *row == accepted, "the caller does not see the row");
    else
      expect(!row, "the caller sees a row that nothing determined");
  }
  return failures;
}

// A compiled function that did not prove that it leaves the globals alone may
// change each of them, so no global can be borrowed while it runs.
GTI_UNIT_TEST(region_relations_scalar_globals) {
  using namespace lang;
  using namespace lang::driver;
  const auto root = gti_test::temporaryDirectory();
  // Only the check in force records what an exported function was proven to do.
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  const auto built = Frontend(options).analyze(
      root / "numbers.gti",
      "export module numbers; mut int state = 1;\n"
      "export int read(int& x) { return x; }\n"
      "export int count(int& x) { state = state + 1; return x + state; }\n");
  if (!built.canGenerateCode())
    throw std::runtime_error("invalid producer");
  const auto lowered = LoweredProgramBuilder().build(
      built.program, built.semantics, built.hir, built.mir, built.mir, {},
      TargetInfo::host(), {}, built.nativeRegionProof());
  if (!lowered.valid())
    throw std::runtime_error("the producer did not lower");
  const std::vector<std::string> names{"read", "count"};
  const auto selected = CompiledScalarUnitBuilder().selectExports(
      *lowered.program, built.hir.functionInstances().front().sourceUnit,
      {"numbers", "numbers", "numbers", ""}, names);
  std::string source = "export module numbers;\n";
  CompiledDeclarationFacts facts;
  appendCompiledInterfaceSource(source, selected, facts);
  const auto facade = root / "api.gti";
  SourceLoader loader;
  auto graph = loader.load(root / "main.gti",
                           "import \"api.gti\"; mut int counter = 4;\n"
                           "int proven() { return read(counter); }\n"
                           "int unknown() { return count(counter); }\n"
                           "int main() { return proven() + unknown(); }",
                           {}, {{facade.string(), source}});
  graph.markCompiledScalarInterface(graph.sourceUnitForPath(facade.string()),
                                    std::move(facts));
  std::map<std::string, RegionVerdict> verdicts;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const RegionBodyReport &body : checkRegions(hir, mir, schemes).bodies)
      verdicts[body.name] = body.verdict;
  };
  options.inspectionOnly = true;
  (void)Frontend(options).analyzeLoaded(root / "main.gti", std::move(graph),
                                        loader.sources());
  if (verdicts["proven"] == RegionVerdict::Accepted &&
      verdicts["unknown"] == RegionVerdict::Rejected)
    return 0;
  for (const auto &[name, verdict] : verdicts)
    std::cerr << name << ": " << static_cast<int>(verdict) << '\n';
  return 1;
}
