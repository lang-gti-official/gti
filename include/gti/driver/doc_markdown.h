#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang::driver {

// Renders documentation text as HTML. All input is untrusted: raw HTML is
// escaped, and only http, https, mailto and same-page links are emitted.
// Every function takes time linear in its input, resolver calls aside.

enum class DocLinkKind : std::uint8_t {
  Any,
  Type,
  Function,
  // A field, enumerator or global variable.
  Field,
  Macro,
  Namespace,
  Module,
  Concept,
};

struct DocLinkRequest {
  // A `::` path without disambiguator, call parentheses, generic arguments or
  // backticks. It may start with `Self::` or `::`. A dotted name (`std.json`)
  // always has kind Module.
  std::string_view path;
  DocLinkKind kind = DocLinkKind::Any;
};

struct DocLinkTarget {
  // Trusted: escaped for its attribute, but not checked against a scheme list.
  std::string href;
  std::string title;
};

struct DocLinkResult {
  enum class Status : std::uint8_t { Resolved, Unresolved, Ambiguous };
  Status status = Status::Unresolved;
  DocLinkTarget target;
  // Suggested spellings for an ambiguous path.
  std::vector<std::string> candidates;
};

// Looks a path up from the scope of the documented declaration. Without a
// resolver, declaration links stay text and are not reported.
using DocLinkResolver = std::function<DocLinkResult(const DocLinkRequest &)>;

struct DocLinkProblem {
  // As written, without surrounding backticks.
  std::string path;
  // One-based line within the documentation text.
  std::size_t line = 1;
  DocLinkResult::Status status = DocLinkResult::Status::Unresolved;
  std::vector<std::string> candidates;
};

struct DocHeading {
  // The HTML level, after headingOffset.
  unsigned level = 1;
  // Includes idPrefix.
  std::string id;
  // Plain text; not escaped.
  std::string text;
};

// Maps the relative destination of a link, such as `src/api.gti#L4`, to a page.
// An empty result leaves the link as text.
using DocFileResolver = std::function<std::string(std::string_view)>;

struct DocMarkdownOptions {
  DocLinkResolver resolve;
  // Set for a document written as a file, such as a README: a plain relative
  // destination then names a file, never a declaration, and an unknown
  // same-page destination stays text.
  DocFileResolver resolveFile;
  unsigned headingOffset = 1;
  // Keeps heading ids apart from other ids on the page. Same-page links to a
  // heading of this text receive the prefix too.
  std::string idPrefix;
};

struct DocMarkdownResult {
  std::string html;
  std::vector<DocHeading> headings;
  std::vector<DocLinkProblem> problems;
};

// Renders CommonMark with tables, task lists and strikethrough. Code blocks
// without a language are GTI, as rustdoc's are Rust. Images become links.
[[nodiscard]] DocMarkdownResult
renderDocMarkdown(std::string_view markdown, const DocMarkdownOptions &options);

// The first paragraph (or, without one, the first heading) as inline HTML
// without links, for use in item lists that are themselves links.
[[nodiscard]] std::string docSummaryHtml(std::string_view markdown,
                                         const DocMarkdownOptions &options);

// The same paragraph as one line of plain, unescaped text of at most maxBytes
// bytes, cut at a character boundary.
[[nodiscard]] std::string docSummaryText(std::string_view markdown,
                                         std::size_t maxBytes);

struct CodeLink {
  std::size_t offset = 0;
  std::size_t length = 0;
  // Trusted, like DocLinkTarget::href.
  std::string href;
};

// Escapes GTI code and wraps its tokens in <span class="tok-...">:
//   tok-keyword  tok-type    tok-literal (true, false, nullptr, this)
//   tok-string   tok-number  tok-comment  tok-doc (`///` comments)
//   tok-macro (directives)   tok-attribute
//   tok-bidi (a bidirectional control, shown as [U+202E])
// Removing the tags and unescaping gives back the source, apart from tok-bidi.
// Malformed code is never an error. Overlapping or out-of-range links are
// ignored.
[[nodiscard]] std::string highlightGti(std::string_view source,
                                       std::span<const CodeLink> links = {});

// The same, one element per line without its line ending. No tag spans two
// lines. `prose` lists byte ranges of literal macro text, such as
// SourceUnit::proceduralText, that must not be read as GTI tokens.
[[nodiscard]] std::vector<std::string> highlightGtiLines(
    std::string_view source, std::span<const CodeLink> links = {},
    std::span<const std::pair<std::size_t, std::size_t>> prose = {});

// For element content and quoted attribute values.
[[nodiscard]] std::string escapeHtml(std::string_view value);

// Makes serialized JSON safe inside a <script> element. The value is
// unchanged for a JSON parser.
[[nodiscard]] std::string escapeScriptJson(std::string_view json);

} // namespace lang::driver
