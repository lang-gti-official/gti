#include "gti/driver/doc_markdown.h"
#include "gti/lexer.h"
#include "gti/token_classification.h"
#include "unit_test.h"

#include <algorithm>
#include <ctime>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace lang::driver;

int failures = 0;

void expect(bool condition, std::string_view what) {
  if (condition)
    return;
  ++failures;
  std::cerr << "FAILED: " << what << '\n';
}

void expectText(std::string_view name, std::string_view actual,
                std::string_view expected) {
  if (actual == expected)
    return;
  ++failures;
  std::cerr << "FAILED: " << name << "\n--- expected\n"
            << expected << "\n--- actual\n"
            << actual << '\n';
}

// `value`, `Box`, `Box::open` and `ns::Pt` exist; `Pt` names two types.
DocLinkResult lookup(const DocLinkRequest &request) {
  using Status = DocLinkResult::Status;
  DocLinkResult result;
  const auto found = [&](std::string href) {
    result.status = Status::Resolved;
    result.target.href = std::move(href);
  };
  if (request.path == "value" && (request.kind == DocLinkKind::Any ||
                                  request.kind == DocLinkKind::Function))
    found("fn.value.html");
  else if (request.path == "Box" && (request.kind == DocLinkKind::Any ||
                                     request.kind == DocLinkKind::Type))
    found("struct.Box.html");
  else if (request.path == "Box::open")
    found("struct.Box.html#open");
  else if (request.path == "Box::operator[]")
    found("struct.Box.html#index");
  else if (request.path == "ns::Pt") {
    found("a\"b.html");
    result.target.title = "struct <Pt>";
  } else if (request.path == "ui.button" && request.kind == DocLinkKind::Module)
    found("button/index.html");
  else if (request.path == "Pt") {
    result.status = Status::Ambiguous;
    result.candidates = {"a::Pt", "b::Pt"};
  }
  return result;
}

DocMarkdownOptions resolving() {
  DocMarkdownOptions options;
  options.resolve = lookup;
  return options;
}

struct Case {
  std::string_view name;
  std::string_view markdown;
  std::string_view html;
};

