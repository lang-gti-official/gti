#pragma once

#include "gti/documentation.h"

#include <string>

namespace lang::driver {

// Renders one self-contained, searchable HTML reference document. All index
// strings are treated as untrusted presentation data.
[[nodiscard]] std::string
renderDocumentationHtml(const DocumentationIndex &index);

} // namespace lang::driver
