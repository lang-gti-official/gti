#pragma once

#include "gti/declaration_generation.h"
#include "gti/driver/manifest.h"
#include "gti/source_graph.h"
#include "gti/standard_library.h"
#include "gti/tracked_outputs.h"

#include <memory>
#include <unordered_map>

namespace lang::driver {

class ProjectWorkspace;

struct ProjectGenerationPlan {
  struct Registration {
    ProjectDeclarationGenerator manifest;
    std::vector<PackageSourceRoot> compileTimeSources;
  };
  struct OutputRegistration {
    ProjectTrackedOutput manifest;
    std::vector<PackageSourceRoot> compileTimeSources;
  };

  std::filesystem::path packageRoot;
  std::filesystem::path outputRoot;
  std::string packageName;
  std::vector<Registration> registrations;
  std::vector<OutputRegistration> outputs;

  [[nodiscard]] bool appliesTo(std::string_view target) const;
  [[nodiscard]] bool appliesOutputsTo(std::string_view target) const;
};

[[nodiscard]] std::shared_ptr<const ProjectGenerationPlan>
projectGenerationPlan(const ProjectWorkspace &workspace);

struct PreparedProjectGeneration {
  std::string identity;
  std::vector<std::filesystem::path> inputs;
  std::vector<MacroHostInput> macroInputs;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;
  std::shared_ptr<const TrackedOutputEvaluator> outputEvaluator;
  bool cancelled = false;
};

// Collect every declared input interface before starting any generator. Peer
// plans are read-only. An editor supplies the same unsaved source overlay to
// each plan and the compile-time dependency.
[[nodiscard]] PreparedProjectGeneration prepareProjectDeclarationGeneration(
    FrontendOptions &options, const ProjectGenerationPlan &plan,
    std::string_view targetName, std::string_view profileName,
    const std::filesystem::path &targetEntry,
    const std::vector<PackageSourceRoot> &destinationSources,
    const StandardLibraryLayout &standardLibrary,
    const std::unordered_map<std::string, std::string> &overlays = {});

} // namespace lang::driver
