#pragma once

#include "gti/documentation.h"

#include <string>
#include <vector>

namespace lang::driver {

struct DocumentationSiteFile {
  std::string path; // relative, with '/' separators
  std::string contents;
};

struct DocumentationSiteWarning {
  std::string unit;
  std::size_t line = 0;
  std::string message;
};

struct DocumentationSite {
  std::vector<DocumentationSiteFile> files; // sorted by path; has index.html
  std::vector<DocumentationSiteWarning> warnings;
};

// Render a self-contained static site without external resources. The result
// is deterministic and works when opened directly from disk.
[[nodiscard]] DocumentationSite
renderDocumentationSite(const DocumentationIndex &index);

} // namespace lang::driver
