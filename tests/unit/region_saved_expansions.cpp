// What a macro made for a build with the earlier check says nothing about the
// lifetimes in it. The lifetime check runs the macro again.
#include "gti/frontend.h"
#include "gti/mir_verification_cache.h"
#include "gti/semantic_analyzer.h"
#include "gti/staged_dependency_cache.h"
#include "unit_test.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>

namespace {
using namespace lang;

constexpr const char *library = R"gti(export module library;
import std.syntax;
export #macro(proc) std::syntax::expr passes(std::syntax::tokens input) {
  return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64));
}
)gti";
constexpr const char *program = R"gti(import "library.gti";
int main() { return passes!({2}) - 2; }
)gti";

FrontendResult load() {
  const auto stdlib = std::filesystem::path(__FILE__)
                          .parent_path()
                          .parent_path()
                          .parent_path() /
                      "stdlib";
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-saved-expansions-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  std::ofstream(directory / "library.gti") << library;
  std::ofstream(directory / "main.gti") << program;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  auto result =
      Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                {stdlib / "prelude.gti"}, {}, {stdlib});
  std::filesystem::remove_all(directory);
  return result;
}
} // namespace

// Asks SemanticVisitor directly: Frontend gives an enforcing analysis no store
// at all (frontend.cpp, `borrowCheck.require`). A visitor does not keep one
// either, so each of the two guards in it hides the other.
GTI_UNIT_TEST(region_constants_from_no_saved_expansion) {
  const auto loaded = load();
  std::size_t units = 1;
  while (loaded.sourceGraph.findUnit(units))
    ++units;
  // How many expansions came from `saved`; none if the analysis failed.
  const auto used = [&](std::string &saved, bool native) {
    const auto cache = std::make_shared<MirVerificationCache>();
    cache->stagedDependencies = std::make_shared<StagedDependencyCache>();
    cache->stagedDependencies->prepare("outline", std::vector(units, true),
                                       saved);
    SemanticVisitor visitor(TargetInfo::host(), &loaded.sourceGraph, false,
                            nullptr, &loaded.sources, RawPointerAuditMode::Off,
                            false, TrustedBodyAnalysis::Complete);
    visitor.setNativeBorrowCheck(native);
    visitor.setProceduralVerificationCache(cache);
    if (!visitor.check(loaded.program)) {
      for (const Diagnostic &error : visitor.errors())
        std::cerr << error.code << ' ' << error.message << '\n';
      return std::optional<std::size_t>{};
    }
    if (saved.empty())
      saved = cache->stagedDependencies->snapshot();
    return std::optional(cache->stagedDependencies->expansions);
  };
  std::string saved;
  const auto expect = [](bool ok, const char *message) {
    if (!ok)
      std::cerr << message << '\n';
    return ok ? 0 : 1;
  };
  int failures = expect(used(saved, false) == 0u, "the first build failed");
  failures += expect(!saved.empty(), "the first build saved nothing");
  failures += expect(used(saved, false) > 0u, "the second build made it again");
  failures +=
      expect(used(saved, true) == 0u, "the lifetime check used a saved one");
  return failures;
}