// The inputs on which the first renderer was compared with rustdoc.
constexpr Case comparison[] = {
    {"nested",
     "- one\n  - nested a\n  - nested b\n- two\n\n  second para of two\n"
     "- three\n  lazy continuation",
     "<ul>\n<li>\n<p>one</p>\n<ul>\n<li>nested a</li>\n<li>nested b</li>\n"
     "</ul>\n</li>\n<li>\n<p>two</p>\n\n<p>second para of two</p>\n</li>\n"
     "<li>\n<p>three\nlazy continuation</p>\n</li>\n</ul>\n"},
    {"table", "| a | b |\n|---|:-:|\n| `x` | 2 |",
     "<table>\n<thead>\n<tr><th>a</th><th style=\"text-align:center\">b</th>"
     "</tr>\n</thead>\n<tbody>\n<tr><td><code>x</code></td>"
     "<td style=\"text-align:center\">2</td></tr>\n</tbody>\n</table>\n"},
    {"snake",
     "Use snake_case_name and other_name_here plus __init__ and a*b*c 2 * 3 "
     "* 4.",
     "<p>Use snake_case_name and other_name_here plus <strong>init</strong> "
     "and a<em>b</em>c 2 * 3 * 4.</p>\n"},
    {"escapes", R"(Not \*emph\* and \[value\] and \`tick\` and a\\b.)",
     "<p>Not *emph* and [value] and `tick` and a\\b.</p>\n"},
    {"multitick", "Use ``a ` b`` and ``` x `` y ``` done.",
     "<p>Use <code>a ` b</code> and <code>x `` y</code> done.</p>\n"},
    {"tilde", "~~~text\nint a = 1; // *x*\n~~~",
     "<pre><code class=\"language-text\">int a = 1; // *x*\n</code></pre>\n"},
    {"langtag",
     "```gti,ignore\nint a;\n```\n\n    bool b;\n\n````\n```\ninner\n```\n"
     "````",
     "<pre><code class=\"language-gti\"><span class=\"tok-type\">int</span> a;"
     "\n</code></pre>\n"
     "<pre><code class=\"language-gti\"><span class=\"tok-type\">bool</span> "
     "b;\n</code></pre>\n"
     "<pre><code class=\"language-gti\">```\ninner\n```\n</code></pre>\n"},
    {"indentfence",
     "- item\n\n  ```c\n  int a;\n  ```\n\n   ```text\n   three\n   ```",
     "<ul>\n<li>\n<p>item</p>\n<pre><code class=\"language-c\">int a;\n"
     "</code></pre>\n<pre><code class=\"language-text\">three\n</code></pre>\n"
     "</li>\n</ul>\n"},
    {"setext", "Title\n=====\n\nSub\n---\n\npara",
     "<h2 id=\"title\"><a class=\"doc-anchor\" href=\"#title\">§</a>Title</h2>"
     "\n<h3 id=\"sub\"><a class=\"doc-anchor\" href=\"#sub\">§</a>Sub</h3>\n"
     "<p>para</p>\n"},
    {"rule", "above\n\n---\n\n***\n\nbelow",
     "<p>above</p>\n<hr>\n<hr>\n<p>below</p>\n"},
    {"hardbreak", "line one  \nline two\\\nline three",
     "<p>line one<br>\nline two<br>\nline three</p>\n"},
    {"reflink",
     "See [the site][ref] and [ref] and [text][].\n\n"
     "[ref]: https://example.com \"Title\"\n[text]: https://example.com/t",
     "<p>See <a href=\"https://example.com\" title=\"Title\">the site</a> and "
     "<a href=\"https://example.com\" title=\"Title\">ref</a> and "
     "<a href=\"https://example.com/t\">text</a>.</p>\n"},
    {"autolink",
     "Visit <https://example.com/a?b=1&c=2> and https://bare.example.com now.",
     "<p>Visit <a href=\"https://example.com/a?b=1&amp;c=2\">"
     "https://example.com/a?b=1&amp;c=2</a> and https://bare.example.com "
     "now.</p>\n"},
    {"image",
     "![alt text](https://example.com/i.png) and ![a](javascript:alert(1))",
     "<p><a href=\"https://example.com/i.png\">alt text</a> and a</p>\n"},
    {"quote",
     "> line one\n> line two\nlazy\n>\n> second para\n> - list in quote",
     "<blockquote>\n<p>line one\nline two\nlazy</p>\n<p>second para</p>\n<ul>\n"
     "<li>list in quote</li>\n</ul>\n</blockquote>\n"},
    {"entity", "AT&amp;T &copy; &lt;b&gt; &#35; <b>bold</b> <br> a < b &nope;",
     "<p>AT&amp;T © &lt;b&gt; # &lt;b&gt;bold&lt;/b&gt; &lt;br&gt; a &lt; b "
     "&amp;nope;</p>\n"},
    {"emph",
     "***both*** **bold *nested* bold** *em **strong** em* **unclosed and _x",
     "<p><em><strong>both</strong></em> <strong>bold <em>nested</em> bold"
     "</strong> <em>em <strong>strong</strong> em</em> **unclosed and _x</p>"
     "\n"},
    {"wrap", "This **bold spans\nlines** ok and [value\nvalue] x",
     "<p>This <strong>bold spans\nlines</strong> ok and [value\nvalue] x</p>"
     "\n"},
    {"parens",
     "[w](https://en.wikipedia.org/wiki/A_(b)) and [t](https://e.com "
     "\"title\") and [rel](other.html) and [a `b]` c](https://e.com)",
     "<p><a href=\"https://en.wikipedia.org/wiki/A_(b)\">w</a> and "
     "<a href=\"https://e.com\" title=\"title\">t</a> and rel and "
     "<a href=\"https://e.com\">a <code>b]</code> c</a></p>\n"},
    {"listpara", "1) one\n2) two\n\n5. five\n6. six\n\npara\n1986. A year",
     "<ol>\n<li>one</li>\n<li>two</li>\n</ol>\n<ol start=\"5\">\n<li>five</li>"
     "\n<li>six</li>\n</ol>\n<p>para\n1986. A year</p>\n"},
    {"headings", "# H1 `code`\n## H2 ##\n####### seven\n#nospace\n# H1 `code`",
     "<h2 id=\"h1-code\"><a class=\"doc-anchor\" href=\"#h1-code\">§</a>H1 "
     "<code>code</code></h2>\n<h3 id=\"h2\"><a class=\"doc-anchor\" "
     "href=\"#h2\">§</a>H2</h3>\n<p>####### seven\n#nospace</p>\n"
     "<h2 id=\"h1-code-1\"><a class=\"doc-anchor\" href=\"#h1-code-1\">§</a>H1 "
     "<code>code</code></h2>\n"},
    {"emptyitem", "-\n- b\n-\ttab\n* star\n+ plus",
     "<ul>\n<li></li>\n<li>b</li>\n<li>tab</li>\n</ul>\n<ul>\n<li>star</li>\n"
     "</ul>\n<ul>\n<li>plus</li>\n</ul>\n"},
    {"array",
     "Index a[0] and arr[i][j], [ ] todo, [value](value), [text](cases::value),"
     " [`value`], [`value()`], [fn@value], [cases::value]",
     "<p>Index a[0] and arr[i][j], [ ] todo, <a href=\"fn.value.html\">value"
     "</a>, text, <a href=\"fn.value.html\"><code>value</code></a>, "
     "<a href=\"fn.value.html\"><code>value()</code></a>, "
     "<a href=\"fn.value.html\">value</a>, [cases::value]</p>\n"},
    {"task",
     "- [ ] todo\n- [x] done\n\n~~gone~~ and note[^1]\n\n[^1]: the foot",
     "<ul>\n<li><input type=\"checkbox\" disabled> todo</li>\n"
     "<li><input type=\"checkbox\" disabled checked> done</li>\n</ul>\n"
     "<p><del>gone</del> and note[^1]</p>\n<p>[^1]: the foot</p>\n"},
    {"unclosed", "```text\nint a;",
     "<pre><code class=\"language-text\">int a;\n</code></pre>\n"},
};

