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
  // What the checks of whatever constructs the object read of a constructor:
  // which of its arguments each field keeps, and whether its block is empty.
  // An initializer that computes with numbers alone keeps none, and one that
  // makes a number only reads some.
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
  // The function whose body a position is in, or whose name is there.
  [[nodiscard]] const SourceFunction *around(std::size_t position) const;
};

// Nothing if the file has errors.
[[nodiscard]] std::optional<SourceText>
readSource(const std::string &text, const std::string &path,
           std::span<const std::size_t> proceduralSourceGroups = {});

// Counted from one. The end is that of the line's last byte.
[[nodiscard]] int lineAt(std::string_view text, std::size_t position);
[[nodiscard]] std::optional<std::size_t> endOfLine(std::string_view text,
                                                   std::size_t line);

struct SourceChange {
  // Functions that both have, by position.
  std::map<std::size_t, std::size_t> kept;
  // Those whose bodies differ, by new position.
  std::vector<std::size_t> edited;
  // Those with the same code and other space or comments in it, by old
  // position.
  std::set<std::size_t> respaced;
  std::vector<SourceFunction> added, removed;
  // The constructors whose users read something else of them, by new position.
  std::vector<std::size_t> initializers;
  // Where the rest of the old text is now. The source is not named.
  std::vector<MovedSource> moved;
};

// Nothing if they differ outside function definitions.
[[nodiscard]] std::optional<SourceChange>
compareSources(const SourceText &before, std::string_view beforeText,
               const SourceText &after, std::string_view afterText);

} // namespace lang::driver::detail
