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

// What a C call without `unsafe` can run is C's to choose. The error names the
// function, the callback and the way out. `app_give` takes the callback in the
// call itself, so `unsafe` would not help there.
GTI_UNIT_TEST(region_check_names_the_c_function_that_calls_back) {
  const auto program = [](const std::string &call) {
    return R"(import std.vector;
using Hook = (int) -> void;
extern "C" {
  int app_stamp(int n);
  void app_keep(Hook hook);
  int app_give(Hook hook);
  int app_next(int n);
  int app_last(int n);
}
thread_local mut std::vector<int> files{};
void hook(int n) { files.clear(); }
int stamp(int n) { )" +
           call + R"( }
int main() {
  unsafe { app_keep(hook); }
  files.push_back(stamp(1));
  return 0;
}
)";
  };
  const std::string place =
      "15 'stamp(1)': GTI-S2045 This call accesses persistent storage through "
      "an overlapping path while a conflicting borrow is live.\n";
  const std::string rest =
      "  15 'files': Retained borrow originates here.\n"
      "  15 'files.push_back(stamp(1));': The borrowed value is used later "
      "here.\n";
  const std::string general =
      "  End the borrow of persistent storage before this call, or avoid "
      "accessing the same storage inside the call.\n";
  const bool plain = shows(
      program("return app_stamp(n);"),
      place +
          "  12 'app_stamp(n)': 'app_stamp' is a C function and may run a "
          "callback that C was given. 'hook' is one, and running it changes "
          "'files'.\n" +
          rest +
          "  If 'app_stamp' runs no callback, write `unsafe { ... }` around "
          "its call.\n" +
          general);
  const bool given = shows(program("unsafe { return app_give(hook); }"),
                           place + rest + general);
  const bool vouched = shows(program("unsafe { return app_stamp(n); }"), "");
  // Here `stamp` changes the global itself.
  const bool twice =
      shows(program("files.clear(); return app_stamp(n);"),
            place +
                "  12 'files': The conflicting transitive storage access "
                "occurs here.\n" +
                rest + general);
  // The help names every function that a note names, and each one once.
  const auto note = [](const std::string &function, const std::string &call) {
    return "  12 '" + call + "': '" + function +
           "' is a C function and may run a callback that C was given. 'hook' "
           "is one, and running it changes 'files'.\n";
  };
  const bool two =
      shows(program("return app_stamp(n) + app_next(n);"),
            place + note("app_stamp", "app_stamp(n)") +
                note("app_next", "app_next(n)") + rest +
                "  If 'app_stamp' and 'app_next' run no callback, write "
                "`unsafe { ... }` around their calls.\n" +
                general);
  const bool three = shows(
      program("return app_stamp(n) + app_next(n) + app_last(n);"),
      place + note("app_stamp", "app_stamp(n)") +
          note("app_next", "app_next(n)") + note("app_last", "app_last(n)") +
          rest +
          "  If 'app_stamp', 'app_next' and 'app_last' run no callback, write "
          "`unsafe { ... }` around their calls.\n" +
          general);
  const bool again =
      shows(program("return app_stamp(n) + app_stamp(2);"),
            place + note("app_stamp", "app_stamp(n)") +
                note("app_stamp", "app_stamp(2)") + rest +
                "  If 'app_stamp' runs no callback, write `unsafe { ... }` "
                "around its calls.\n" +
                general);
  return plain && given && vouched && twice && two && three && again ? 0 : 1;
}

// A borrow of a mutable global cannot be judged if the calls made meanwhile
// reach a body that is not understood. Every error names that body, which comes
// first and says what is not understood, and not that it borrows a global too.
GTI_UNIT_TEST(region_check_names_the_body_with_unknown_effects) {
  return shows(R"(import std.vector;
thread_local mut std::vector<int> seen{};
class Need<T> { public: int n = 1; Need() requires outlives<T, static> {} };
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
void unclear<T>(T x) {
  seen.push_back(1);
  Need<T> need{};
}
int next(int n) { int k = 1; unclear(V(k)); return n; }
void before() { seen.push_back(next(1)); }
int main() {
  before();
  return 0;
}
)",
               "5 'unclear': GTI-S2145 Cannot prove the lifetime requirements "
               "of unclear.\n"
               "  The checker could not resolve a requirement on a type "
               "argument that the call does not show.\n"
               "9 'next': GTI-S2145 Cannot prove the lifetime requirements of "
               "next.\n"
               "  5 'unclear': 'unclear' has no proof of its own, so no call "
               "of it can be proven.\n"
               "  Repair 'unclear' first. 'next' may need no change.\n"
               "10 'before': GTI-S2145 Cannot prove the lifetime requirements "
               "of before.\n"
               "  5 'unclear': It is not known which globals 'unclear' "
               "changes, and this body can run it while it borrows one.\n"
               "  Repair 'unclear' first. 'before' may need no change.\n")
             ? 0
             : 1;
}

