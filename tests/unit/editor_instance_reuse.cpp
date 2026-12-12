// A fresh effect sweep can answer HIR under an adopted editor preamble,
// without publishing application instances to a later revision.
#include "gti/frontend.h"
#include "gti/instance_analysis_cache.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(editor_instance_reuse) {
  using namespace lang;
  const auto root = std::filesystem::current_path() / "instance-editor";
  const auto api = root / "api.gti";
  SourceOwnerDescriptor owner{.identity = "test",
                              .name = "test",
                              .packageRoot = root,
                              .sourceRoot = root,
                              .modules = {{"api", api}}};
  FrontendOptions options;
  options.lowerEntryUnitOnly = true;
  options.trustedBodies = TrustedBodyAnalysis::Reachable;
  options.cache = std::make_shared<FrontendCache>();
  options.preambleCache = std::make_shared<SemanticPreambleCache>();
  options.instanceCache = std::make_shared<InstanceAnalysisCache>();
  FrontendWorkMetrics metrics;
  metrics.traceInstanceRequests = true;
  options.workMetrics = &metrics;
  const auto check = [&](std::string expression, bool local) {
    options.reuseInstancesWithinAnalysis = local;
    metrics.clear();
    auto result = Frontend(options).analyze(
        root / "main.gti",
        "import api; T identity<T>(T value) { return " + expression +
            "; } int initial = identity(41); int main() { return initial; }",
        {},
        {{api.string(),
          "export module api; export int answer() { return 42; }"}},
        {}, {owner});
    if (!result.canGenerateCode() && expression != "missing")
      for (const auto &d : result.diagnostics)
        std::cerr << d.code << " " << d.message << '\n';
    return result;
  };
  const auto hits = [&] {
    return metrics.instanceWork[WorkKind::InstanceLocalHits];
  };
  if (!check("value", false).canGenerateCode() || hits()) {
    std::cerr << "invalid reference analysis\n";
    return 1;
  }
  const auto fresh = metrics.instanceWork;
  if (!check("value", true).canGenerateCode() ||
      !metrics.semanticPreambleAdoptions || !hits() ||
      metrics.instanceWork[WorkKind::SemanticFunctionInstance] + 1 !=
          fresh[WorkKind::SemanticFunctionInstance] ||
      options.instanceCache->stats().entries ||
      !fresh[WorkKind::InstanceRepeatedRequests] ||
      !metrics.instanceWork[WorkKind::InstanceUniqueRequests] ||
      metrics.instanceWork[WorkKind::InstanceProviderRequests] +
              metrics.instanceWork[WorkKind::InstanceEffectRequests] !=
          metrics.instanceWork[WorkKind::InstanceUniqueRequests] +
              metrics.instanceWork[WorkKind::InstanceRepeatedRequests]) {
    std::cerr << "adoptions " << metrics.semanticPreambleAdoptions
              << " local hits " << hits() << " repeats "
              << fresh[WorkKind::InstanceRepeatedRequests] << '\n';
    return 1;
  }
  const auto broken = check("missing", true);
  const auto reference = check("missing", false);
  if (broken.canGenerateCode() || broken.diagnostics.empty() ||
      broken.diagnostics.size() != reference.diagnostics.size() ||
      broken.diagnostics.front().code != reference.diagnostics.front().code) {
    std::cerr << "diagnostic mismatch\n";
    return 1;
  }
  return check("(value)", true).canGenerateCode() && hits() &&
                 !options.instanceCache->stats().entries
             ? 0
             : 1;
}
