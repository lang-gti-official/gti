#pragma once

#include "gti/diagnostic.h"
#include "gti/documentation.h"
#include "gti/driver/documentation_html.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace lang::driver {

struct PackageDocumentationRequest {
  std::filesystem::path start = ".";
  // A workspace package, as `--package` selects one for `gti check`.
  std::optional<std::string> package;
  bool includePrivate = false;
  bool includeDependencies = true;
};

struct PackageDocumentationResult {
  std::optional<DocumentationIndex> index;
  std::filesystem::path packageRoot;
  // Source-located reasons for a missing index, rendered like `gti check`.
  std::vector<Diagnostic> diagnostics;
  SourceManager sources;
  // A failure that no source location describes.
  std::string error;
};

// Resolves the package with the dependency policy of `gti check` and analyzes
// its modules and executable roots. Runs no build program and compiles nothing.
[[nodiscard]] PackageDocumentationResult
documentPackage(const PackageDocumentationRequest &request);

struct DocumentationSiteWrite {
  std::filesystem::path directory;
  // The default location also accepts the single files that earlier versions
  // of `gti doc` wrote there.
  bool defaultLocation = false;
};

// Replaces the generated site in one directory. A manifest records the files
// each run wrote; only those are ever removed, and a non-empty directory
// without a manifest is refused. Returns an error message on failure.
[[nodiscard]] std::optional<std::string>
writeDocumentationSite(const DocumentationSiteWrite &destination,
                       const DocumentationSite &site);

} // namespace lang::driver