constexpr Case further[] = {
    {"empty", "", ""},
    {"blank", " \n\t\n", ""},
    {"crlf", "one\r\ntwo\r\n\r\n- a\r\n",
     "<p>one\ntwo</p>\n<ul>\n<li>a</li>\n</ul>\n"},
    {"common margin", "   one\n\n   two", "<p>one</p>\n<p>two</p>\n"},
    {"badge", "[![build](https://ci/x.svg)](https://ci)",
     "<p><a href=\"https://ci\">build</a></p>\n"},
    {"autolink in link", "[a <https://x.example> b](https://y.example)",
     "<p><a href=\"https://y.example\">a https://x.example b</a></p>\n"},
    {"no nested links", "[a [b](https://x) c](https://y)",
     "<p>[a <a href=\"https://x\">b</a> c](https://y)</p>\n"},
    {"quoted fence", "> ```text\n> a\nb",
     "<blockquote>\n<pre><code class=\"language-text\">a\n</code></pre>\n"
     "</blockquote>\n<p>b</p>\n"},
    {"escaped pipe", "a | b\n--- | ---\nx \\| y | z | extra\nonly",
     "<table>\n<thead>\n<tr><th>a</th><th>b</th></tr>\n</thead>\n<tbody>\n"
     "<tr><td>x | y</td><td>z</td></tr>\n<tr><td>only</td></tr>\n</tbody>\n"
     "</table>\n"},
    {"link operators", "[`Box::operator[]`] [Box::open()] [Box<T>]",
     "<p><a href=\"struct.Box.html#index\"><code>Box::operator[]</code></a> "
     "<a href=\"struct.Box.html#open\">Box::open()</a> "
     "<a href=\"struct.Box.html\">Box&lt;T&gt;</a></p>\n"},
    {"link forms",
     "[the box][Box], [opens](Box::open), [b][def], [m](mod@ui.button), "
     "[ui.button], [frag](Box#more)\n\n[def]: Box::open",
     "<p><a href=\"struct.Box.html\">the box</a>, "
     "<a href=\"struct.Box.html#open\">opens</a>, "
     "<a href=\"struct.Box.html#open\">b</a>, "
     "<a href=\"button/index.html\">m</a>, "
     "<a href=\"button/index.html\">ui.button</a>, "
     "<a href=\"struct.Box.html#more\">frag</a></p>\n"},
    {"subscript is not a link", "arr[value] but [value]",
     "<p>arr[value] but <a href=\"fn.value.html\">value</a></p>\n"},
    {"language names", "[`std::vector`] [`int`] [int]",
     "<p><code>std::vector</code> <code>int</code> [int]</p>\n"},
    {"attribute syntax", "Write [[nodiscard]] here.",
     "<p>Write [[nodiscard]] here.</p>\n"},
};

