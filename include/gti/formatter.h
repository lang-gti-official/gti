#pragma once

#include "gti/diagnostic.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang {

enum class ReferenceAlignment {
  Left,
  Right,
  Middle,
};

enum class BraceBreakingStyle {
  Attach,
  Allman,
};

enum class RequiresClausePosition {
  // Start the clause on its own line, indented one level past the declaration.
  OwnLine,
  // Keep the clause on the declaration line.
  SingleLine,
};

enum class SpaceBeforeParensStyle {
  Never,
  ControlStatements,
  Always,
};

enum class PackConstructorInitializersStyle { BinPack, Never };
enum class BreakConstructorInitializersStyle { BeforeColon, AfterColon };
enum class BreakMethodChainsStyle {
  Preserve,
  Compact,
  OnePerLine,
  OnePerLineIncludingFirst,
};

struct FormatOptions {
  std::size_t indentWidth = 2;
  bool insertSpaces = true;
  ReferenceAlignment referenceAlignment = ReferenceAlignment::Left;
  BraceBreakingStyle breakBeforeBraces = BraceBreakingStyle::Attach;
  RequiresClausePosition requiresClausePosition =
      RequiresClausePosition::OwnLine;
  SpaceBeforeParensStyle spaceBeforeParens =
      SpaceBeforeParensStyle::ControlStatements;
  bool indentCaseLabels = false;
  std::optional<int> accessModifierOffset;
  std::size_t maxEmptyLinesToKeep = 1;
  std::size_t spacesBeforeTrailingComments = 1;
  bool spaceBeforeAssignmentOperators = true;
  bool disableFormat = false;
  PackConstructorInitializersStyle packConstructorInitializers =
      PackConstructorInitializersStyle::BinPack;
  BreakConstructorInitializersStyle breakConstructorInitializers =
      BreakConstructorInitializersStyle::BeforeColon;
  std::size_t constructorInitializerIndentWidth = 4;
  BreakMethodChainsStyle breakMethodChains = BreakMethodChainsStyle::Preserve;
  // Source selection and providers belong to the embedding tool. The
  // formatter retains ownership of GTI delimiters and source boundaries.
  std::vector<std::string> markupMacros = {};
  using EmbeddedFormat = std::function<std::optional<std::string>(
      std::string_view, const FormatOptions &, std::size_t)>;
  std::map<std::string, EmbeddedFormat> embeddedMacros = {};
};

struct FormatResult {
  // The formatted text, or the source unchanged when formatting is disabled
  // or the source is rejected.
  std::string text;
  // Why the source was returned unchanged: the lexer's own GTI-L0013
  // (invalid UTF-8), GTI-L0014 (lone carriage return) and GTI-L0015
  // (non-ASCII token text) diagnostics. Formatting has no authority to repair
  // or reinterpret rejected source. Empty when the source was formatted or
  // formatting is disabled.
  std::vector<Diagnostic> rejections;
};

class Formatter {
public:
  explicit Formatter(FormatOptions options = {});

  std::string format(std::string_view source) const;
  std::string
  format(std::string_view source,
         std::span<const std::pair<std::size_t, std::size_t>> prose) const;
  // As format(), also reporting why a source is left unformatted. The
  // rejections' spans name `sourceName`.
  FormatResult formatSource(std::string_view source,
                            std::string sourceName = {}) const;

private:
  FormatOptions options;
};

} // namespace lang
