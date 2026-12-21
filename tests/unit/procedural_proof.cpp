// A saved producer proof restores every fact its consumers read.
#include "../../src/compiler/mir_staged_program_codec.h"
#include "gti/frontend.h"
#include "unit_test.h"
#include <cstdlib>

GTI_UNIT_TEST(procedural_proof) {
  using namespace lang;
  const auto require = [](bool ok) {
    if (!ok)
      std::abort();
  };
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto verified) { unit = std::move(verified); };
  const auto result = Frontend(options).analyze(
      root / "tests/project/procedural_terminator_location/main.gti",
      std::nullopt, {stdlib / "prelude.gti"}, {}, {stdlib});
  // The fixture's macro ends by refusing its input, after it is verified.
  require(unit != nullptr);

  using Codec = mir_detail::StagedProgramCodec;
  static std::string saved;
  saved = Codec::seal({unit, 41, true, {}, {3, 7}});
  require(!saved.empty());
  // Installable once per process: each case has its own process.
  static const MacroProofAccess host{[] { return true; },
                                     [](std::string_view) { return saved; },
                                     [](std::string_view, std::string_view) {}};
  installProceduralExecutor([](std::shared_ptr<const VerifiedMacroUnit>,
                               MirProceduralRequest &, size_t, size_t,
                               std::uint64_t,
                               bool *) { return MirProceduralEvaluation{}; },
                            &host);
  const auto entry = unit->program().findFunctionInstance(unit->entry());
  const auto proof = Codec::load("key", result.semantics, entry->declaration,
                                 unit->syntaxTypes());
  require(proof && proof->steps == 41 && proof->native &&
          proof->pendingCallees == std::vector<FunctionId>{3, 7});
  const auto &restored = *proof->unit;
  require(restored.producerIdentity() == unit->producerIdentity());

  // Instruction 0 is a block's terminator, located through its statement.
  const auto same = [](const Token *a, const Token *b) {
    return a == b || (a && b && a->position == b->position &&
                      a->source == b->source && a->lexeme == b->lexeme);
  };
  size_t terminators = 0;
  for (const auto address : enumerateMirBodyAddresses(unit->program()))
    for (const auto &block : findMirBody(unit->program(), address)->blocks) {
      const auto *stop = unit->location(address, block.id, 0);
      terminators += stop != nullptr;
      require(same(stop, restored.location(address, block.id, 0)));
      for (const auto &op : block.instructions)
        require(same(unit->location(address, block.id, op.id),
                     restored.location(address, block.id, op.id)));
    }
  require(terminators != 0);

  // A damaged record is no proof.
  saved.pop_back();
  require(!Codec::load("key", result.semantics, entry->declaration,
                       unit->syntaxTypes()));
  return 0;
}
