#pragma once

#include "gti/runtime_text_sites.h"

#include <vector>

namespace lang {

struct FrontendResult;

[[nodiscard]] std::vector<RuntimeTextLiteral>
verifiedRuntimeTextLiterals(const FrontendResult &frontend);

} // namespace lang
