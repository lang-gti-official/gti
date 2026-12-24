// A scalar interface has no source body, so its producer refuses a function
// that requires more of its callers than its signature says (RFC 0021, LC-7).
#include "../temporary_directory.h"
#include "gti/compiled_interface_types.h"
#include "gti/compiled_scalar_unit.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/persistent_declaration.h"
#include "gti/region_relations.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>

GTI_UNIT_TEST(region_relations_scalar_interface) {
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
    auto lowered =
        LoweredProgramBuilder().build(built.program, built.semantics, built.hir,
                                      mir, mir, {}, TargetInfo::host());
    if (!lowered.valid())
      throw std::runtime_error("the producer did not lower");
    const std::vector<std::string> names{"read"};
    return CompiledScalarUnitBuilder().selectExports(
        *lowered.program, read.sourceUnit,
        {"numbers", "numbers", "numbers", ""}, names);
  };
  const auto accepted = determinedRegionRelations("one position", {});
  const auto known = select(accepted);
  const auto bytes = encodeCompiledLibraryInterface(known);
  expect(known.front().relationPositions == accepted.positions,
         "an accepted function lost its numbering");
  expect(bytes.starts_with("gti.callable-interface.6\n"), bytes);
  expect(decodeCompiledLibraryInterface(bytes) == known,
         "the interface does not read back");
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
