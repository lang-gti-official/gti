// Only exact written runtime argument literals can seed a relink.
#include "gti/runtime_text_literals.h"
#include "../temporary_directory.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

GTI_UNIT_TEST(runtime_text_literals) {
  namespace fs = std::filesystem;
  using namespace lang;
  const auto library =
      fs::path(__FILE__).parent_path().parent_path().parent_path() / "stdlib";
  const std::string program = R"GTI(
import std.source_location;
int consume(std::string_view text) { return 1; }
int direct<T>(T value) { return 2; }
int borrowed<T>(T& value) { return 2; }
consteval int immediate_generic<T>(T value) { return 2; }
int pass<T>(T& run) { return run(); }
consteval int immediate(std::string_view text) { return 3; }
constexpr int folded() { return immediate("constant"); }
int generic_owner<T>(T value) { return consume("generic"); }
constexpr int future_runtime() { return consume("constexpr_body"); }
int helper() { return consume("same"); }
struct Pattern {
  implicit consteval Pattern(std::string_view spelling) {}
};
int checked(Pattern value) { return 1; }
struct Window {
  Window() = default;
  int open<View>(std::string_view title, View view, int style = 0) mut { return 1; }
};
int open_window() {
  mut Window window{};
  return window.open("title", 1);
}
int main() {
  int first = consume("same");
  int by_value = direct("by_value");
  int by_reference = borrowed("by_reference");
  int folded_generic = immediate_generic("immediate_generic");
  int h = helper();
  int window = open_window();
  int second = pass([]() -> int { return consume("nested"); });
  int f = generic_owner(1);
  int x = immediate("compile");
  int escaped = consume("escape\n");
  if constexpr (true) { int skip = consume("compile_branch"); }
  int pattern = checked("pattern");
  auto spelling = std::expression_text!(consume("source_slice"));
  int last = consume("tail");
  return last;

}
)GTI";
  const auto checked = Frontend().analyze(
      "literal.gti", program, {library / "prelude.gti"}, {}, {library});
  if (!checked.canGenerateCode()) {
    for (const auto &d : checked.diagnostics)
      std::cerr << d.code << " " << d.message << '\n';
    return 1;
  }
  const auto sites = verifiedRuntimeTextLiterals(checked);
  std::multimap<std::string, std::size_t> found;
  for (const auto &site : sites) {
    if (site.uses.size() != 1 || !site.uses.front().value ||
        program.substr(site.quoteOffset, site.bytes.size() + 2) !=
            '"' + site.bytes + '"')
      return 1;
    found.emplace(site.bytes, site.quoteOffset);
  }
  if (found.size() != 6 || found.count("same") != 2 ||
      found.count("by_value") != 1 || found.count("nested") != 1 ||
      found.count("tail") != 1 || found.count("title") != 1) {
    std::cerr << "Unexpected certified literals:";
    for (const auto &[text, offset] : found)
      std::cerr << ' ' << text << '@' << offset;
    std::cerr << '\n';
    return 1;
  }
  for (const auto &site : sites) {
    // A later macro invocation rules out resizing even an earlier valid
    // argument.
    if (site.allowsResize != (site.bytes == "tail")) {
      std::cerr << "Unexpected resize permission for " << site.bytes << '\n';
      return 1;
    }
  }

  const std::string positions = R"GTI(
import std.source_location;
int consume(std::string_view text) { return 1; }
int main() {
  int first = consume("detector");
  int arithmetic = first + 1;
  int second = consume("column"); auto loc = std::source_location::current();
  return consume("final");
}
)GTI";
  const auto located = Frontend().analyze(
      "positions.gti", positions, {library / "prelude.gti"}, {}, {library});
  std::map<std::string, bool> movable;
  for (const auto &site : verifiedRuntimeTextLiterals(located))
    movable.emplace(site.bytes, site.allowsResize);
  if (movable != std::map<std::string, bool>{
                     {"detector", false}, {"column", false}, {"final", true}}) {
    std::cerr
        << "Resizing must preserve saved failure ranges and source columns.\n";
    for (const auto &[name, permission] : movable)
      std::cerr << name << '=' << permission << '\n';
    return 1;
  }

  // An embedded source file is also ordinary program data, including its quotes
  // and trivia.
  gti_test::TemporaryDirectory temporary;
  const auto self = temporary.root() / "self.gti";
  const std::string embedding = R"GTI(
import std.span;
int consume(std::string_view text) { return 1; }
int main() {
  auto raw = embed_bytes("self.gti");
  return consume("embedded");
}
)GTI";
  std::ofstream(self) << embedding;
  const auto embedded = Frontend().analyze(
      self, embedding, {library / "prelude.gti"}, {}, {library});
  if (!embedded.canGenerateCode() ||
      !verifiedRuntimeTextLiterals(embedded).empty()) {
    std::cerr << "An embedded source must require full recompilation.\n";
    for (const auto &d : embedded.diagnostics)
      std::cerr << d.code << " " << d.message << '\n';
    return 1;
  }
  return isPlainRuntimeText("a\nb") || isPlainRuntimeText("a\\n") ||
                 isPlainRuntimeText("a\"b") || !isPlainRuntimeText("a b")
             ? 1
             : 0;
}
