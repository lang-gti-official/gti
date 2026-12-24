#include "gti/driver/package_documentation.h"

#include "gti/driver/native_toolchain.h"
#include "gti/driver/project_facts.h"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace lang::driver {
namespace {

std::string diagnosticsMessage(const std::vector<Diagnostic> &diagnostics,
                               std::string_view fallback) {
  std::string message(fallback);
  for (const auto &diagnostic : diagnostics)
    message += "\n" + diagnostic.code + ": " + diagnostic.message;
  return message;
}

} // namespace

DocumentationIndex documentPackage(const std::filesystem::path &start,
                                   bool includePrivate, bool noDeps) {
  const ProjectFactsResult resolved = resolveProjectFacts(start);
  if (!resolved.succeeded())
    throw std::runtime_error(diagnosticsMessage(
        resolved.diagnostics,
        "Could not resolve the package for documentation. Check gti.toml and "
        "materialize locked dependencies first."));
  const ProjectFacts &facts = *resolved.facts;
  const auto &selected = facts.selectedPackage();
  const auto &roots = facts.packageSourceRoots();
  const auto owner = std::find_if(roots.begin(), roots.end(),
                                  [&](const PackageSourceRoot &root) {
                                    return root.identity == selected.identity;
                                  });
  if (owner == roots.end())
    throw std::runtime_error("The selected package has no source owner.");

  std::vector<std::string> modules;
  for (const auto &[name, path] : owner->modules) {
    (void)path;
    modules.push_back(name);
  }
  std::sort(modules.begin(), modules.end());
  modules.erase(std::unique(modules.begin(), modules.end()), modules.end());

  // A conventional source-only package may have a program root but no
  // exported module map. Analyze its ordinary root directly in that case.
  std::filesystem::path entry;
  std::optional<std::string> entrySource;
  if (modules.empty()) {
    const auto target = std::find_if(
        facts.targets().begin(), facts.targets().end(),
        [](const ProjectFactsTarget &candidate) {
          return candidate.kind == ProjectTargetKind::CompiledLibrary;
        });
    if (target != facts.targets().end())
      entry = target->root;
    else if (!facts.targets().empty())
      entry = facts.targets().front().root;
    else if (std::filesystem::is_regular_file(selected.sourceRoot / "main.gti"))
      entry = selected.sourceRoot / "main.gti";
    else if (std::filesystem::is_regular_file(selected.sourceRoot / "lib.gti"))
      entry = selected.sourceRoot / "lib.gti";
    else
      throw std::runtime_error("Package '" + selected.name +
                               "' has no registered modules or conventional "
                               "main.gti/lib.gti source to document.");
  } else {
    entry = selected.sourceRoot / "__gti_documentation_consumer__.gti";
    std::string source;
    for (const std::string &module : modules)
      source += "import " + module + ";\n";
    entrySource = std::move(source);
  }

  const auto layout = discoverToolchainLayout(nullptr).standardLibrary;
  if (!std::filesystem::is_regular_file(layout.prelude))
    throw std::runtime_error("Could not find the GTI standard-library "
                             "prelude; set GTI_STDLIB_PATH.");

  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.toolingOccurrences = true;
  options.limits = facts.compileLimits();
  options.configurationFlags = facts.configurationFlags();
  if (const auto config = facts.analysisConfiguration(
          facts.defaultProfileName(), TargetInfo::host(),
          RuntimeProfile::Hosted)) {
    options.target = config->target();
    options.configurationFlags = config->configurationFlags();
    options.declaredConfigurationFlags = config->declaredConfigurationFlags();
  }
  const FrontendResult frontend = Frontend(options).analyze(
      entry, entrySource, {layout.prelude}, {}, {layout.root}, roots);
  if (!frontend.sourceValid || !frontend.syntaxValid ||
      !frontend.semanticValid || hasErrorDiagnostics(frontend.diagnostics))
    throw std::runtime_error(diagnosticsMessage(
        frontend.diagnostics, "Could not analyze package source for "
                              "documentation."));

  auto projected = DocumentationQueries().packageIndex(
      frontend, selected.identity, includePrivate, !noDeps);
  if (!projected.valid()) {
    std::string message = "Could not project package documentation.";
    for (const auto &error : projected.errors)
      message += "\n" + error;
    throw std::runtime_error(message);
  }
  projected.index.packageName = selected.name;
  projected.index.packageVersion = selected.version;
  return std::move(projected.index);
}

} // namespace lang::driver
