// Repeated source paths must leave room for programs and expansion results.
#include "../../src/compiler/staged_dependency_results.h"
#include "gti/build_inputs.h"
#include "gti/source_owner.h"
#include "gti/staged_dependency_cache.h"
#include "unit_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

GTI_UNIT_TEST(staged_expansion_source_table) {
  using namespace lang;
  StagedExpansion sample;
  sample.source = TokenSourceName("caller.gti");
  sample.observations = {
      {"app", "theme.css", MacroObservation::Kind::File, 45,
       std::string(32, 'a')},
      {"app", "override.css", MacroObservation::Kind::Absent, 0}};

  const std::string directory(256, 'x');
  for (std::size_t i = 0; i < 100; ++i) {
    // Include distinct token and origin paths and more names than fit in
    // the short table. Literal paths must still round-trip after overflow.
    const std::string path = directory + "/" + std::to_string(i < 90 ? 0 : i);
    Token token;
    token.source = TokenSourceName(path);
    sample.syntax.tokens.push_back(token);
    sample.syntax.origins.push_back({path + ".origin", i, i + 1, 2});
  }
  const auto encoded = encodeStagedExpansion(sample);
  const auto decoded = decodeStagedExpansion(encoded);
  if (!decoded || decoded->source != sample.source ||
      decoded->observations != sample.observations ||
      decoded->syntax.origins != sample.syntax.origins ||
      decoded->syntax.tokens.size() != sample.syntax.tokens.size() ||
      encodeStagedExpansion(sample, encoded.size()) != encoded ||
      !encodeStagedExpansion(sample, encoded.size() - 1).empty() ||
      decodeStagedExpansion(encoded.substr(0, encoded.size() - 1)))
    return 1;
  for (std::size_t i = 0; i < sample.syntax.tokens.size(); ++i)
    if (decoded->syntax.tokens[i].source != sample.syntax.tokens[i].source)
      return 1;

  StagedDependencyCache writer, reader;
  writer.prepare("outline", {}, {});
  for (int i = 0; i < 200; ++i)
    writer.retain("macro:" + std::to_string(i), encoded);
  writer.retain("program-v2:last", "reference");
  reader.prepare("outline", {}, writer.snapshot());
  return reader.find("macro:199") == encoded &&
                 reader.find("program-v2:last") == "reference"
             ? 0
             : 1;
}

