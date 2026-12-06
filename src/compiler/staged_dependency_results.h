#pragma once
#include "gti/procedural_syntax.h"

namespace lang {

// The imported computation produces syntax, never a caller-owned expression
// or a semantic fact. Restoring it requires parsing the tokens and rebinding
// the producer's hygiene domains in the current caller.
struct StagedExpansion {
  SyntaxCapture syntax;
  std::uint32_t caller = 0, definition = 0;
  std::vector<std::uint32_t> fresh;
  SyntaxBudget storage;
  std::size_t steps = 0;
  TokenSourceName source;
  std::size_t start = 0;
  int line = 0;
};

std::string encodeStagedExpansion(const StagedExpansion &result);
std::optional<StagedExpansion> decodeStagedExpansion(std::string_view bytes);

} // namespace lang
