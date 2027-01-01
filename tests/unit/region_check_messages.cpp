// What an error names and where it points, as the compiler shows it.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace lang;

namespace {

// Each error on a line, with its notes and hints on the lines after it.
std::string messages(const std::string &source) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  SourceManager sources;
  sources.set("main.gti", source);
  std::string shown;
  const auto at = [&](const SourceSpan &place) {
    return std::to_string(place.line) + " '" +
           (place.source.ends_with("main.gti")
                ? source.substr(place.start, place.end - place.start)
                : place.source) +
           "': ";
  };
  FrontendOptions options;
  // The compiler can refuse them without this checker too.
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
           error.code == "GTI-S2045";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    auto report = checkRegions(hir, mir, schemes);
    settleRegionBodies(hir, mir, schemes, report);
    for (const Diagnostic &one :
         regionCheckDiagnostics(report, hir, mir, sources, "main.gti", false)) {
      shown += at(one.primary) + one.code + ' ' + one.message + '\n';
      for (const auto &note : one.related)
        shown += "  " + at(note.span) + note.message + '\n';
      for (const std::string &hint : one.hints)
        shown += "  " + hint + '\n';
    }
  };
  const auto analyzed = Frontend(options).analyze(
      "main.gti", source, {library / "prelude.gti"}, {}, {library});
  for (const Diagnostic &error : analyzed.diagnostics)
    std::cerr << error.primary.line << ": " << error.message << '\n';
  return shown;
}

bool shows(const std::string &source, const std::string &expected) {
  const std::string shown = messages(source);
  if (shown == expected)
    return true;
  std::cerr << shown;
  return false;
}

} // namespace

// The last use of a borrow is not the end of it if a destructor needs it too.
GTI_UNIT_TEST(region_check_names_the_destructor_that_waits) {
  return shows(R"(import std.string;
mut uint64_t seen = 0;
class Guard<lifetime a> {
public:
  std::string&<a> text;
  Guard(std::string&<a> text) : text(text) {}
  ~Guard() { seen = seen + this.text.size(); }
  uint64_t size() { return this.text.size(); }
};
int main() {
  mut std::string owner{"text that is long enough for the heap"};
  Guard<_> guard{owner};
  owner.clear();
  return int(guard.size());
}
)",
               "13 'owner': GTI-S2017 Mutable method cannot use move-only "
               "storage while a reference borrowed from it may still be live.\n"
               "  12 'owner': Retained borrow originates here. This borrows "
               "'owner'.\n"
               "  14 'return int(guard.size());': The borrowed value is used "
               "later here.\n"
               "  The destructor of 'guard' can still use the borrow. End the "
               "scope of 'guard' before using 'owner' again.\n")
             ? 0
             : 1;
}

// Two stores at one place are told apart by the parameters that they store.
GTI_UNIT_TEST(region_check_names_what_is_stored) {
  return shows(R"(import std.vector;
struct Two<lifetime a, lifetime b> {
  int&<a> left;
  int&<b> right;
  Two(int&<a> left, int&<b> right) : left(left), right(right) {}
};
void swapped<lifetime a, lifetime b>(mut std::vector<Two<a, b>>& out,
                                     int&<a> x, int&<b> y) {
  mut std::vector<Two<_, _>> row{};
  row.push_back(Two<_, _>(y, x));
  out.push_back(row[0u64]);
}
int main() { return 0; }
)",
               "11 'out.push_back(row[0u64])': GTI-S2127 This stores 'y' in "
               "'out', but the function's lifetimes do not say that 'y' lives "
               "as long as what 'out' holds.\n"
               "  10 'y': The lifetime requirement originates here.\n"
               "  Give 'y' the lifetime that 'out' holds, or require "
               "'outlives' between their lifetimes.\n"
               "11 'out.push_back(row[0u64])': GTI-S2127 This stores 'x' in "
               "'out', but the function's lifetimes do not say that 'x' lives "
               "as long as what 'out' holds.\n"
               "  10 'x': The lifetime requirement originates here.\n"
               "  Give 'x' the lifetime that 'out' holds, or require "
               "'outlives' between their lifetimes.\n")
             ? 0
             : 1;
}

