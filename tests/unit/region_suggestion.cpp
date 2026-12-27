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
  std::size_t rejected = 0;
  std::vector<std::string> heads;
  // The program with everything written that was suggested.
  std::string corrected;
  std::string diagnostics;
  std::string none;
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
  std::vector<WrittenSuggestion::Edit> edits;
  for (const RegionBodyReport &body : report->bodies) {
    if (body.verdict != RegionVerdict::Rejected)
      continue;
    ++checked.rejected;
    if (!body.suggestion)
      continue;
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
};

const std::string box = "struct Box { mut int value; Box(int v) : value(v) {} "
                        "};\n";
const std::string start = "int main() { return 0; }\n";

} // namespace

GTI_UNIT_TEST(region_suggestion_is_right) {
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
  };
  int failures = 0;
  for (const Case &item : cases) {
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
    if (item.heads.empty())
      continue;
    const Checked second = check(first.corrected);
    if (!second.diagnostics.empty() || second.rejected != 0)
      fail("the corrected program is still rejected",
           first.corrected + second.diagnostics);
  }
  return failures;
}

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
        body.errors[0].message.contains("lifetime #3 must outlive");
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
