// A saved producer proof restores every fact its consumers read.
#include "../../src/compiler/mir_staged_program_codec.h"
#include "gti/frontend.h"
#include "unit_test.h"
#include <cstdlib>
#include <iostream>
#include <map>

GTI_UNIT_TEST_OWN_ENGINE(procedural_proof) {
  gti_unit::useEarlierBorrowCheck(
      "a stored macro proof, which a native analysis does not make");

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
      root / "tests/slow/project/procedural_terminator_location/main.gti",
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
  static const MacroProofAccess host{
      [] { return true; },
      [](std::string_view, std::string_view) { return saved; },
      [](std::string_view, std::string_view, std::string_view,
         MacroProofAccess::Reach) {},
      [] { return MacroProofAccess::Reach::Shared; }};
  installProceduralExecutor([](std::shared_ptr<const VerifiedMacroUnit>,
                               MirProceduralRequest &, size_t, size_t,
                               std::uint64_t,
                               bool *) { return MirProceduralEvaluation{}; },
                            &host);
  const auto entry = unit->program().findFunctionInstance(unit->entry());
  const auto proof = Codec::load("key", "macro", result.semantics,
                                 entry->declaration, unit->syntaxTypes());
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
  require(restored.planIdentity() == unit->planIdentity());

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
    require(!Codec::load("key", "macro", result.semantics, entry->declaration,
                         unit->syntaxTypes()));
    saved = intact;
    require(Codec::load("key", "macro", result.semantics, entry->declaration,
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
  require(!Codec::load("key", "macro", result.semantics, entry->declaration,
                       unit->syntaxTypes()));
  return 0;
}

// A proof keeps only what the build that saves it has proved itself.
GTI_UNIT_TEST_OWN_ENGINE(procedural_proof_proves_again) {
  gti_unit::useEarlierBorrowCheck(
      "a stored macro proof, which a native analysis does not make");

  using namespace lang;
  const auto require = [](bool ok, const char *what) {
    if (!ok) {
      std::cerr << what << '\n';
      std::exit(1);
    }
  };
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  static std::size_t proofs = 0;
  static std::string saved, record;
  static bool offer = false;
  using Reach = MacroProofAccess::Reach;
  static auto reach = Reach::Shared, wrote = Reach::None;
  static const MacroProofAccess host{
      [] { return true; },
      [](std::string_view key, std::string_view) {
        return offer && key == saved ? record : std::string{};
      },
      [](std::string_view key, std::string_view, std::string_view bytes,
         Reach to) {
        ++proofs;
        record = bytes;
        saved = key;
        wrote = to;
      },
      [] { return reach; }};
  installProceduralExecutor([](std::shared_ptr<const VerifiedMacroUnit>,
                               MirProceduralRequest &, size_t, size_t,
                               std::uint64_t,
                               bool *) { return MirProceduralEvaluation{}; },
                            &host);

  class Store final : public StagedMacroStore {
  public:
    mutable std::map<std::string, std::string, std::less<>> programs;
    std::optional<std::string> read(std::string_view key) const override {
      const auto found = programs.find(key);
      return found == programs.end() ? std::nullopt
                                     : std::optional(found->second);
    }
    void write(std::string_view key, std::string_view program) const override {
      programs.insert_or_assign(std::string(key), std::string(program));
    }
    void writeRetryHint(std::string_view, std::string_view) const override {}
  };
  struct Build {
    std::size_t proofs, checks, hits, programs;
    std::string receipts;
  };
  const auto build = [&](const std::shared_ptr<Store> &store,
                         const std::string &receipts,
                         const std::string &packages = {}) {
    FrontendOptions options;
    options.stopAfter = FrontendPhase::Semantics;
    options.mirVerificationCache = std::make_shared<MirVerificationCache>();
    auto &cache = *options.mirVerificationCache;
    cache.setStagedMacroStore(store);
    cache.restoreVerifiedFunctionSnapshot(receipts, true);
    cache.packageRecords = packages;
    proofs = 0;
    const auto result = Frontend(options).analyze(
        root / "tests/slow/project/procedural_terminator_location/main.gti",
        std::nullopt, {stdlib / "prelude.gti"}, {}, {stdlib});
    return Build{
        proofs, cache.bodyStructureChecks(), cache.restoredFunctionHits(),
        cache.restoredStagedMacroPrograms(), cache.verifiedFunctionSnapshot()};
  };

  const auto empty = std::make_shared<Store>();
  const auto cold = build(empty, {});
  require(cold.proofs == 1 && cold.checks != 0 && cold.hits == 0 &&
              !cold.receipts.empty() && empty->programs.size() == 1,
          "the first build proves its macro and saves the proof");

  // A host returns the previous record under the same specialization key.
  // Both adding and changing package data must refuse that record.
  const auto alone = saved;
  offer = true;
  require(build(std::make_shared<Store>(), {}).proofs == 0,
          "the cold proof was not usable");
  for (const char *packages : {"one", "two"}) {
    require(build(std::make_shared<Store>(), {}, packages).proofs == 1 &&
                saved == alone,
            "package change did not replace evidence at the same locator");
    require(build(std::make_shared<Store>(), {}, packages).proofs == 0,
            "the replacement package proof was not usable");
  }
  offer = false;

  // The host decides who may read a proof, or that nobody may.
  require(wrote == Reach::Shared, "a shared proof went elsewhere");
  reach = Reach::Project;
  require(build(std::make_shared<Store>(), {}).proofs == 1 &&
              wrote == Reach::Project,
          "a project's proof went elsewhere");
  reach = Reach::None;
  require(build(std::make_shared<Store>(), {}).proofs == 0,
          "a proof was saved although the host refuses");
  reach = Reach::Shared;

  // Receipts alone: every body they answer is verified in full again.
  const auto receipts = build(std::make_shared<Store>(), cold.receipts);
  require(receipts.proofs == 1 && receipts.hits != 0 &&
              receipts.checks >= cold.checks &&
              receipts.receipts == cold.receipts,
          "a restored receipt is proved again before a proof keeps it");

  // The stored program too, although the build goes on with that one.
  const auto stored = std::make_shared<Store>(*empty);
  const auto both = build(stored, cold.receipts);
  require(both.proofs == 1 && both.programs == 1 &&
              both.checks >= cold.checks && both.receipts == cold.receipts,
          "a restored program is lowered and proved again");

  // A stored program that verifies but is not what lowering gives. Change
  // one byte at a time until builds have accepted a few such programs.
  const auto &[key, bytes] = *empty->programs.begin();
  std::size_t accepted = 0;
  for (std::size_t at = 0; at < bytes.size() && accepted < 3; ++at) {
    if (bytes[at] != 4)
      continue;
    const auto altered = std::make_shared<Store>();
    auto other = bytes;
    other[at] = 5;
    altered->programs.emplace(key, other);
    const auto after = build(altered, {});
    if (after.programs != 1)
      continue;
    ++accepted;
    require(after.proofs == 0, "a proof was saved for a differing program");
  }
  require(accepted != 0, "no differing program was accepted");
  return 0;
}