// A borrow that leaves the function shows where the value lives too, also when
// only a part of the variable is borrowed.
GTI_UNIT_TEST(region_check_names_the_owner_that_ends) {
  return shows(R"(class Pair {
public:
  int& outside;
  mut int own = 0;
  Pair(int& source) : outside(source) {}
};
int& part(Pair pair) { return pair.own; }
int& whole(int& other) {
  int local = other;
  return local;
}
int& aliased(int& other) {
  Pair pair{other};
  Pair& same = pair;
  return same.own;
}
struct View<lifetime a> {
  int&<a> at;
  View(int&<a> at) : at(at) {}
};
View<a> nested<lifetime a>(int&<a> other, bool some) {
  mut View<_> kept{other};
  if (some) {
    int inner = 3;
    kept = View<_>(inner);
  }
  return kept;
}
int main() { return 0; }
)",
               "7 'pair.own': GTI-S2017 A returned borrow does not outlive the "
               "function: it depends on storage the function owns.\n"
               "  7 'pair.own': Retained borrow originates here.\n"
               "  7 'pair': 'pair' is destroyed when the function "
               "returns.\n"
               "  Return an owned value, or return a borrow of storage the "
               "caller provides.\n"
               "10 'local': GTI-S2017 A returned borrow does not outlive the "
               "function: it depends on storage the function owns.\n"
               "  10 'local': Retained borrow originates here. This borrows "
               "'local'.\n"
               "  9 'local': 'local' is destroyed when the function "
               "returns.\n"
               "  Return an owned value, or return a borrow of storage the "
               "caller provides.\n"
               "15 'same.own': GTI-S2017 A returned borrow does not outlive "
               "the function: it depends on storage the function owns.\n"
               "  14 'pair': Retained borrow originates here. This borrows "
               "'pair'.\n"
               "  13 'pair': 'pair' is destroyed when the function returns.\n"
               "  Return an owned value, or return a borrow of storage the "
               "caller provides.\n"
               "27 'kept': GTI-S2017 A returned borrow does not outlive the "
               "function: it depends on storage the function owns.\n"
               "  25 'inner': Retained borrow originates here. This borrows "
               "'inner'.\n"
               "  24 'inner': 'inner' is destroyed at the end of its scope.\n"
               "  Return an owned value, or return a borrow of storage the "
               "caller provides.\n")
             ? 0
             : 1;
}

// What a parameter refers to lives on when the function returns. So the end of
// the parameter is no reason, whatever else is wrong.
GTI_UNIT_TEST(region_check_names_no_owner_behind_a_reference) {
  const std::string shown = messages(R"(struct View<lifetime a> {
  int&<a> at;
  View(int&<a> at) : at(at) {}
};
int read(View<_> view) { return view.at; }
int change(mut int& number) {
  number = 5;
  return number;
}
int sum(int one, int two) { return one + two; }
int late<lifetime a>(mut int&<a> number) {
  return sum(read(View<a>(number)), change(number));
}
int main() { return 0; }
)");
  if (shown.contains("This borrows 'number'.") && !shown.contains("destroyed"))
    return 0;
  std::cerr << shown;
  return 1;
}

// Callers of a base method cannot know that an override needs `static`.
GTI_UNIT_TEST(region_check_override_keeps_for_the_program) {
  return shows(R"(import std.string_view;
mut std::string_view<static> last = "";
class Sink {
public:
  Sink() = default;
  virtual void put(std::string_view text) mut {}
};
class Kept : public Sink {
public:
  Kept() = default;
  void put(std::string_view text) mut override {
    last = text;
  }
};
int main() {
  mut Kept kept{};
  kept.put("literal");
  return 0;
}
)",
               "12 'last': GTI-S2017 An override cannot keep text or "
               "references it was passed, because a call through the base type "
               "cannot tell that it does.\n"
               "  12 'text': The lifetime requirement originates here.\n"
               "  Store a copy instead, such as a std::string, or give the "
               "base method and the override lifetimes that allow the store.\n")
             ? 0
             : 1;
}

