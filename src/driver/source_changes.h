#pragma once

#include "gti/failure_metadata.h"
#include "gti/token.h"

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lang::driver::detail {

// A function definition as a file spells it.
struct SourceFunction {
  std::string name;
  // Where its name is. This names it within the file.
  std::size_t position = 0;
  // Its declaration, and its body with a constructor's initializers.
  std::size_t start = 0, body = 0, end = 0;
  // Its namespaces and class, and its declaration.
  std::string signature;
  // A constructor's initializers, and whether its block is empty. The checks of
  // whatever constructs the object read them.
  std::string initializers;
  // The names in them that can be a function's: not the field a value goes to,
  // nor the constructor's own parameter.
  std::set<std::string, std::less<>> initializerUses;
  std::size_t block = 0;
  // Its uses do not spell its name.
  bool unnamed = false;
  bool method = false;
  bool constructor = false;
  bool destructor = false;
  bool dispatched = false;
  // Callers compile or evaluate it themselves.
  bool generic = false;
  bool constant = false;
  bool macro = false;
  bool foreign = false;
};

struct SourceText {
  std::vector<Token> tokens;
  // Source-input braces selected by the loader's resolved macro prefix.
  std::vector<std::size_t> proceduralSourceGroups;
  // Tokens before this offset name the module, never a function.
  std::size_t moduleEnd = 0;
  // In order.
  std::vector<SourceFunction> functions;

  [[nodiscard]] const SourceFunction *find(std::size_t position) const;
};

// Nothing if the file has errors.
[[nodiscard]] std::optional<SourceText>
readSource(const std::string &text, const std::string &path,
           std::span<const std::size_t> proceduralSourceGroups = {});

struct SourceChange {
  // Functions that both have, by position.
  std::map<std::size_t, std::size_t> kept;
  // Those whose bodies differ, by new position.
  std::vector<std::size_t> edited;
  std::vector<SourceFunction> added, removed;
  // What some constructor's users read of it differs.
  bool initializers = false;
  // Where the rest of the old text is now. The source is not named.
  std::vector<MovedSource> moved;
};

// Nothing if they differ outside function definitions.
[[nodiscard]] std::optional<SourceChange>
compareSources(const SourceText &before, std::string_view beforeText,
               const SourceText &after, std::string_view afterText);

} // namespace lang::driver::detail