namespace {
struct ObservationDirectory {
  std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("gti-macro-observation-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  bool created = std::filesystem::create_directory(root);

  ~ObservationDirectory() {
    std::error_code error;
    if (created)
      std::filesystem::remove_all(root, error);
  }
};
} // namespace

GTI_UNIT_TEST(staged_macro_observation_rollback) {
  using namespace lang;
  ObservationDirectory directory;
  if (!directory.created)
    return 1;
  const auto &root = directory.root;
  std::ofstream(root / "theme.css") << "first";
  MacroInputSnapshot producing(nullptr, 0);
  const auto producer = producing.packageFor(root / "main.gti");
  const auto input = producing.read(*producer, "theme.css");
  MacroInputSnapshot snapshot(nullptr, 0);
  const auto package = snapshot.packageFor(root / "main.gti");
  if (!package ||
      snapshot.replay(
          {{package->identity, "theme.css", MacroObservation::Kind::File,
            input.digest, input.contentSha256},
           {package->identity, "absent.css", MacroObservation::Kind::File,
            input.digest, input.contentSha256}}) ||
      !snapshot.hostInputs().empty())
    return 1;

  // A failed speculative frontend may have consumed the final five bytes
  // of the shared budget and recorded an absence. Restore the prior reads.
  MacroInputSnapshot trial(nullptr, MacroInputSnapshot::compilationLimit - 5);
  (void)trial.read(*producer, "prior");
  const auto previousInputs = trial.hostInputs();
  auto checkpoint = trial.checkpoint();
  if (trial.read(*producer, "theme.css").status != MacroFileRead::Status::Found)
    return 1;
  (void)trial.read(*producer, "new");
  trial.restore(std::move(checkpoint));
  std::ofstream(root / "five") << "other";
  if (trial.hostInputs() != previousInputs ||
      trial.read(*producer, "five").status != MacroFileRead::Status::Found)
    return 1;

  // The failed second read must roll back the successful first one.
  std::ofstream(root / "theme.css") << "second";
  MacroInputSnapshot revised(nullptr, 0);
  const auto newRead = revised.read(*producer, "theme.css");
  const auto absentRead = revised.read(*producer, "absent.css");
  const auto newInput = currentMacroHostInput(root, "theme.css");
  const auto absent = currentMacroHostInput(root, "absent.css");
  if (!newInput || !absent ||
      snapshot.replay({{package->identity, "theme.css", newInput->kind,
                        newRead.digest, input.contentSha256}}) ||
      !snapshot.hostInputs().empty() ||
      !snapshot.replay(
          {{package->identity, "theme.css", newInput->kind, newRead.digest,
            newRead.contentSha256},
           {package->identity, "absent.css", absent->kind, absentRead.digest}}))
    return 1;
  return snapshot.hostInputs() ==
                 std::vector<MacroHostInput>{*absent, *newInput}
             ? 0
             : 1;
}

GTI_UNIT_TEST(staged_macro_producer_inputs) {
  using namespace lang;
  using Kind = MacroObservation::Kind;
  ObservationDirectory directory;
  if (!directory.created)
    return 1;
  const auto &root = directory.root;
  std::ofstream(root / "theme") << "first";
  std::ofstream(root / "other") << "other";

  MacroInputSnapshot source(nullptr, 0);
  const auto owner = source.packageFor(root / "main.gti");
  const auto first = source.read(*owner, "theme");
  const auto other = source.read(*owner, "other");
  (void)source.read(*owner, "optional");
  const MacroObservation found{owner->identity, "theme", Kind::File,
                               first.digest, first.contentSha256};
  const MacroObservation second{owner->identity, "other", Kind::File,
                                other.digest, other.contentSha256};
  const MacroObservation absent{owner->identity, "optional", Kind::Absent};

  // A direct identity written in a proof is not permission to look up a path.
  MacroInputSnapshot current(nullptr, MacroInputSnapshot::compilationLimit - 5);
  if (current.matches({found}) || current.replay({found}))
    return 1;
  const auto target = current.packageFor(root / "main.gti");
  auto checkpoint = current.checkpoint();
  const auto discarded = current.packageFor(root / "speculative/entry.gti");
  current.restore(std::move(checkpoint));
  if (current.package(discarded->identity) ||
      !current.package(target->identity))
    return 1;
  BuildInputs::record();
  const BuildInputs::Apart apart;
  // Even successful execution-only checks do not reserve any bytes. A
  // preparation replay must fit, and a failure cannot keep the first read.
  if (!current.matches({found, second, absent}) ||
      current.replay({found, second}) || !current.hostInputs().empty() ||
      !BuildInputs::describe().empty())
    return 1;
  auto bad = found;
  bad.contentSha256[0] ^= 1;
  if (current.matches({bad}) || current.replay({absent, bad}))
    return 1;
  bad = found;
  bad.path = "../theme";
  if (current.matches({bad}) || current.replay({bad}))
    return 1;
  bad = absent;
  bad.contentSha256 = first.contentSha256;
  if (current.matches({bad}) || !BuildInputs::describe().empty())
    return 1;

  // Execution-only probes did not pin these bytes or the negative lookup.
  // The snapshot that actually read the inputs still sees its first values.
  std::ofstream(root / "theme") << "later";
  std::ofstream(root / "optional") << "new";
  if (current.matches({found}) || current.matches({absent}) ||
      !source.matches({found, absent}) || !current.hostInputs().empty() ||
      !BuildInputs::describe().empty())
    return 1;
  if (!current.replay({second}) || current.hostInputs().size() != 1 ||
      BuildInputs::describe().empty() ||
      current.read(*target, "theme").status != MacroFileRead::Status::Rejected)
    return 1;
  return 0;
}

GTI_UNIT_TEST(staged_macro_preparation_capture) {
  using namespace lang;
  using Kind = MacroObservation::Kind;
  using Observations = std::vector<MacroObservation>;
  ObservationDirectory directory;
  if (!directory.created)
    return 1;
  const auto &root = directory.root;
  std::ofstream(root / "shared") << "first";
  MacroInputSnapshot snapshot(nullptr,
                              MacroInputSnapshot::compilationLimit - 5);
  const auto owner = snapshot.packageFor(root / "main.gti");
  const auto read = snapshot.read(*owner, "shared");
  const MacroObservation file{owner->identity, "shared", Kind::File,
                              read.digest, read.contentSha256};
  const MacroObservation absent{owner->identity, "optional", Kind::Absent};

  // The first observation belongs to an earlier expansion. Both the
  // outer and inner preparation must retain it even with no bytes left.
  auto outer = snapshot.capture();
  snapshot.record({file}, "constant.gti");
  if (snapshot.declarationInputs("constant.gti") != Observations{file} ||
      snapshot.declarationInputs("other.gti") != Observations{})
    return 1;
  auto checkpoint = snapshot.checkpoint();
  {
    auto inner = snapshot.capture();
    if (!snapshot.replay({absent, file}))
      return 1;
    snapshot.record({file, absent}, "constant.gti");
    if (snapshot.declarationInputs("constant.gti") !=
        Observations{file, absent})
      return 1;
    if (inner.observations() != Observations{absent, file} ||
        outer.observations() != Observations{file, absent})
      return 1;
    snapshot.restore(std::move(checkpoint));
    if (snapshot.declarationInputs("constant.gti") != Observations{file} ||
        inner.observations() || outer.observations() != Observations{file} ||
        snapshot.hostInputs().size() != 1)
      return 1;
  }
  // A concurrent request shares snapshot bytes without contaminating this
  // producer's observations. An uncommitted worker cannot supply evidence.
  std::set<MacroHostInput> pending;
  (void)snapshot.read(*owner, "optional", &pending);
  std::thread worker([&] {
    snapshot.commit(std::move(pending));
    snapshot.record({absent});
  });
  worker.join();
  if (outer.observations() != Observations{file})
    return 1;
  (void)snapshot.read(*owner, "cancelled", &pending);
  snapshot.record({{owner->identity, "cancelled", Kind::Absent}});
  return outer.observations() ? 1 : 0;
}

GTI_UNIT_TEST(staged_macro_package_identity) {
  using namespace lang;
  ObservationDirectory directory;
  if (!directory.created)
    return 1;
  const auto &root = directory.root;
  std::filesystem::create_directory(root / "library");
  std::ofstream(root / "style") << "owner";
  std::ofstream(root / "library/style") << "other";
  std::vector<SourceOwnerDescriptor> owners{
      {.identity = "app",
       .name = "app",
       .packageRoot = root,
       .dependencies = {{"skin", "lib"}}},
      {.identity = "lib", .name = "theme", .packageRoot = root / "library"},
      {.identity = "other", .name = "other", .packageRoot = root}};
  const auto registry = [&] {
    return std::make_shared<const SourceOwnerRegistry>(owners);
  };
  MacroInputSnapshot snapshot(registry(), 0);
  const auto library = snapshot.package("lib");
  const auto read = snapshot.read(*library, "style");
  const MacroObservation style{"lib", "style", MacroObservation::Kind::File,
                               read.digest, read.contentSha256};
  auto other = style;
  other.package = "app";
  if (!snapshot.matches({style}) || snapshot.matches({other}))
    return 1;
  const auto identity = [&] {
    return MacroInputSnapshot(registry(), 0).packageIdentity("app");
  };
  const auto before = identity();
  if (before.empty() || !snapshot.packageIdentity("unknown").empty())
    return 1;
  owners[2].name = "unrelated";
  if (identity() != before)
    return 1;
  // A queried alias absent on a transitively reachable handle now exists.
  owners[1].dependencies.push_back({"extra", "other"});
  if (identity() == before)
    return 1;
  owners[1].dependencies.clear();
  owners[0].dependencies[0].targetIdentity = "other";
  if (identity() == before)
    return 1;
  owners[0].dependencies[0].targetIdentity = "lib";
  owners.push_back(owners[1]);
  return identity().empty() &&
                 !MacroInputSnapshot(registry(), 0).matches({style})
             ? 0
             : 1;
}

GTI_UNIT_TEST(staged_project_macro_closure) {
  using namespace lang;
  const auto digest = [](char fill) { return std::string(64, fill); };
  StagedDependencyCache cache;
  const std::vector<StagedDependencyCache::ProjectUnit> initial{
      {},
      {digest('a'), {2}},
      {digest('b'), {1, 3}},
      {digest('c'), {}},
      {digest('d'), {}}};
  cache.setProjectUnits(initial);
  const std::string before(cache.projectMacroInput(1));
  if (before.empty())
    return 1;

  auto edited = initial;
  edited[4].sourceDigest = digest('e');
  cache.setProjectUnits(edited);
  if (cache.projectMacroInput(1) != before)
    return 1;
  edited[3].sourceDigest = digest('f');
  cache.setProjectUnits(edited);
  if (cache.projectMacroInput(1).empty() ||
      cache.projectMacroInput(1) == before)
    return 1;
  edited[3].sourceDigest.clear();
  cache.setProjectUnits(edited);
  return cache.projectMacroInput(1).empty() ? 0 : 1;
}

GTI_UNIT_TEST(staged_observation_table_isolated) {
  using namespace lang;
  StagedDependencyCache writer, reader;
  writer.prepare("outline", {}, {});
  writer.prepareObservedExpansions({}, {false, true});
  writer.retainObservedExpansion("macro:asset", "expansion");
  writer.retain("constant:asset", "constant");
  const auto observations = writer.observedExpansionSnapshot();
  const auto evaluations = writer.snapshot();
  reader.prepare("outline", {}, {});
  reader.prepareObservedExpansions(observations, {false, true});
  if (reader.findObservedExpansion("macro:asset") != "expansion" ||
      !reader.find("constant:asset").empty() ||
      !reader.findObservedExpansion("constant:asset").empty())
    return 1;
  reader.prepare("outline", {}, evaluations);
  if (!reader.find("macro:asset").empty() ||
      reader.find("constant:asset") != "constant")
    return 1;
  reader.prepare("changed outline", {}, {});
  reader.prepareObservedExpansions(observations, {false, true});
  return reader.findObservedExpansion("macro:asset").empty() ? 0 : 1;
}

GTI_UNIT_TEST(staged_deferred_expansion_budget) {
  using namespace lang;
  StagedDependencyCache cache, reader;
  cache.prepare("outline", {}, {});
  const auto room = cache.expansionRoom(1);
  auto pending = cache.deferExpansion("a", "old", false);
  if (!pending || cache.expansionRoom(1) != room - 4 ||
      !cache.snapshot().empty())
    return 1;
  auto copy = pending;
  pending = {};
  if (cache.expansionRoom(1) != room - 4)
    return 1;
  copy = {};
  if (cache.expansionRoom(1) != room)
    return 1;

  auto previous = cache.deferExpansion("a", "previous", false);
  cache.prepare("outline", {}, {});
  auto current = cache.deferExpansion("b", "current", true);
  if (!previous || !current)
    return 1;
  previous(cache);
  current(cache);
  current(cache);
  reader.prepare("outline", {}, cache.snapshot());
  reader.prepareObservedExpansions(cache.observedExpansionSnapshot(),
                                   {false, true});
  return reader.find("a").empty() && reader.find("b").empty() &&
                 reader.findObservedExpansion("b") == "current" &&
                 cache.expansionRoom(1) == room - 8
             ? 0
             : 1;
}
