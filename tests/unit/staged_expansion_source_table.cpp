// Repeated source paths must leave room for programs and expansion results.
#include "../../src/compiler/staged_dependency_results.h"
#include "gti/staged_dependency_cache.h"
#include "unit_test.h"

GTI_UNIT_TEST(staged_expansion_source_table) {
  using namespace lang;
  StagedExpansion sample;
  sample.source = TokenSourceName("caller.gti");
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
      decoded->syntax.origins != sample.syntax.origins ||
      decoded->syntax.tokens.size() != sample.syntax.tokens.size() ||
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
