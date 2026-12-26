// What a mutable `for` loop may do with its elements (RFC 0021, LC-5). In such
// a loop an element of an `[[unsafe_disjoint]]` cursor borrows the range and
// not the cursor. Without the attribute, and outside loops, it borrows the
// cursor.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace {
using namespace lang;

// A line marked `// wrong` is where the function's only errors belong, when the
// cursors have the attribute.
constexpr std::string_view program = R"(import std.string;

class Box {
  mut std::string text;
public:
  Box() : text("a heap allocated text") {}
  std::string_view view() { return this.text.view(); }
  void add() mut { this.text.push_back('x'); }
};
class End {
public:
  End() {}
};
class Pair {
public:
  mut Box first;
  mut Box second;
  Pair() : first(Box()), second(Box()) {}
  void reset() mut { this.first = Box(); }
  Cursor<_> begin_mut() mut { return Cursor<_>(this); }
  End end() { return End(); }
};
ATTRIBUTE class Cursor<lifetime a> {
  mut Pair&<a> pair;
  mut int position = 0;
public:
  Cursor(mut Pair&<a> pair) : pair(pair) {}
  mut Box& operator*() mut {
    if (this.position == 0) { return this.pair.first; }
    return this.pair.second;
  }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
class Nest {
public:
  mut Pair first;
  mut Pair second;
  Nest() : first(Pair()), second(Pair()) {}
};

int kept() {
  mut Pair pair{};
  mut std::string_view last = "";
  for (mut Box& box : pair) { box.add(); last = box.view(); }
  return int(last.size());
}
int notKept() {
  mut Pair pair{};
  mut int sum = 0;
  for (mut Box& box : pair) { box.add(); sum += int(box.view().size()); }
  pair.reset();
  return sum;
}
int sameElement() {
  mut Pair pair{};
  mut std::string_view last = "";
  for (mut Box& box : pair) {
    last = box.view();
    box.add(); // wrong
  }
  return int(last.size());
}
int changedInLoop() {
  mut Pair pair{};
  for (mut Box& box : pair) {
    pair.reset(); // wrong
    box.add();
  }
  return 0;
}
int changedAfterLoop() {
  mut Pair pair{};
  mut std::string_view last = "";
  for (mut Box& box : pair) { last = box.view(); }
  pair.reset(); // wrong
  return int(last.size());
}
int pastEnd() {
  mut std::string_view last = "";
  {
    mut Pair pair{};
    for (mut Box& box : pair) { // wrong
      last = box.view();
    }
  }
  return int(last.size());
}
int twiceByHand() {
  mut Pair pair{};
  mut auto step = pair.begin_mut();
  mut Box& one = *step;
  mut Box& two = *step; // wrong
  two.add();
  one.add();
  return 0;
}
int steppedByHand() {
  mut Pair pair{};
  mut auto step = pair.begin_mut();
  mut Box& one = *step;
  ++step; // wrong
  one.add();
  return 0;
}
int onceByHand() {
  mut Pair pair{};
  mut auto step = pair.begin_mut();
  mut Box& one = *step;
  one.add();
  ++step;
  mut Box& two = *step;
  two.add();
  return 0;
}
int twoLoopsAtOnce() {
  mut Pair pair{};
  for (mut Box& outer : pair) {
    for (mut Box& inner : pair) { // wrong
      inner.add();
    }
    outer.add();
  }
  return 0;
}
int secondLoop() {
  mut Pair pair{};
  mut std::string_view last = "";
  for (mut Box& box : pair) { last = box.view(); }
  for (mut Box& box : pair) { // wrong
    box.add();
  }
  return int(last.size());
}
int nested() {
  mut Pair outer{};
  mut Pair inner{};
  mut std::string_view last = "";
  for (mut Box& box : outer) {
    box.add();
    last = box.view();
    for (mut Box& other : inner) { other.add(); }
  }
  return int(last.size());
}
int nestedAgain() {
  mut Pair outer{};
  mut Pair inner{};
  mut std::string_view deep = "";
  for (mut Box& box : outer) {
    box.add();
    for (mut Box& other : inner) { // wrong
      other.add();
      deep = other.view();
    }
  }
  return int(deep.size());
}
// The attribute can't lengthen what the cursor owns itself.
class Own {
public:
  Own() {}
  OwnCursor begin_mut() mut { return OwnCursor(); }
  End end() { return End(); }
};
ATTRIBUTE class OwnCursor {
  mut Box own;
  mut int position = 0;
public:
  OwnCursor() : own(Box()) {}
  mut Box& operator*() mut { return this.own; }
  void operator++() mut { this.position += 1; }
  bool operator!=(End end) { return this.position != 2; }
};
int keptFromCursor() {
  mut Own own{};
  mut std::string_view last = "";
  for (mut Box& box : own) {
    last = box.view(); // wrong
  }
  return int(last.size());
}
int main() { return 0; }
)";

