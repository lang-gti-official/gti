// A generic copy can reuse verified class traits only while the local copy
// policy still agrees.
#include "../temporary_directory.h"
#include "gti/frontend.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

GTI_UNIT_TEST(checked_package_instance_traits) {
  using namespace lang;
  const auto root = gti_test::temporaryDirectory();
  const auto entry = root / "main.gti";
  const auto dependency = root / "token.gti";
  const std::string helper = R"(export module example.token;
export namespace ui {
  struct Token {
    Token() = default;
    Token(Token& other) = default;
    int value = 7;
  };
}
)";
  const std::string app = R"(import "token.gti";
int take<T>(T& source) { T copy = source; return 7; }
int main() { ui::Token token{}; return take(token); }
)";
  FrontendWorkMetrics work;
  const auto analyze = [&](const std::string &text,
                           std::shared_ptr<const CheckedPackageTypes> types) {
    work.clear();
    SourceLoader loader;
    auto graph = loader.load(entry, app, {}, {{dependency.string(), text}}, {},
                             std::nullopt,
                             {{.identity = "example-1",
                               .name = "example",
                               .packageRoot = root,
                               .sourceRoot = root}});
    const auto id = graph.sourceUnitForPath(dependency.string());
    if (types && id)
      graph.markVerifiedPackageBodies(
          id, std::make_shared<CheckedPackageFunctions>(), std::move(types));
    FrontendOptions options;
    options.workMetrics = &work;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    return Frontend(options).analyzeLoaded(entry, std::move(graph),
                                           loader.sources());
  };
  const auto producer = analyze(helper, nullptr);
  if (!producer.canGenerateCode() || work.semanticPackageInstanceTraitReuses)
    return 1;
  auto types = std::make_shared<CheckedPackageTypes>();
  for (const auto &instance : producer.hir.classInstances()) {
    const auto *info = producer.semantics.findClassType(instance.declaration);
    if (info && info->declaration &&
        info->declaration->name().lexeme == "Token")
      types->classes.emplace(info->declaration->name().position, info->traits);
  }
  const auto valid = analyze(helper, types);
  if (!valid.canGenerateCode() || !work.semanticPackageInstanceTraitReuses) {
    std::cerr << "generic copy did not reuse the matching class traits\n";
    return 1;
  }
  // Inject the earlier producer row at the same source position to exercise
  // the semantic cross-check independently of archive invalidation.
  auto changed = helper;
  const auto specifier = changed.find("default", changed.find("other)"));
  changed.replace(specifier, std::string_view("default").size(), "delete");
  const auto stale = analyze(changed, types);
  if (work.semanticPackageInstanceTraitReuses || stale.canGenerateCode() ||
      !std::ranges::any_of(stale.diagnostics, [](const auto &d) {
        return d.code == "GTI-S2003";
      })) {
    std::cerr << "stale package traits allowed a deleted copy\n";
    return 1;
  }
  return 0;
}