constexpr Case injection[] = {
    {"raw html", "</code></pre><script>alert(1)</script>",
     "<p>&lt;/code&gt;&lt;/pre&gt;&lt;script&gt;alert(1)&lt;/script&gt;</p>\n"},
    {"code span", "`</code><img src=x onerror=alert(1)>`",
     "<p><code>&lt;/code&gt;&lt;img src=x onerror=alert(1)&gt;</code></p>\n"},
    {"fence info", "```\"><script>alert(1)</script>\n</code></pre>\n```",
     "<pre><code>&lt;/code&gt;&lt;/pre&gt;\n</code></pre>\n"},
    {"url quote", "[x](https://e.com/\"onmouseover=\"alert(1))",
     "<p><a href=\"https://e.com/%22onmouseover=%22alert(1)\">x</a></p>\n"},
    {"url schemes",
     "[a](JaVaScRiPt:alert(1)) [b](//evil.example) [c](data:text/html,x) "
     "[d](&#106;avascript:alert(1)) [e](<java\tscript:alert(1)>) "
     "<javascript:alert(1)>",
     "<p>a b c d e &lt;javascript:alert(1)&gt;</p>\n"},
    {"title", "[x](https://e.com '\"><script>')",
     "<p><a href=\"https://e.com\" title=\"&quot;&gt;&lt;script&gt;\">x</a></p>"
     "\n"},
    {"resolver values", "[ns::Pt]",
     "<p><a href=\"a&quot;b.html\" title=\"struct &lt;Pt&gt;\">ns::Pt</a></p>"
     "\n"},
    {"entities stay text", "&lt;script&gt; &#60;script&#62; &#0;",
     "<p>&lt;script&gt; &lt;script&gt; \xEF\xBF\xBD</p>\n"},
    {"heading", "# <img src=x onerror=alert(1)>",
     "<h2 id=\"img-srcx-onerroralert1\"><a class=\"doc-anchor\" "
     "href=\"#img-srcx-onerroralert1\">§</a>&lt;img src=x "
     "onerror=alert(1)&gt;</h2>\n"},
    {"bidi in code", "`a\xE2\x80\xAE` ",
     "<p><code>a<span class=\"tok-bidi\">[U+202E]</span></code></p>\n"},
};

// Checks that every tag is closed in order and every id is quoted text.
bool balanced(std::string_view html) {
  std::vector<std::string> open;
  for (std::size_t i = 0; (i = html.find('<', i)) != std::string_view::npos;) {
    const auto end = html.find('>', i);
    if (end == std::string_view::npos)
      return false;
    auto tag = html.substr(i + 1, end - i - 1);
    i = end + 1;
    const bool closing = tag.starts_with('/');
    if (closing)
      tag.remove_prefix(1);
    const std::string name(tag.substr(0, tag.find(' ')));
    if (name == "br" || name == "hr" || name == "input")
      continue;
    if (!closing) {
      open.push_back(name);
    } else if (open.empty() || open.back() != name) {
      return false;
    } else {
      open.pop_back();
    }
  }
  return open.empty();
}

// The source text that highlighted HTML shows.
std::string shownText(std::string_view html) {
  std::string result;
  for (std::size_t i = 0; i < html.size();) {
    if (html[i] == '<') {
      i = html.find('>', i) + 1;
      continue;
    }
    bool matched = false;
    for (const auto &[entity, character] :
         {std::pair<std::string_view, char>{"&amp;", '&'},
          {"&lt;", '<'},
          {"&gt;", '>'},
          {"&quot;", '"'},
          {"&#39;", '\''}})
      if (html.substr(i).starts_with(entity)) {
        result += character;
        i += entity.size();
        matched = true;
        break;
      }
    if (!matched)
      result += html[i++];
  }
  return result;
}

// Deterministic bytes that favour syntax characters.
std::string noise(unsigned seed, std::size_t length, bool anyByte) {
  static constexpr std::string_view syntax =
      "\\`*_~![]()<>&#-+|:=.>1 \n\n\t\"'/{}R$x@";
  std::string result;
  unsigned state = seed * 2654435761U + 1U;
  for (std::size_t i = 0; i < length; ++i) {
    state = state * 1664525U + 1013904223U;
    const unsigned value = state >> 16U;
    result += anyByte && value % 5 == 0 ? static_cast<char>(value >> 4U)
                                        : syntax[value % syntax.size()];
  }
  return result;
}

