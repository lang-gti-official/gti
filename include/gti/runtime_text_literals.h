#pragma once

#include "gti/mir.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

struct FrontendResult;

struct RuntimeTextUse {
  MirBodyAddress body;
  HirValueId value = 0;
};

// A written token whose payload reaches an ordinary runtime argument in a
// successfully checked program. Concrete use IDs are local to that lowering.
struct RuntimeTextLiteral {
  std::string source;
  std::size_t quoteOffset = 0;
  std::string bytes;
  std::vector<RuntimeTextUse> uses;
  bool allowsResize = false;
};

[[nodiscard]] bool isPlainRuntimeText(std::string_view bytes);
[[nodiscard]] std::vector<RuntimeTextLiteral>
verifiedRuntimeTextLiterals(const FrontendResult &frontend);

} // namespace lang
