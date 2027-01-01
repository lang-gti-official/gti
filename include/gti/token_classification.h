#pragma once

#include "gti/token.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace lang {

// The presentation class that the token stream alone establishes. Names need
// semantic analysis, so ordinary identifiers have no lexical class.
enum class LexicalTokenClass : std::uint8_t {
  Keyword,
  // `true`, `false`, `nullptr` and `this`.
  BuiltinValue,
  Type,
  String,
  Number,
  Operator,
  Directive,
  Attribute,
  // The predefined `target` object.
  Target,
};

// One entry per token, in linear time.
[[nodiscard]] std::vector<std::optional<LexicalTokenClass>>
classifyTokens(const std::vector<Token> &tokens);

// Half-open byte ranges of the comments in `source`, in order. A line comment
// ends before its line feed. String and character literals hide delimiters.
[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>>
commentRanges(std::string_view source);

} // namespace lang
