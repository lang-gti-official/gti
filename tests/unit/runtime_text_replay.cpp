// Rebuild receipts preserve all non-literal source bytes and reject corrupt,
// overlapping, unproved and out-of-project edit ranges.
#include "../../src/driver/runtime_text_replay.h"
#include "gti/runtime_text_sites.h"
#include "unit_test.h"

#include <stdexcept>

namespace {
using namespace lang;
using namespace lang::driver;
using namespace lang::driver::detail;

void require(bool yes, const char *message) {
  if (!yes)
    throw std::runtime_error(message);
}

BuildSourceMaterialRecord material(SourceUnitId id, std::string path,
                                   std::string_view bytes) {
  Sha256 hash;
  hash.update(bytes);
  return {.id = id,
          .logicalIdentity = std::move(path),
          .bytes = bytes.size(),
          .sha256 = hash.finishHex()};
}
} // namespace

// Replay clients can validate a recorded scalar without the frontend query.
GTI_UNIT_TEST(body_query_input_value) {
  require(checkedBodyInputValue(SemanticType::Bool, "false") == 0 &&
              checkedBodyInputValue(SemanticType::Int32, "42") == 42,
          "replay rejected a canonical scalar input");
  require(!checkedBodyInputValue(SemanticType::Bool, "0") &&
              !checkedBodyInputValue(SemanticType::Int32, "042") &&
              !checkedBodyInputValue(SemanticType::Int32, "2147483648"),
          "replay accepted an input that needs a new type check");
  return 0;
}

GTI_UNIT_TEST(runtime_text_source_receipt) {
  const std::string source = R"(f("old", "old", "last");)";
  RuntimeTextInputs inputs;
  inputs.pathsById = {"", "main.gti", "dep.gti"};
  inputs.localById = {false, true, false};
  inputs.materials.units = {material(1, "main", source),
                            material(2, "dep", "dependency")};
  const auto fingerprint = buildSourceMaterialsSha256(inputs.materials);

  LlvmRuntimeTextPlan baseline;
  baseline.sites = {{.source = "main.gti",
                     .quoteOffset = 2,
                     .bytes = "old",
                     .allowsResize = true},
                    {.source = "main.gti", .quoteOffset = 9, .bytes = "old"},
                    {.source = "main.gti", .quoteOffset = 16, .bytes = "last"}};
  baseline.emittedSites = {true, true, false};
  baseline.fixedText = {"old", "", std::string("a\0b", 3)};
  const auto encoded = encodeRuntimeTextReceipt(fingerprint, baseline);
  auto receipt = decodeRuntimeTextReceipt(encoded);
  require(receipt && receipt->sourceFingerprint == fingerprint &&
              receipt->plan.fixedText == baseline.fixedText &&
              receipt->plan.emittedSites == baseline.emittedSites &&
              receipt->plan.sites[0].allowsResize &&
              !receipt->plan.sites[1].allowsResize,
          "receipt lost payload bytes or proof scope");
  require(!decodeRuntimeTextReceipt(encoded.substr(0, encoded.size() - 1)) &&
              !decodeRuntimeTextReceipt(encoded + "garbage") &&
              !decodeRuntimeTextReceipt("999999999999999999999999999999\n"),
          "malformed receipt decoded");

  SourceManager sources;
  const auto check = [&](std::string current, bool replay = true) {
    sources.set("main.gti", current);
    inputs.materials.units[0] = material(1, "main", current);
    auto plan = baseline;
    return matchRuntimeTextSources(inputs, sources, fingerprint, plan, replay);
  };
  require(check(source, false) && !check(source),
          "seeding and editing were confused");
  require(check(R"(f("different width", "new", "last");)"),
          "a resized first slot did not preserve the following slots");
  require(!check(R"(f("new", "wider", "last");)"),
          "width-restricted slot changed size");
  require(!check(R"(f("new", "old", "lost");)"), "unemitted slot changed");
  require(!check(R"(g("new", "old", "last");)"),
          "ordinary code change admitted");
  require(!check(R"(f("a\"b", "old", "last");)"), "escaped text admitted");
  inputs.localById[1] = false;
  require(!check(R"(f("new", "old", "last");)"),
          "out-of-project source admitted");
  inputs.localById[1] = true;
  inputs.materials.units[1] = material(2, "dep", "changed dependency");
  require(!check(R"(f("new", "old", "last");)"), "dependency change admitted");
  inputs.materials.units[1] = material(2, "dep", "dependency");
  baseline.sites[1].quoteOffset = baseline.sites[0].quoteOffset;
  require(!check(R"(f("new", "old", "last");)"),
          "overlapping receipt accepted");
  return 0;
}
