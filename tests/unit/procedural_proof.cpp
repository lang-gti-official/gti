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
  const std::string body(33, 'S'), loan(33, 'L');
  StagedEffects effects{.program = "Hown"};
  effects.keep({.key = "constexpr:Hnested",
                .bytes = "first",
                .prepared = 1,
                .verified = false});
  StagedEffects::Program own{.key = "Hown",
                             .bytes = "second",
                             .prepared = 1,
                             .macro = true,
                             .receipts = {{body, true}, {loan, false}}};
  for (const auto &boundary : {std::vector<std::size_t>{3}, {1, 2}, {3}})
    own.check(body, boundary, boundary.size() == 1);
  effects.keep(own);
  effects.reside("result", {.depth = 2, .pendingCallees = {5}, .native = true});
  saved = Codec::seal({unit, 41, true, {}, {3, 7}, effects, {4, 9}});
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
  // What staging the producer published comes back whole and in order.
  const auto &kept = proof->effects;
  require(proof->consulted == std::vector<FunctionId>{4, 9} &&
          kept.program == effects.program && kept.programs.size() == 2 &&
          kept.programs[0].key == "constexpr:Hnested" &&
          kept.programs[0].bytes == "first" && !kept.programs[0].verified &&
          kept.programs[1].key == "Hown" && kept.programs[1].macro &&
          kept.programs[1].prepared == 1 && kept.programs[1].verified &&
          kept.programs[1].receipts == own.receipts &&
          kept.programs[1].ordered() == own.ordered() &&
          own.ordered().size() == 2 && kept.residents.size() == 1 &&
          kept.residents.at("result").depth == 2 &&
          kept.residents.at("result").native &&
          kept.residents.at("result").pendingCallees ==
              std::vector<std::size_t>{5});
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

  // Nor may a proof publish what its program was not verified with: another
  // receipt or another program row.
  const auto refused = [&](std::string_view from, std::string_view to) {
    const auto intact = saved;
    const auto at = saved.rfind(from);
    require(at != std::string::npos && from.size() == to.size());
    saved.replace(at, from.size(), to);
    require(!Codec::load("key", result.semantics, entry->declaration,
                         unit->syntaxTypes()));
    saved = intact;
    require(Codec::load("key", result.semantics, entry->declaration,
                        unit->syntaxTypes())
                .has_value());
  };
  refused(std::string(33, 'S'), std::string(32, 'S') + "T");
  refused("second", "sEcond");
  refused("constexpr:Hnested", "constexpr:Hnestee");
  // A receipt of the wrong shape is not saved at all.
  auto malformed = effects;
  malformed.programs[1].receipts.emplace("Sshort", true);
  require(Codec::seal({unit, 41, true, {}, {}, malformed, {}}).empty());

  // A damaged record is no proof.
  saved.pop_back();
  require(!Codec::load("key", result.semantics, entry->declaration,
                       unit->syntaxTypes()));
  return 0;
}