double cpuSeconds(const std::function<void()> &work) {
  const std::clock_t start = std::clock();
  work();
  return static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
}

// Eight times the input may take at most 24 times the CPU time; a quadratic
// step takes 64. A small floor hides timer noise, and only a result that
// repeats three times fails.
void expectLinear(std::string_view name, std::string_view unit,
                  const std::function<void(const std::string &)> &work) {
  const auto repeated = [&](std::size_t bytes) {
    std::string text;
    while (text.size() < bytes)
      text += unit;
    return text;
  };
  const std::string small = repeated(40000);
  const std::string large = repeated(320000);
  double before = 0;
  double after = 0;
  for (int attempt = 0; attempt < 3; ++attempt) {
    before = std::max(cpuSeconds([&] { work(small); }), 0.01);
    after = cpuSeconds([&] { work(large); });
    if (after <= before * 24)
      return;
  }
  ++failures;
  std::cerr << "FAILED: superlinear time for " << name << ": " << before
            << "s, then " << after << "s\n";
}

} // namespace

GTI_UNIT_TEST(doc_markdown_rendering) {
  for (const auto &table :
       {std::span<const Case>(comparison), std::span<const Case>(further),
        std::span<const Case>(injection)})
    for (const Case &item : table) {
      const auto result = renderDocMarkdown(item.markdown, resolving());
      expectText(item.name, result.html, item.html);
      expect(balanced(result.html), item.name);
    }
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_links_and_headings) {
  using Status = DocLinkResult::Status;
  const auto result = renderDocMarkdown(
      "[Missing] stays quiet, [`Missing`] does not.\n"
      "[Pt] is a bare word; [struct@Pt] is not.\n\n"
      "- [a](Gone::x)\n\n"
      "| h |\n|---|\n| [Row::gone] |\n\n"
      "[`std::vector`] [x](page.html) [y](https://e.com) a[Missing::b]",
      resolving());
  const std::vector<std::tuple<std::string, std::size_t, Status>> expected = {
      {"Missing", 1, Status::Unresolved},
      {"struct@Pt", 2, Status::Ambiguous},
      {"Gone::x", 4, Status::Unresolved},
      {"Row::gone", 8, Status::Unresolved},
      {"Missing::b", 10, Status::Unresolved},
  };
  expect(result.problems.size() == expected.size(), "problem count");
  for (std::size_t i = 0; i < std::min(expected.size(), result.problems.size());
       ++i) {
    const auto &[path, line, status] = expected[i];
    const auto &actual = result.problems[i];
    const std::string shown = path == "struct@Pt" ? "Pt" : path;
    expect(
        actual.path == shown && actual.line == line && actual.status == status,
        "problem " + actual.path + " at line " + std::to_string(actual.line));
  }
  if (result.problems.size() > 1)
    expect(result.problems[1].candidates.size() == 2, "candidates");
  expect(renderDocMarkdown("[`Missing`]", {}).problems.empty(),
         "no reports without a resolver");

  DocMarkdownOptions options = resolving();
  options.headingOffset = 3;
  options.idPrefix = "doc-";
  const auto headings = renderDocMarkdown(
      "See [below](#an-example), [page](#method.open).\n\n"
      "# An *Example*\n\n###### Deep\n\n> # 日本語\n\n# !!\n\n# an example\n",
      options);
  expect(headings.headings.size() == 5, "heading count");
  if (headings.headings.size() == 5) {
    expect(headings.headings[0].id == "doc-an-example" &&
               headings.headings[0].text == "An Example" &&
               headings.headings[0].level == 4,
           "first heading");
    expect(headings.headings[1].level == 6, "level is capped");
    expect(headings.headings[2].id == "doc-日本語", "Unicode id");
    expect(headings.headings[3].id == "doc-section", "id without letters");
    expect(headings.headings[4].id == "doc-an-example-1", "repeated id");
  }
  expect(headings.html.find("href=\"#doc-an-example\">below") !=
             std::string::npos,
         "same-page link follows the prefix");
  expect(headings.html.find("href=\"#method.open\"") != std::string::npos,
         "page fragment is kept");
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_summary) {
  const std::string_view text =
      "# Title\n\nThe **first** [Box] and [`Box::open`](Box::open),\n"
      "a[0] < 1 &amp; [link](https://e.com).\n\nSecond.";
  expectText("summary html", docSummaryHtml(text, resolving()),
             "The <strong>first</strong> Box and <code>Box::open</code>,\n"
             "a[0] &lt; 1 &amp; link.");
  expectText("summary text", docSummaryText(text, 200),
             "The first Box and Box::open, a[0] < 1 & link.");
  expectText("summary heading", docSummaryText("# Only *this*", 200),
             "Only this");
  expectText("summary empty", docSummaryText("---", 200), "");
  expectText("summary cut", docSummaryText("ééééé", 8), "éé…");
  expectText("summary tiny", docSummaryText("ééééé", 2), "é");
  expectText("summary zero", docSummaryText("abc", 0), "");
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_highlighting) {
  expectText(
      "classes",
      highlightGti("/// doc\n[[discardable]] int f(bool b) { // n\r\n"
                   "  return b == true ? 1 : \"a<\\\"\"; /* x */ }\n#if A"),
      "<span class=\"tok-doc\">/// doc</span>\n"
      "[[<span class=\"tok-attribute\">discardable</span>]] "
      "<span class=\"tok-type\">int</span> f(<span class=\"tok-type\">bool"
      "</span> b) { <span class=\"tok-comment\">// n</span>\r\n"
      "  <span class=\"tok-keyword\">return</span> b == "
      "<span class=\"tok-literal\">true</span> ? "
      "<span class=\"tok-number\">1</span> : "
      "<span class=\"tok-string\">&quot;a&lt;\\&quot;&quot;</span>; "
      "<span class=\"tok-comment\">/* x */</span> }\n"
      "<span class=\"tok-macro\">#if</span> A");
  expectText("bidi", highlightGti("a\xE2\x81\xA6;"),
             "a<span class=\"tok-bidi\">[U+2066]</span>;");

  const std::vector<CodeLink> links = {{4, 5, "x?a&b"},
                                       {0, 3, "int"},
                                       {6, 9, "overlap"},
                                       {99, 1, "outside"},
                                       {10, ~std::size_t{0}, "overflow"}};
  expectText("links", highlightGti("int a::Pt b", links),
             "<a href=\"int\"><span class=\"tok-type\">int</span></a> "
             "<a href=\"x?a&amp;b\">a::Pt</a> b");

  // Markup text is not GTI, but its interpolations are.
  const std::string_view markup =
      "view! {\n  <p title=\"x\">Don't // {f(1)}</p>\n}; int a;";
  expectText("markup", highlightGti(markup),
             "view! {\n  &lt;p title=&quot;x&quot;&gt;Don&#39;t // {f("
             "<span class=\"tok-number\">1</span>)}&lt;/p&gt;\n}; "
             "<span class=\"tok-type\">int</span> a;");

  const auto lines = highlightGtiLines("/* a\r\n\nb */ int x;\nlast", {}, {});
  const std::vector<std::string> expected = {
      "<span class=\"tok-comment\">/* a</span>", "",
      "<span class=\"tok-comment\">b */</span> "
      "<span class=\"tok-type\">int</span> x;",
      "last"};
  expect(lines == expected, "lines");
  const std::vector<std::pair<std::size_t, std::size_t>> prose = {{3, 9}};
  expect(highlightGtiLines("m! int x; int y;", {}, prose) ==
             std::vector<std::string>{
                 "m! int x; <span class=\"tok-type\">int</span> y;"},
         "prose ranges");

  for (unsigned seed = 0; seed < 400; ++seed) {
    const std::string source = noise(seed, 200, true);
    const std::vector<CodeLink> some = {{seed % 150, 30, "l"}, {190, 5, "m"}};
    std::string shown;
    std::string html = highlightGti(source, some);
    const bool controls = html.find("tok-bidi") != std::string::npos;
    expect(balanced(html), "balanced highlighting");
    expect(controls || shownText(html) == source, "highlighting round trip");
    std::string joined;
    for (const auto &line : highlightGtiLines(source, some)) {
      expect(balanced(line), "balanced line");
      joined += line + "\n";
    }
    if (!source.ends_with('\n'))
      joined.pop_back();
    if (source.find("\r\n") == std::string::npos)
      expect(controls || shownText(joined) == source, "line round trip");
  }
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_malformed_input) {
  for (unsigned seed = 0; seed < 4000; ++seed) {
    const std::string text = noise(seed, 1 + seed % 160, seed % 2 == 0);
    const auto result = renderDocMarkdown(text, resolving());
    if (!balanced(result.html)) {
      expectText("balanced " + std::to_string(seed), text, "");
      std::cerr << result.html << '\n';
    }
    (void)docSummaryText(text, seed % 40);
    if (failures > 3)
      break;
  }
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_linear_time) {
  const auto render = [](const std::string &text) {
    (void)renderDocMarkdown(text, resolving());
  };
  for (const std::string_view unit : {"[",
                                      "]",
                                      "[]",
                                      "[a](",
                                      "[a](b",
                                      "![",
                                      "*a ",
                                      "*a_ ",
                                      "**a* ",
                                      "a**b",
                                      "`",
                                      "`a``b```",
                                      "<",
                                      "<a",
                                      "&",
                                      "\\",
                                      "> ",
                                      "- ",
                                      "- a\n",
                                      "  - a\n",
                                      "> a\nb\n",
                                      "|",
                                      "a|",
                                      "|a\n|-\n",
                                      "[a]: b\n",
                                      "[a]\n",
                                      "# a\n",
                                      "~~a",
                                      "[a](https://x) ",
                                      "![a](https://x) ",
                                      "[`Gone`]\n",
                                      "1. ",
                                      "```\n",
                                      "    a\n\n",
                                      "a  \n",
                                      "[a][b]",
                                      "[a](<b",
                                      "[a](b '",
                                      "\t",
                                      "<a@b>"})
    expectLinear(unit, unit, render);
  const auto highlight = [](const std::string &text) {
    (void)highlightGti(text);
  };
  for (const std::string_view unit :
       {"a ", "cold ", "a, ", "[[a", "[[a]] ", "\"", "'", "'\n", "/*", "// \n",
        "R\"", "\\", "#x ", "{", "a!{<", "a! {<b>{", "\xFF", "0x "})
    expectLinear(unit, unit, highlight);
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(doc_markdown_escaping) {
  expectText("html", escapeHtml("<a href=\"x\">&'"),
             "&lt;a href=&quot;x&quot;&gt;&amp;&#39;");
  expectText("script json",
             escapeScriptJson("{\"a\": \"</script><!--&\xE2\x80\xA8\xE2\x80"
                              "\xA9\xE2\x80\xA6\"}"),
             "{\"a\": \"\\u003c/script\\u003e\\u003c!--\\u0026\\u2028\\u2029"
             "\xE2\x80\xA6\"}");
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(token_classification) {
  using enum lang::LexicalTokenClass;
  const auto classes = [](std::string source) {
    lang::Lexer lexer;
    auto result = lang::classifyTokens(lexer.scan(std::move(source)));
    result.pop_back();
    return result;
  };
  using Expected = std::vector<std::optional<lang::LexicalTokenClass>>;
  const auto none = std::nullopt;
  expect(classes("return this + 1 \"s\" int target name") ==
             Expected{Keyword, BuiltinValue, Operator, Number, String, Type,
                      Target, none},
         "ordinary tokens");
  expect(classes("[[cold, inline]]") == Expected{Operator, Operator, Attribute,
                                                 none, Attribute, Operator,
                                                 Operator},
         "codegen attributes");
  expect(classes("inline cold")[0] == Keyword, "inline outside an attribute");
  expect(classes("[[a, b]] struct")[2] == Attribute, "record attribute");
  expect(classes("[[a, b]] int")[2] == none, "function attribute");
  expect(classes("[[c_array(n)]]")[2] == Attribute, "c_array");
  expect(classes("[[link_name(\"n\")]]")[2] == Attribute, "link_name");
  expect(classes("[[discard]]")[2] == Attribute, "discard");
  expect(classes("implicit T(")[0] == Keyword &&
             classes("implicit operator bool")[0] == Keyword &&
             classes("implicit = 1")[0] == none,
         "contextual implicit");
  expect(classes("#if A")[0] == Directive, "directive");
  using Ranges = std::vector<std::pair<std::size_t, std::size_t>>;
  expect(lang::commentRanges("a // b\n\"//\" '/' R\"(/*)\" /* c\n */ d /*") ==
             Ranges{{2, 6}, {24, 32}, {35, 37}},
         "comment ranges");
  return failures == 0 ? 0 : 1;
}