struct Case {
  std::string_view function;
  bool acceptedWithout;
};
constexpr Case cases[] = {
    {"kept", false},
    {"notKept", true},
    {"sameElement", false},
    {"changedInLoop", false},
    {"changedAfterLoop", false},
    {"pastEnd", false},
    {"twiceByHand", false},
    {"steppedByHand", false},
    {"onceByHand", true},
    {"twoLoopsAtOnce", false},
    {"secondLoop", false},
    {"nested", false},
    {"nestedAgain", false},
    {"keptFromCursor", false},
};

// The lines marked wrong, by the function they are in.
std::map<std::string, std::set<std::size_t>> wrongLines() {
  std::map<std::string, std::set<std::size_t>> lines;
  std::string function;
  std::size_t number = 0;
  for (std::size_t at = 0; at < program.size();) {
    const std::size_t end = program.find('\n', at);
    const std::string_view line = program.substr(at, end - at);
    ++number;
    if (line.starts_with("int "))
      function = line.substr(4, line.find('(') - 4);
    if (line.ends_with("// wrong"))
      lines[function].insert(number);
    at = end + 1;
  }
  return lines;
}

int check(bool attribute) {
  std::string source(program);
  constexpr std::string_view mark = "ATTRIBUTE ";
  for (std::size_t at; (at = source.find(mark)) != std::string::npos;)
    source.replace(at, mark.size(), attribute ? "[[unsafe_disjoint]] " : "");

  RegionCheckReport report;
  FrontendOptions options;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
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
      Frontend(options).analyze(std::filesystem::current_path() / "loops.gti",
                                source, {root / "prelude.gti"}, {}, {root});

  int failures = 0;
  const auto fail = [&](std::string_view function, std::string_view why) {
    std::cerr << (attribute ? "with" : "without")
              << " the attribute: " << function << ": " << why << '\n';
    ++failures;
  };
  if (const std::string wrong = regionInternalErrors(report); !wrong.empty())
    fail("the check", wrong);
  auto wrong = wrongLines();
  for (const Case &one : cases) {
    const RegionBodyReport *body = nullptr;
    for (const RegionBodyReport &candidate : report.bodies)
      if (candidate.name == one.function)
        body = &candidate;
    if (body == nullptr) {
      fail(one.function, "was not checked");
      continue;
    }
    const auto &expected = wrong[std::string(one.function)];
    const bool accepted = attribute ? expected.empty() : one.acceptedWithout;
    std::set<std::size_t> lines;
    for (const RegionCheckError &error : body->errors)
      lines.insert(error.source ? error.source->line : 0);
    if (body->verdict !=
        (accepted ? RegionVerdict::Accepted : RegionVerdict::Rejected))
      fail(one.function, "unexpected verdict");
    else if (attribute && lines != expected)
      fail(one.function, "an error on another line");
    else
      continue;
    std::cerr << formatRegionReport({{*body}}, true);
  }
  if (report.bodies.empty())
    for (const Diagnostic &diagnostic : result.diagnostics)
      std::cerr << "  " << diagnostic.message << '\n';
  return failures;
}
} // namespace

GTI_UNIT_TEST(region_loop_elements) { return check(true) != 0; }
GTI_UNIT_TEST(region_loop_elements_without_attribute) {
  return check(false) != 0;
}
