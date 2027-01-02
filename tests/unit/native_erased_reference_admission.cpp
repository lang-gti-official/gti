// Final native authority is required after erasure and restoration.
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/native_region_proof.h"
#include "unit_test.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

GTI_UNIT_TEST(native_erased_reference_admission) {
  using namespace lang;
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto library = root / "stdlib";
  const auto fixtures = root / "tests/project/native_borrow_erasure";
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  int failures = 0;
  for (const auto name :
       {"span_live", "restore_read", "restore_mut", "restore_shared",
        "own_read_live", "span_clear", "span_move", "span_expiry",
        "erase_readonly", "kept_return", "shared_to_mut", "own_read_mutated",
        "own_read_expired", "restore_stored", "restore_interior",
        "destroy_reinitialize"}) {
    std::ifstream file(fixtures / (std::string(name) + ".gti"));
    const std::string source(std::istreambuf_iterator<char>(file), {});
    const bool positive = std::string_view(name) == "span_live" ||
                          std::string_view(name) == "restore_read" ||
                          std::string_view(name) == "restore_mut" ||
                          std::string_view(name) == "restore_shared" ||
                          std::string_view(name) == "own_read_live";
    auto result =
        Frontend(options).analyze(std::string(name) + ".gti", source,
                                  {library / "prelude.gti"}, {}, {library});
    const auto proof = result.nativeRegionProof();
    const bool valid =
        !source.empty() &&
        (positive
             ? result.canGenerateCode() && proof &&
                   result.mir.requiresNativeBorrowProof() &&
                   proof->verifyOptimized(result.mir, {}).valid() &&
                   !LoweredProgramBuilder()
                        .build(result.program, result.semantics, result.hir,
                               result.mir, result.mir, {}, TargetInfo::host())
                        .valid()
             : !result.canGenerateCode() && !proof);
    if (!valid) {
      ++failures;
      std::cerr << name << ": native authority boundary failed\n";
      for (const auto &diagnostic : result.diagnostics)
        std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    }
  }
  return failures;
}