// A body that is not proven because of a call names the function to repair.
GTI_UNIT_TEST(region_check_names_the_unproven_function) {
  return shows(R"(import std.memory;
import std.string_view;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
};
unsafe mut Writer<a>&<e> restore<lifetime e, lifetime a>(
    mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
void middle(mut Writer& writer, std::string_view text) {
  mut std::erased_object& object = std::erase_mut(writer);
  unsafe { restore(object).put(text); }
}
int main() {
  mut Writer<_> writer{"one"};
  middle(writer, "two");
  return 0;
}
)",
               "9 'restore': GTI-S2145 Cannot prove the lifetime requirements "
               "of restore.\n"
               "  The checker could not resolve a lifetime written where no "
               "operation shows it.\n"
               "13 'middle': GTI-S2145 Cannot prove the lifetime requirements "
               "of middle.\n"
               "  9 'restore': 'restore' has no proof of its own, so no call "
               "of it can be proven.\n"
               "  Repair 'restore' first. 'middle' may need no change.\n"
               "17 'main': GTI-S2145 Cannot prove the lifetime requirements of "
               "main.\n"
               "  9 'restore': 'restore' has no proof of its own, so no call "
               "of it can be proven.\n"
               "  Repair 'restore' first. 'main' may need no change.\n")
             ? 0
             : 1;
}

// The same where the body also borrows a global that can change. Nothing says
// yet what the calls do to it, because the callable is not judged.
GTI_UNIT_TEST(region_check_points_at_the_callable_beside_a_global) {
  return shows(R"(import std.functional;
import std.string;
import std.string_view;
import std.vector;
mut std::vector<std::string_view<static>> kept{};
void keep(std::string_view<static> text) { kept.push_back(text); }
struct Calls<std::vector_element F> {
  mut std::vector<F> all{};
  Calls() = default;
  ~Calls() {
    if (!this.all.empty()) {
      F call = this.all[0u64];
      std::string text{"a text that is long enough to live on the heap"};
      call(text.view());
    }
  }
};
int main() {
  std::function_ptr<void(std::string_view<static>)> one{keep};
  mut Calls<std::function_ptr<void(std::string_view<static>)>> calls{};
  calls.all.push_back(one);
  return kept.size() > 0u64 ? 1 : 0;
}
)",
               "21 'calls.all.push_back(one)': GTI-S2127 This callable takes "
               "borrows of one lifetime only, such as 'static', but it can be "
               "called with shorter ones.\n"
               "  19 '{keep}': This is where the callable is made.\n"
               "  Use a function whose parameters name no lifetime.\n")
             ? 0
             : 1;
}

// A callable for one lifetime is told where an object takes it that can call
// it with others, and where it is made.
GTI_UNIT_TEST(region_check_points_at_the_callable) {
  return shows(R"(import std.functional;
import std.string;
import std.string_view;
import std.vector;
mut std::vector<std::string_view<static>> kept{};
void keep(std::string_view<static> text) { kept.push_back(text); }
void pass(std::string_view text) {}
using Kept = std::function_ptr<void(std::string_view<static>)>;
struct Calls<F> {
  mut F call;
  Calls(F call) : call(call) {}
  void set(F next) mut { this.call = next; }
  ~Calls() {
    F call = this.call;
    std::string text{"a text that is long enough to live on the heap"};
    call(text.view());
  }
};
int main() {
  std::function_ptr<void(std::string_view)> first{pass};
  Kept second{keep};
  mut Calls<Kept> calls{first};
  calls.set(second);
  return 0;
}
)",
               "23 'calls.set(second)': GTI-S2127 This callable takes borrows "
               "of one lifetime only, such as 'static', but it can be called "
               "with shorter ones.\n"
               "  21 '{keep}': This is where the callable is made.\n"
               "  Use a function whose parameters name no lifetime.\n")
             ? 0
             : 1;
}
