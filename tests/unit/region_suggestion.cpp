// The lifetimes that the check of RFC 0021 suggests where a signature lacks a
// relation: they are written as shown, and the program then passes the check.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lang;

namespace {

struct Checked {
  bool checked = false;
  std::size_t rejected = 0;
  std::vector<std::string> heads;
  // The lifetimes that a body still writes, with their lines.
  std::string uses;
  // The program with everything written that was suggested.
  std::string corrected;
  std::string diagnostics;
  std::string none;
  // The function that the caller's error comes from.
  std::string callee;
  std::string message;
};

Checked check(const std::string &source) {
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  // The checks that this one replaces refuse some correct signatures.
  const auto replaced = [](const Diagnostic &found) {
    return found.code == "GTI-S2017" || found.code == "GTI-S2045" ||
           found.code == "GTI-S2085" || found.code == "GTI-S2127" ||
           (found.code == "GTI-S2022" &&
            found.message.contains("consuming method"));
  };
  options.overlook = replaced;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const FrontendResult result =
      Frontend(options).analyze(std::filesystem::current_path() / "main.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  Checked checked{.corrected = source};
  for (const Diagnostic &diagnostic : result.diagnostics)
    if (!replaced(diagnostic))
      checked.diagnostics += diagnostic.message + '\n';
  if (!report) {
    checked.diagnostics += "no program was checked\n";
    return checked;
  }
  checked.checked = true;
  std::vector<WrittenSuggestion::Edit> edits;
  for (const RegionBodyReport &body : report->bodies) {
    if (body.verdict != RegionVerdict::Rejected)
      continue;
    if (checked.rejected++ == 0 && !body.errors.empty())
      checked.message = body.errors.front().message;
    if (!body.suggestion)
      continue;
    for (const std::string &callee : body.suggestion->callees)
      checked.callee += (checked.callee.empty() ? "" : " ") + callee;
    if (!body.suggestion->none.empty()) {
      checked.none = body.suggestion->none;
      continue;
    }
    const auto written = writeSuggestion(*body.suggestion, result.sources);
    if (!written) {
      checked.diagnostics += "a suggestion cannot be written\n";
      continue;
    }
    for (const WrittenSuggestion::Head &head : written->heads)
      checked.heads.push_back(head.text);
    for (const WrittenSuggestion::Use &use : written->uses)
      checked.uses += use.name + ':' + std::to_string(use.line) + ' ';
    edits.insert(edits.end(), written->edits.begin(), written->edits.end());
  }
  std::ranges::sort(edits, std::ranges::greater{},
                    &WrittenSuggestion::Edit::start);
  for (const WrittenSuggestion::Edit &edit : edits)
    checked.corrected.replace(edit.start, edit.end - edit.start,
                              edit.replacement);
  return checked;
}

struct Case {
  std::string_view what;
  std::string source;
  std::vector<std::string> heads;
  // Why nothing can be suggested.
  std::string none = {};
  std::string callee = {};
  // What the first error says.
  std::string message = {};
  // What the body still writes. Then the program can still be rejected.
  std::string uses = {};
  // Where the compiler can still stop after the check of the corrected
  // program. Under the native check it goes on.
  std::string stops = {};
  // Another error stays, so the corrected program is rejected once more.
  bool more = false;
};

const std::string box = "struct Box { mut int value; Box(int v) : value(v) {} "
                        "};\n";
const std::string start = "int main() { return 0; }\n";

// Every fourth case, so that no test comes near its time limit.
int judgeSuggestions(std::size_t group) {
  const std::vector<Case> cases = {
      {"a method that promises more than its receiver gives",
       box +
           "class Cursor<lifetime o> {\n  mut Box&<o> box;\npublic:\n"
           "  Cursor(mut Box&<o> b) : box(b) {}\n"
           "  int&<o> value() { return this.box.value; }\n};\n" +
           "int use(mut Box& b) { Cursor c{b}; return c.value(); }\n" + start,
       {"int&<this> value()"}},
      {"a class that holds a borrow without saying so",
       "class View {\n  int& value;\npublic:\n"
       "  View(int& value) : value(value) {}\n};\n"
       "class Outer {\n  mut View view;\npublic:\n"
       "  Outer(int& value) : view(View(value)) {}\n"
       "  mut View& get() mut { return this.view; }\n};\n"
       "int main() { int x = 1; mut Outer outer{x};\n"
       "  mut View& view = outer.get(); return 0; }\n",
       {"mut View<a>&<this> get() mut", "class View<lifetime a>",
        "int&<a> value", "View(int&<a> value)", "class Outer<lifetime a>",
        "mut View<a> view", "Outer(int&<a> value)"}},
      {"an operator that returns its argument",
       "class Same {\npublic:\n  Same() {}\n"
       "  std::string_view operator()(std::string_view s) { return s; }\n"
       "};\nint main() { Same same{}; return int(same(\"a\").size()); }\n",
       {"std::string_view<a> operator()<lifetime a>(std::string_view<a> s)"}},
      {"a method on the line of its class",
       "class Same { public: Same() {} std::string_view pick(std::string_view "
       "s) { return s; } };\n"
       "int main() { Same same{}; return int(same.pick(\"a\").size()); }\n",
       {"std::string_view<a> pick<lifetime a>(std::string_view<a> s)"}},
      {"a method that returns its own text or an argument",
       "import std.string;\nclass Own {\n  std::string text;\npublic:\n"
       "  Own() : text(std::string(\"own\")) {}\n"
       "  std::string_view get(std::string_view q, bool own) {\n"
       "    if (own) { return this.text.view(); }\n    return q;\n  }\n};\n" +
           start,
       {"std::string_view<this> get(std::string_view<this> q, bool own)"}},
      {"a method that returns what its class names or an argument",
       "class View<lifetime v> {\n  int&<v> at;\npublic:\n"
       "  View(int&<v> at) : at(at) {}\n};\n"
       "class Link<lifetime n> {\n  int&<n> at;\npublic:\n"
       "  Link(int&<n> at) : at(at) {}\n"
       "  View get(int& q, bool own) {\n"
       "    if (own) { return View(this.at); }\n    return View(q);\n  }\n"
       "};\n" +
           start,
       {"View<n> get(int&<n> q, bool own)"}},
      {"a function that returns the shorter of two lifetimes it knows",
       box +
           "class Cursor<lifetime o> {\n  mut Box&<o> box;\npublic:\n"
           "  Cursor(mut Box&<o> b) : box(b) {}\n"
           "  mut int&<this> slot() mut { return this.box.value; }\n};\n"
           "mut int&<o> place<lifetime o>(mut Cursor<o>& c) { return "
           "c.slot(); }\n" +
           start,
       {"mut int&<a> place<lifetime o, lifetime a>(mut Cursor<o>&<a> c)"}},
      {"a reference to an object with a lifetime of its own",
       box +
           "class Item<lifetime a> {\n  mut Box&<a> box;\npublic:\n"
           "  Item(mut Box&<a> b) : box(b) {}\n};\n"
           "class Cursor<lifetime a> {\n  mut Item<a> item;\npublic:\n"
           "  Cursor(mut Box&<a> b) : item(Item(b)) {}\n"
           "  mut Item<a>&<this> operator*() mut { return this.item; }\n"
           "  mut Item& operator->() mut { return *this; }\n};\n" +
           start,
       {"mut Item<a>&<this> operator->() mut"}},
      {"a factory whose result holds one argument's borrow in another's",
       "struct Slot { mut std::string_view label = \"none\"; "
       "Slot() = default; };\n"
       "struct Surface { mut Slot* slot = nullptr;\n"
       "  mut std::string_view label = \"none\"; Surface() = default; };\n"
       "Surface make(mut Slot& slot, std::string_view text) {\n"
       "  mut Surface surface{}; surface.slot = &slot; surface.label = text;\n"
       "  return surface;\n}\n"
       "int main() { mut Slot slot{};\n"
       "  return int(make(slot, \"a\").label.size()); }\n",
       {"Surface<a> make<lifetime a>(mut Slot<a>& slot, std::string_view "
        "text)",
        "struct Slot<lifetime a>", "mut std::string_view<a> label",
        "struct Surface<lifetime a>", "mut Slot<a>* slot"}},
      {"an argument that is also stored in another, unwritten so far",
       "struct Slot { mut std::string_view label = \"none\"; "
       "Slot() = default; };\n"
       "struct Surface { mut Slot* slot = nullptr; Surface() = default; };\n"
       "Surface make(mut Slot& slot, std::string_view text) {\n"
       "  mut Surface surface{}; surface.slot = &slot; slot.label = text;\n"
       "  return surface;\n}\n"
       "int main() { mut Slot slot{}; Surface surface = make(slot, \"a\");\n"
       "  return int(slot.label.size()); }\n",
       {"Surface<a> make<lifetime a>(mut Slot<a>& slot, std::string_view<a> "
        "text)",
        "struct Slot<lifetime a>", "mut std::string_view<a> label",
        "struct Surface<lifetime a>", "mut Slot<a>* slot"}},
      {"an override, whose base decides",
       "class Picker<T> {\npublic:\n  Picker() {}\n"
       "  virtual T pick(T a) { return a; }\n};\n"
       "class Literal : public Picker<std::string_view> {\npublic:\n"
       "  Literal() : Picker<std::string_view>() {}\n"
       "  std::string_view pick(std::string_view a) override { return \"b\"; "
       "}\n};\nint main() { Literal literal{};\n"
       "  Picker<std::string_view>& base = literal;\n"
       "  return int(base.pick(\"a\").size()); }\n",
       {},
       "the base class decides what an override can promise"},
      {"a result whose class has two lifetimes, from one argument",
       "class Ref<lifetime a> { int&<a> n; public: Ref(int&<a> n) : n(n) {} "
       "};\n"
       "[[unsafe_disjoint]] class Step<lifetime lease, lifetime owner> {\n"
       "  mut Ref<lease>&<owner> from;\npublic:\n"
       "  Step(mut Ref<lease>&<owner> from) : from(from) {}\n};\n"
       "Step pass(Step x) { return std::move(x); }\n" +
           start,
       {"Step<a, b> pass<lifetime a, lifetime b>(Step<a, b> x)"},
       {},
       {},
       "the signature does not say which lifetime of its parameters the "
       "result has"},
      {"a caller of a method whose result is a literal",
       "class Fixed {\npublic:\n  Fixed() {}\n"
       "  std::string_view name() { return \"fixed\"; }\n};\n"
       "int main() { std::string_view name = Fixed().name();\n"
       "  return int(name.size()); }\n",
       {"std::string_view<static> name()"},
       {},
       "Fixed::name"},
      {"a caller that keeps what an ended object held",
       "class Label {\n  std::string_view text;\npublic:\n"
       "  Label(std::string_view text) : text(text) {}\n"
       "  std::string_view read() { return this.text; }\n};\n"
       "int main() { std::string_view kept = Label(\"a\").read();\n"
       "  return int(kept.size()); }\n",
       {"std::string_view<a> read()", "class Label<lifetime a>",
        "std::string_view<a> text", "Label(std::string_view<a> text)"},
       {},
       "Label::read"},
      {"a struct without a constructor, made from one of two arguments",
       "class Text {\n  mut int size = 1;\npublic:\n  Text() {}\n"
       "  std::string_view<this> view() { return \"a\"; }\n"
       "  void clear() mut { this.size = 0; }\n};\n"
       "struct Frame { int size; int& count; };\n"
       "Frame get(std::string_view name, int& x) {\n"
       "  Frame frame{.size = int(name.size()), .count = x};\n"
       "  return frame;\n}\n"
       "int main() { mut Text text{}; int x = 1;\n"
       "  Frame frame = get(text.view(), x); text.clear();\n"
       "  return frame.count - 1; }\n",
       {"Frame<a> get<lifetime a>(std::string_view name, int&<a> x)",
        "struct Frame<lifetime a>", "int&<a> count"},
       {},
       "get"},
      {"a caller of a method that promises less on purpose",
       "class Text {\n  mut int size = 1;\npublic:\n  Text() {}\n"
       "  std::string_view<this> view() { return \"a\"; }\n"
       "  void clear() mut { this.size = 0; }\n};\n"
       "int main() { mut Text text{}; std::string_view view = text.view();\n"
       "  text.clear(); return int(view.size()); }\n",
       {}},
      {"a caller that is wrong whatever the callee's signature says",
       "class Part<lifetime v> {\n  int&<v> value;\npublic:\n"
       "  Part(int&<v> value) : value(value) {}\n"
       "  int read() { return this.value; }\n};\n"
       "class Cursor<lifetime v> {\n  mut Part<v> part;\npublic:\n"
       "  Cursor(int&<v> value) : part(Part<v>(value)) {}\n"
       "  Part& get() { return this.part; }\n"
       "  void step(int&<v> next) mut { this.part = Part<v>(next); }\n};\n"
       "int main() { int x = 1; mut Cursor<_> cursor{x};\n"
       "  auto& part = cursor.get(); cursor.step(x); return part.read(); }\n",
       {}},
      {"a caller of a method that stores the result of another",
       "mut std::string_view kept = \"\";\n"
       "void keep(std::string_view text) { kept = text; }\n"
       "class Fixed {\npublic:\n  Fixed() {}\n"
       "  std::string_view name() { return \"fixed\"; }\n"
       "  void pass() { keep(this.name()); }\n};\n"
       "int main() { Fixed().pass(); return 0; }\n",
       {"std::string_view<static> name()"},
       {},
       "Fixed::name"},
      {"a disjoint cursor with an unrelated missing result lifetime",
       R"(
mut std::string_view kept = "";
void keep(std::string_view text) { kept = text; }
class Fixed {
public:
  Fixed() {}
  std::string_view name() { return "fixed"; }
};
struct Box { mut int number = 0; Box() = default; };
struct Pair { mut Box first{}; mut Box second{}; Pair() = default; };
struct End { End() = default; };
[[unsafe_disjoint]] class Cursor<lifetime a> {
  mut Pair&<a> pair;
  mut int position = 0;
public:
  Cursor(mut Pair&<a> pair) : pair(pair) {}
  mut Box&<a> operator*() mut {
    keep(Fixed().name());
    if (this.position == 0) { return this.pair.first; }
    return this.pair.second;
  }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
int main() { return 0; }
)",
       {"std::string_view<static> name()"},
       {},
       "Fixed::name"},
      {"a caller of a method whose result is in an enum",
       "enum Word { text(std::string_view value), none };\n"
       "class Line {\n  Word word;\npublic:\n"
       "  Line(std::string_view text) : word(Word::text(text)) {}\n"
       "  Word copy() { return this.word; }\n};\n"
       "int main() { Word word = Line(\"a\").copy();\n"
       "  switch (word) { case Word::text(v): return int(v.size());\n"
       "  case Word::none: return 0; } }\n",
       {},
       "an alias, a macro or a type's form hides where they belong",
       "Line::copy"},
      {"a caller through two methods, of which the first is right",
       "class Fixed {\npublic:\n  Fixed() {}\n"
       "  Fixed& self() { return this; }\n"
       "  std::string_view name() { return \"fixed\"; }\n};\n"
       "int main() { std::string_view name = Fixed().self().name();\n"
       "  return int(name.size()); }\n",
       {"std::string_view<static> name()"},
       {},
       "Fixed::name"},
      {"methods that rely on what the callee's result was",
       "import std.string;\nimport std.vector;\nimport std.utility;\n"
       "mut int64_t dropped = 0;\n"
       "struct Entry {\n  mut std::string_view text = \"literal\";\n"
       "  Entry() = default;\n  ~Entry() { dropped = dropped + 1; }\n};\n"
       "class Holder {\npublic:\n"
       "  mut std::vector<Entry> data{};\n"
       "  Holder() = default;\n"
       "  std::vector<Entry> replace(std::vector<Entry> next) mut {\n"
       "    auto previous = std::move(this.data);\n"
       "    this.data = std::move(next); return std::move(previous); }\n"
       "  void exchange(mut Holder& other) mut {\n"
       "    auto previous = std::move(this.data);\n"
       "    this.data = other.replace(std::move(previous)); }\n};\n"
       "int main() { std::string owner{\"text\"}; mut Holder keep{};\n"
       "  { mut Holder scratch{}; scratch.data.push_back(Entry());\n"
       "    scratch.data[0u64].text = owner.view();\n"
       "    keep.exchange(scratch); }\n"
       "  return int(keep.data[0u64].text.size()) - 4; }\n",
       {"struct Entry<lifetime a>", "mut std::string_view<a> text",
        "class Holder<lifetime a>", "mut std::vector<Entry<a>> data",
        "std::vector<Entry<a>> replace(std::vector<Entry<a>> next) mut",
        "void exchange(mut Holder<a>& other) mut"},
       {},
       "Holder::replace",
       {},
       {},
       "owner-dependent return is missing its escaping loan"}, // #1446
      {"a method that relies on the old result of a wrong one",
       "import std.string;\nclass Slot {\n"
       "  mut std::string_view label;\npublic:\n"
       "  Slot(std::string_view l) : label(l) {}\n"
       "  std::string_view pick(std::string_view other) mut {\n"
       "    if (other.size() == 0u64) { return this.label; }\n"
       "    return other;\n  }\n"
       "  void keep(mut Slot& other) mut { this.label = other.pick(\"\"); }\n"
       "  int size() { return int(this.label.size()); }\n};\n"
       "int main() { std::string owner{\"text\"}; mut Slot kept{\"\"};\n"
       "  { mut Slot scratch{owner.view()}; kept.keep(scratch); }\n"
       "  return kept.size() - 4; }\n",
       {"class Slot<lifetime a>", "mut std::string_view<a> label",
        "Slot(std::string_view<a> l)",
        "std::string_view<a> pick(std::string_view<a> other) mut",
        "void keep(mut Slot<a>& other) mut"}},
      {"a caller of a function that passes on the result of a wrong one",
       "import std.string;\nclass Token {\npublic:\n"
       "  std::string_view text;\n"
       "  Token(std::string_view text) : text(text) {}\n"
       "  std::string_view& ref() { return this.text; }\n"
       "  std::string_view& alias() { return this.ref(); }\n};\n"
       "int main() { mut std::string_view kept = \"\";\n"
       "  { Token token = Token(\"a\"); kept = token.ref();\n"
       "    std::println(kept); kept = token.alias(); }\n"
       "  return int(kept.size()) - 1; }\n",
       {}},
      {"one of two errors at the same operation",
       "import std.string;\nclass Token {\npublic:\n"
       "  std::string_view text;\n"
       "  Token(std::string_view text) : text(text) {}\n"
       "  std::string_view& ref() { return this.text; }\n};\n"
       "int main() { mut std::string_view kept = \"\";\n"
       "  { std::string owner{\"a\"}; Token token = Token(owner.view());\n"
       "    kept = token.ref(); }\n"
       "  return int(kept.size()) - 1; }\n",
       {"class Token<lifetime a>", "std::string_view<a> text",
        "Token(std::string_view<a> text)", "std::string_view<a>&<this> ref()"},
       {},
       "Token::ref",
       {},
       {},
       {},
       true},
      {"a true and a wrong borrow of an object that ends",
       "import std.string;\nclass Token {\n  std::string own{\"own\"};\n"
       "  std::string_view text;\npublic:\n"
       "  Token(std::string_view text) : text(text) {}\n"
       "  std::string_view ref() { return this.text; }\n"
       "  std::string_view mine() { return this.own.view(); }\n};\n"
       "int main() { mut std::string_view kept = \"\";\n"
       "  mut std::string_view other = \"\";\n"
       "  { Token token = Token(\"a\"); kept = token.ref();\n"
       "    other = token.mine(); }\n"
       "  return int(kept.size() - other.size()); }\n",
       {"class Token<lifetime a>", "std::string_view<a> text",
        "Token(std::string_view<a> text)", "std::string_view<a> ref()"},
       {},
       "Token::ref",
       {},
       {},
       {},
       true},
      {"a caller whose error a better signature does not take away",
       "import std.vector;\n"
       "class Point { public: int y; Point(int y) : y(y) {} };\n"
       "class Holder { public: Point& p; Holder(Point& p) : p(p) {} };\n"
       "Point& get(Holder& s) { return s.p; }\n"
       "void put(mut Holder& h, Holder src) { h = Holder(get(src)); }\n"
       "int main() { mut std::vector<Point> owners{};\n"
       "  owners.push_back(Point(0)); Point other{1}; mut Holder v{other};\n"
       "  put(v, Holder(owners[0u64])); owners.push_back(Point(7));\n"
       "  return v.p.y; }\n",
       {"class Holder<lifetime a>", "public: Point&<a> p",
        "Holder(Point&<a> p)", "Point&<a> get<lifetime a>(Holder<a>& s)"},
       {},
       "get",
       {},
       {},
       {},
       true},
      {"two wrong signatures of which one is enough",
       "import std.string;\nclass Fixed {\npublic:\n  Fixed() {}\n"
       "  std::string_view name() { return \"a\"; }\n};\n"
       "std::string_view other(std::string_view x) { return \"b\"; }\n"
       "int main() { mut std::string_view kept = \"\";\n"
       "  { Fixed fixed{}; kept = other(fixed.name()); }\n"
       "  return int(kept.size()) - 1; }\n",
       {"std::string_view<static> other(std::string_view x)"},
       {},
       "other"},
      {"a caller of a function that has no body here",
       "import std.string;\n"
       "extern \"C\" { c_string relay(c_string input); }\n"
       "int main() { mut std::string owner{\"some text\"};\n"
       "  auto result = relay(owner.c_string()); owner.clear();\n"
       "  return result == nullptr ? 1 : 0; }\n",
       {}},
      {"a caller that two signatures together make wrong",
       "class Token {\npublic:\n  std::string_view text;\n"
       "  Token(std::string_view text) : text(text) {}\n"
       "  std::string_view& ref() { return this.text; }\n"
       "  std::string_view& alias() { return this.text; }\n};\n"
       "int main() { mut std::string_view kept = \"\";\n"
       "  mut std::string_view other = \"\";\n"
       "  { Token token = Token(\"a\"); kept = token.ref();\n"
       "    other = token.alias(); }\n"
       "  return int(kept.size() - other.size()); }\n",
       {"class Token<lifetime a>", "std::string_view<a> text",
        "Token(std::string_view<a> text)", "std::string_view<a>&<this> ref()",
        "std::string_view<a>&<this> alias()"},
       {},
       "Token::ref Token::alias"},
      {"a method that keeps a borrow of its argument itself",
       "import std.string;\n"
       "class Holder {\n  mut std::string own{\"own\"};\n"
       "  mut std::string_view seen = \"\";\npublic:\n  Holder() {}\n"
       "  std::string_view swap(std::string_view next) mut {\n"
       "    std::string_view old = this.seen; this.seen = next; return old; }\n"
       "  void look(Holder& other) mut { this.seen = other.own.view(); }\n};\n"
       "int main() { std::string owner{\"text\"};\n"
       "  mut std::string_view old = \"\";\n"
       "  { mut Holder scratch{};\n"
       "    std::string_view none = scratch.swap(owner.view());\n"
       "    old = scratch.swap(\"\"); }\n"
       "  return int(old.size()) - 4; }\n",
       {"class Holder<lifetime a>", "mut std::string_view<a> seen",
        "std::string_view<a> swap(std::string_view<a> next) mut",
        "void look(Holder&<a> other) mut"},
       {},
       "Holder::swap"},
      {"a signature with comments on several lines",
       "import std.string;\n"
       "std::string_view<a> /* the {text; */ pick\n"
       "    // the lifetime <b>\n"
       "    <lifetime a>(std::string& s, // first; it's not \"used\n"
       "                 std::string_view<a> t, char c = '{', /* ) */\n"
       "                 int n = 1) { return s.view(); }\n" +
           start,
       {"std::string_view<b> pick <lifetime a, lifetime b>(std::string&<b> s, "
        "std::string_view<a> t, char c = '{', int n = 1)"}},
      // The body holds the result to `a` as well, so no signature helps alone.
      {"a body that writes the lifetime of its result",
       "struct View<lifetime a> { int&<a> n; View(int&<a> n) : n(n) {} };\n"
       "View<a> pick<lifetime a, lifetime b>(int&<a> x, int&<b> y) {\n"
       "  // View<a> here is no use\n"
       "  return View<a>(y);\n}\n" +
           start,
       {},
       "it needs one lifetime where two are written"},
      {"a body that writes the lifetime for something else",
       "struct View<lifetime a> { int&<a> n; View(int&<a> n) : n(n) {} };\n"
       "View<a> pick<lifetime a, lifetime b>(int&<a> x, int&<b> y) {\n"
       "  View<a> other{x}; return View<_>(y);\n}\n" +
           start,
       {"View<b> pick<lifetime a, lifetime b>(int&<a> x, int&<b> y)"},
       {},
       {},
       {},
       "a:3 "},
  };
  int failures = 0;
  for (std::size_t each = group; each < cases.size(); each += 4) {
    const Case &item = cases[each];
    const Checked first = check(item.source);
    const auto fail = [&](std::string_view why, const std::string &text) {
      std::cerr << item.what << ": " << why << '\n' << text;
      ++failures;
    };
    if (!first.diagnostics.empty() || first.rejected == 0) {
      fail("the program should compile and be rejected", first.diagnostics);
      continue;
    }
    auto wanted = item.heads, found = first.heads;
    std::ranges::sort(wanted);
    std::ranges::sort(found);
    if (wanted != found) {
      std::string text;
      for (const std::string &head : first.heads)
        text += "  " + head + '\n';
      fail("other lifetimes are suggested", text);
      continue;
    }
    if (first.none != item.none)
      fail("another reason is given", first.none + '\n');
    if (!item.message.empty() && first.message != item.message)
      fail("the error says something else", first.message + '\n');
    if (first.callee != item.callee)
      fail("another function is named", first.callee + '\n');
    if (first.uses != item.uses)
      fail("the body writes something else", first.uses + '\n');
    if (item.heads.empty() || !item.uses.empty())
      continue;
    const Checked second = check(first.corrected);
    if ((item.stops.empty() ? !second.diagnostics.empty()
                            : (!second.diagnostics.empty() &&
                               !second.diagnostics.contains(item.stops)) ||
                                  !second.checked) ||
        (second.rejected != 0) != item.more)
      fail(item.more ? "nothing is left" : "the corrected program is rejected",
           first.corrected + second.diagnostics);
  }
  return failures;
}

} // namespace

GTI_UNIT_TEST(region_suggestion_is_right_1) { return judgeSuggestions(0); }
GTI_UNIT_TEST(region_suggestion_is_right_2) { return judgeSuggestions(1); }
GTI_UNIT_TEST(region_suggestion_is_right_3) { return judgeSuggestions(2); }
GTI_UNIT_TEST(region_suggestion_is_right_4) { return judgeSuggestions(3); }

// No signature can make the consumed object last for what is returned. With a
// destructor that uses the borrow, no lifetime is missing at all. Today's
// check refuses these programs and leaves no complete MIR, so only what the
// new check says about them counts here.
GTI_UNIT_TEST(region_suggestion_for_a_consumed_object) {
  const std::string owns = box + "class Holder {\n  Box box;\npublic:\n"
                                 "  Holder(int v) : box(Box(v)) {}\n"
                                 "  int& take() && { return this.box.value; }\n"
                                 "};\n"
                                 "int main() { return Holder(3).take(); }\n";
  const std::string destructor =
      box +
      "class Holder<lifetime o> {\n  mut Box&<o> box;\npublic:\n"
      "  Holder(mut Box&<o> b) : box(b) {}\n"
      "  ~Holder() { this.box.value = 0; }\n"
      "  int&<o> take() && { return this.box.value; }\n};\n"
      "int&<a> use<lifetime a>(mut Box&<a> b) { return Holder(b).take(); }\n" +
      start;
  int failures = 0;
  const std::pair<std::string, std::string> cases[] = {
      {owns, "the method consumes the object that its result borrows"},
      {destructor, ""}};
  for (const auto &[source, reason] : cases) {
    const Checked checked = check(source);
    if (checked.rejected != 0 && checked.heads.empty() &&
        checked.none == reason)
      continue;
    std::cerr << source << checked.rejected << " rejected, reason: '"
              << checked.none << "'\n"
              << checked.diagnostics;
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}

// An unjudged callee can explain the first store. Its relation must not be
// offered as a repair for the independent error that survives in the caller.
GTI_UNIT_TEST(region_suggestion_uncertain_relation) {
  const std::string source = R"(
class View<lifetime a> { public: int&<a> value; View(int&<a> v) : value(v) {} };
class Slot<lifetime a> { public: mut View<a> value; Slot(View<a> v) : value(v) {} };
void unsure<B>(B from) { int seen = 1; }
void two<lifetime a>(mut Slot<a>& to, View<_> first, View<_> second) {
  unsure(first);
  to.value = first;
  to.value = second;
}
void independent<lifetime a>(mut Slot<a>& to, View<_> first, View<_> second) {
  unsure(first);
  to.value = second;
}
void onlyUncertain<lifetime a>(mut Slot<a>& to, View<_> first) {
  unsure(first);
  to.value = first;
}
int main() { return 0; }
)";
  RegionCheckReport report;
  FrontendOptions options;
  options.overlook = [](const Diagnostic &d) { return d.code == "GTI-S2127"; };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    MirProgram partial = mir;
    auto &missing =
        const_cast<std::vector<MirBodyAddress> &>(partial.incompleteBodies());
    for (const HirFunctionInstance &f : hir.functionInstances())
      if (f.source && f.source->name().lexeme == "unsure")
        missing.push_back({MirBodyKind::Function, f.id});
    report = checkRegions(hir, partial, schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result =
      Frontend(options).analyze(std::filesystem::current_path() / "main.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  bool missing = false, filtered = false, independent = false,
       uncertain = false;
  for (const auto &body : report.bodies) {
    const bool second =
        body.verdict == RegionVerdict::Rejected && body.errors.size() == 1 &&
        body.errors[0].message.contains(
            "a lifetime in the type of parameter 3 must outlive");
    if (body.name == "unsure")
      missing =
          body.verdict == RegionVerdict::Unsupported &&
          body.unsupported.contains("a body that was not lowered completely");
    if (body.name == "two")
      filtered = second && body.suggestion &&
                 body.suggestion->declarations.empty() &&
                 body.suggestion->none.contains("uncovered callee");
    if (body.name == "independent" && second && body.suggestion) {
      const auto edit = writeSuggestion(*body.suggestion, result.sources);
      independent =
          edit && edit->heads.size() == 1 &&
          edit->heads[0].text.contains("View<_> first, View<a> second");
    }
    if (body.name == "onlyUncertain")
      uncertain =
          body.verdict == RegionVerdict::Unsupported && !body.suggestion;
  }
  if (missing && filtered && independent && uncertain &&
      regionInternalErrors(report).empty())
    return 0;
  std::cerr << formatRegionReport(report, true) << "missing " << missing
            << ", filtered " << filtered << ", independent " << independent
            << ", uncertain " << uncertain << '\n';
  return 1;
}
