// Repeated source paths must leave room for programs and expansion results.
#include "../../src/compiler/staged_dependency_results.h"
#include "gti/staged_dependency_cache.h"
#include "unit_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>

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

GTI_UNIT_TEST(staged_macro_observation_rollback) {
  using namespace lang;
  namespace fs = std::filesystem;
  const auto root =
      fs::temp_directory_path() /
      ("gti-macro-observation-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  if (!fs::create_directory(root))
    return 1;
  struct Directory {
    fs::path root;
    ~Directory() {
      std::error_code error;
      fs::remove_all(root, error);
    }
  } directory{root};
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