// A body tells the first of its own reasons in the source, not the first in the
// alphabet.
GTI_UNIT_TEST(region_check_tells_the_first_reason_in_the_source) {
  const auto told = [](const std::string &steps, const std::string &reason) {
    return shows(R"(import std.memory;
import std.string_view;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
};
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
class Need<T> { public: int n = 1; Need() requires outlives<T, static> {} };
unsafe void both<lifetime a, T>(mut std::erased_object& object, T x,
                                std::string_view<a> text) {
)" + steps + R"(}
int main() {
  mut Writer<_> writer{"one"};
  int k = 1;
  unsafe { both(std::erase_mut(writer), V(k), "two"); }
  return 0;
}
)",
                 "10 'both': GTI-S2145 Cannot prove the lifetime requirements "
                 "of both.\n"
                 "  The checker could not resolve " +
                     reason +
                     ".\n"
                     "15 'main': GTI-S2145 Cannot prove the lifetime "
                     "requirements of main.\n"
                     "  10 'both': 'both' has no proof of its own, so no call "
                     "of it can be proven.\n"
                     "  Repair 'both' first. 'main' may need no change.\n");
  };
  const std::string need = "  Need<T> need{};\n";
  const std::string restore = "  unsafe { mut Writer<a>& out = "
                              "std::restore_mut<Writer<a>>(object); }\n";
  const bool type = told(need + restore, "a requirement on a type argument "
                                         "that the call does not show");
  const bool lifetime =
      told(restore + need, "a lifetime written where no operation shows it");
  return type && lifetime ? 0 : 1;
}

// A body that only waits for another one is told after all that need a repair.
GTI_UNIT_TEST(region_check_tells_what_follows_last) {
  return shows(R"(import std.memory;
import std.string_view;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
};
unsafe void one<lifetime a>(mut std::erased_object& object,
                            std::string_view<a> text) {
  unsafe { mut Writer<a>& out = std::restore_mut<Writer<a>>(object); }
}
void waits(mut Writer& writer) {
  unsafe { one(std::erase_mut(writer), "two"); }
}
unsafe void other<lifetime a>(mut std::erased_object& object,
                              std::string_view<a> text) {
  unsafe { mut Writer<a>& out = std::restore_mut<Writer<a>>(object); }
}
int main() { return 0; }
)",
               "8 'one': GTI-S2145 Cannot prove the lifetime requirements of "
               "one.\n"
               "  The checker could not resolve a lifetime written where no "
               "operation shows it.\n"
               "15 'other': GTI-S2145 Cannot prove the lifetime requirements "
               "of other.\n"
               "  The checker could not resolve a lifetime written where no "
               "operation shows it.\n"
               "12 'waits': GTI-S2145 Cannot prove the lifetime requirements "
               "of waits.\n"
               "  8 'one': 'one' has no proof of its own, so no call of it can "
               "be proven.\n"
               "  Repair 'one' first. 'waits' may need no change.\n")
             ? 0
             : 1;
}

// `unsafe` at the C call does not help where the function also calls code that
// nobody knows.
GTI_UNIT_TEST(region_check_advises_unsafe_only_where_it_helps) {
  const auto program = [](const std::string &step) {
    return R"(import std.vector;
using Hook = (int) -> void;
extern "C" {
  int app_stamp(int n);
}
thread_local mut std::vector<int> files{};
int stamp(int n, Hook other) {
  )" + step +
           R"(
  return app_stamp(n);
}
void add(Hook other) { files.push_back(stamp(1, other)); }
)";
  };
  const std::string place =
      "11 'stamp(1, other)': GTI-S2045 This call accesses persistent storage "
      "through an overlapping path while a conflicting borrow is live.\n";
  const std::string rest =
      "  11 'files': Retained borrow originates here.\n"
      "  11 'files.push_back(stamp(1, other));': The borrowed value is used "
      "later here.\n";
  const std::string general =
      "  End the borrow of persistent storage before this call, or avoid "
      "accessing the same storage inside the call.\n";
  const bool helps =
      shows(program(""),
            place +
                "  9 'app_stamp(n)': 'app_stamp' is a C function and may run a "
                "callback that C was given. This program does not show "
                "which.\n" +
                rest +
                "  If 'app_stamp' runs no callback, write `unsafe { ... }` "
                "around its call.\n" +
                general);
  const bool useless =
      shows(program("unsafe { other(n); }"), place + rest + general);
  return helps && useless ? 0 : 1;
}
