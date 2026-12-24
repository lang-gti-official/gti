// Entry scratch above macro_abi::stackScratchWords is request-owned host
// memory (RFC 0020 Phase 5, D-9 / A-3): a macro with scratch at the bound
// and one word above it give the interpreter's expansion and steps, the
// first on the entry's stack, the second in the host's zeroed block.
#include "../../src/compiler/procedural_lowering.h"
#include "../../src/driver/procedural_protocol.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "unit_test.h"
#include <cstdlib>
#include <fstream>
#include <unistd.h>

namespace {
using namespace lang;
using namespace lang::driver::worker;

struct Caller {
  std::shared_ptr<SyntaxBudget> budget = std::make_shared<SyntaxBudget>();
  SyntaxArena arena{1, 2, []() { return 3; }, {}, {}, {}, budget};
  MirProceduralRequest request{.arena = arena};
  Caller() {
    const std::string text = "{7}";
    Lexer lexer;
    auto tokens = lexer.scan(text, "app.gti");
    require(!lexer.hadError());
    tokens.pop_back();
    request.input = arena.capture(captureSyntax(tokens, text));
  }
};

// A macro whose helper reads `count` distinct class constants: each is a
// storage slot of the entry's scratch.
std::shared_ptr<const VerifiedMacroUnit>
macroWith(const std::filesystem::path &root, const std::filesystem::path &dir,
          size_t count) {
  {
    std::ofstream library(dir / "library.gti");
    library << "export module library;\nimport std.syntax;\n"
               "class P { public: int v = 0; constexpr P(int x) : v(x) {} };\n";
    for (size_t i = 0; i < count; ++i)
      library << "constexpr P c" << i << " = P(" << i % 7 << ");\n";
    library << "constexpr int total() {\n  mut int s = 0;\n";
    for (size_t i = 0; i < count; ++i)
      library << "  s += c" << i << ".v;\n";
    library << "  return s;\n}\n"
               "export #macro(proc) std::syntax::expr pick(std::syntax::tokens "
               "input) {\n  if (total() < 0)\n    return std::syntax::fail("
               "std::syntax::location(input, 1u64, 2u64), \"neg\");\n"
               "  return std::syntax::parse(std::syntax::slice(input, 1u64, "
               "2u64));\n}\n";
    std::ofstream main(dir / "main.gti");
    main << "import \"library.gti\";\nint main() { return pick!({7}) - 7; }\n";
  }
  const auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto verified) {
    if (!unit)
      unit = std::move(verified);
  };
  auto result = Frontend(options).analyze(
      dir / "main.gti", std::nullopt, {stdlib / "prelude.gti"}, {}, {stdlib});
  require(result.semanticValid && unit);
  return unit;
}

GTI_UNIT_TEST(procedural_scratch) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  std::string pattern =
      (std::filesystem::temp_directory_path() / "gti-scratch-XXXXXX").string();
  require(mkdtemp(pattern.data()) != nullptr);
  const std::filesystem::path dir(pattern);
  constexpr size_t steps = 1000000;
  for (const size_t words :
       {macro_abi::stackScratchWords, macro_abi::stackScratchWords + 1}) {
    // Two words of entry state and none for arguments or filled constants.
    auto unit = macroWith(root, dir, words - 2 - 3);
    const auto plan = ProceduralLowering::macro(unit);
    require(plan.scratchSize() == words);
    Caller interpreted;
    bool layout = false;
    auto reference = unit->evaluate(interpreted.request, steps, 2, layout);
    require(reference.expression && reference.expression->syntax &&
            reference.expression->syntax->text == "7" &&
            reference.execution.failure == ConstantEvaluationFailure::None);
    // One-shot worker, with the emitted IR.
    Caller native;
    Inspection proof;
    auto expansion = inspect(unit, native.request, steps, 2, proof);
    const bool hosted = words > macro_abi::stackScratchWords;
    require(expansion.expression && expansion.expression->syntax &&
            expansion.expression->syntax->text == "7" &&
            expansion.execution.steps == reference.execution.steps &&
            expansion.execution.failure == ConstantEvaluationFailure::None);
    require(proof.request.scratch == (hosted ? words : 0));
    require((proof.ir.find("scratch.count") != std::string::npos) == hosted);
    // Resident: the same, twice on one worker.
    configureResidentForTest(1, 1, 64);
    for (unsigned round = 0; round < 2; ++round) {
      Caller resident;
      auto again = runProcedural(unit, resident.request, steps, 2);
      require(again.expression && again.expression->syntax &&
              again.expression->syntax->text == "7" &&
              again.execution.steps == reference.execution.steps);
    }
    configureResidentForTest(0, 1, 64);
  }
  std::filesystem::remove_all(dir);
  return 0;
}
} // namespace
