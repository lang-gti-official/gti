// The RFC 0021 borrow check on GTI programs. Each function's verdict is the
// new check's own; today's checker may disagree with it.
#include "gti/region_check.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace lang;

struct Expected {
  std::string_view function;
  RegionVerdict verdict;
  // Part of the first error.
  std::string_view error = {};
};
constexpr RegionVerdict accepted = RegionVerdict::Accepted;
constexpr RegionVerdict rejected = RegionVerdict::Rejected;

int check(std::string_view what, const std::string &source,
          const std::vector<Expected> &expected) {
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
      Frontend(options).analyze(std::filesystem::current_path() / "regions.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  int failures = 0;
  const auto fail = [&](std::string_view function, std::string_view why) {
    std::cerr << what << ": " << function << ": " << why << '\n';
    ++failures;
  };
  if (report.bodies.empty()) {
    fail("the program", "has no MIR");
    for (const Diagnostic &diagnostic : result.diagnostics)
      std::cerr << "  " << diagnostic.message << '\n';
    return failures;
  }
  for (const Expected &one : expected) {
    bool found = false;
    for (const RegionBodyReport &body : report.bodies) {
      if (body.name != one.function)
        continue;
      found = true;
      if (body.verdict != one.verdict) {
        fail(one.function, "unexpected verdict");
        std::cerr << formatRegionReport({{body}}, true);
      } else if (!one.error.empty() && body.errors.front().message.find(
                                           one.error) == std::string::npos) {
        fail(one.function, body.errors.front().message);
      }
    }
    if (!found)
      fail(one.function, "was not checked");
  }
  return failures;
}

const std::string classes = R"(
class View<lifetime a> {
  int&<a> value;
public:
  View(int&<a> value) : value(value) {}
  int get() { return this.value; }
};
class Box<T> {
  mut T item;
public:
  Box(T item) : item(item) {}
  void set(T next) mut { this.item = next; }
  T get() { return this.item; }
};
)";
} // namespace

// LC-2, LC-3: every type constructor keeps the lifetimes inside it.
GTI_UNIT_TEST(region_check_values) {
  return check("values", classes + R"(
enum class Slot<T> { none, some(T value) };
void same<lifetime a>(mut Box<View<a>>& to, mut Box<View<a>>& from) {
  to.set(from.get());
}
void mixed<lifetime a, lifetime b>(mut Box<View<a>>& to,
                                   mut Box<View<b>>& from) {
  to.set(from.get());
}
void local<lifetime a>(mut Box<View<a>>& to) {
  int here = 3;
  to.set(View<_>(here));
}
Slot<T> wrap<T>(T value) { return Slot<T>::some(value); }
void payload<lifetime a>(mut Box<Slot<View<a>>>& to, View<a> given) {
  to.set(wrap(given));
}
void localPayload<lifetime a>(mut Box<Slot<View<a>>>& to) {
  int here = 3;
  to.set(wrap(View<_>(here)));
}
int main() { return 0; }
)",
               {{"same", accepted},
                {"mixed", rejected, "must outlive"},
                {"local", rejected, "conflicts with a borrow"},
                {"payload", accepted},
                {"localPayload", rejected, "conflicts with a borrow"}}) != 0;
}

// LC-5: a borrow is live on the paths that still need it, from where it was
// made.
GTI_UNIT_TEST(region_check_control_flow) {
  return check("control flow", classes + R"(
int after(mut int& x) {
  View<_> seen{x};
  int first = seen.get();
  x = 2;
  return first;
}
int before(mut int& x) {
  View<_> seen{x};
  x = 2;
  return seen.get();
}
int onePath(mut int& x, bool early) {
  View<_> seen{x};
  if (early) { return seen.get(); }
  x = 2;
  return x;
}
int loop(mut int& x, int& start) {
  mut View<_> seen{start};
  mut int i = 0;
  while (i < 2) {
    x = i;
    i = i + 1 + seen.get();
    seen = View<_>(x);
  }
  return i;
}
int restarted(mut int& x, int& start) {
  mut View<_> seen{start};
  mut int i = 0;
  while (i < 2) {
    seen = View<_>(x);
    i = i + seen.get();
    seen = View<_>(start);
    x = 1;
  }
  return i + seen.get();
}
int main() {
  mut int x = 1; int y = 1;
  return after(x) + before(x) + onePath(x, true) + loop(x, y) + restarted(x, y);
}
)",
               {{"after", accepted},
                {"before", rejected, "conflicts with a borrow"},
                {"onePath", accepted},
                {"loop", rejected, "conflicts with a borrow"},
                {"restarted", accepted}}) != 0;
}

// LC-7: a store between unwritten lifetimes becomes the callers' duty, and a
// written lifetime gets nothing.
GTI_UNIT_TEST(region_check_inferred_relations) {
  return check("stores through parameters", classes + R"(
void put(mut Box<View<_>>& box, View<_> next) { box.set(next); }
void twice(mut Box<View<_>>& box, View<_> next, int depth) {
  if (depth > 0) { twice(box, next, depth - 1); return; }
  put(box, next);
}
void written<lifetime a, lifetime b>(mut Box<View<a>>& box, View<b> next) {
  box.set(next);
}
int alive() {
  int x = 1; int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  put(box, View<_>(y));
  return box.get().get();
}
int changed() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  put(box, View<_>(y));
  y = 3;
  return box.get().get();
}
int throughRecursion() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  twice(box, View<_>(y), 3);
  y = 3;
  return box.get().get();
}
int unrelated() {
  int x = 1; mut int y = 2;
  mut Box<View<_>> box{View<_>(x)};
  int seen = View<_>(y).get();
  y = 3;
  return box.get().get() + seen;
}
int main() {
  int x = 1;
  mut Box<View<_>> box{View<_>(x)};
  written(box, View<_>(x));
  return alive() + changed() + throughRecursion() + unrelated();
}
)",
               {{"put", accepted},
                {"twice", accepted},
                {"written", rejected, "must outlive"},
                {"alive", accepted},
                {"changed", rejected, "conflicts with a borrow"},
                {"throughRecursion", rejected, "conflicts with a borrow"},
                {"unrelated", accepted},
                {"main", accepted}}) != 0;
}

// LC-8: only a destructor that may look at a borrow needs it.
GTI_UNIT_TEST(region_check_destructors) {
  return check("destructors", classes + R"(
class Peek<lifetime a> {
  int&<a> value;
public:
  Peek(int&<a> value) : value(value) {}
  ~Peek() { int last = this.value; }
};
int looks() {
  mut int x = 1;
  Peek<_> peek{x};
  x = 2;
  return 0;
}
int silent() {
  mut int x = 1;
  View<_> view{x};
  x = 2;
  return 0;
}
int order() {
  int x = 1;
  Peek<_> peek{x};
  return 0;
}
int wrongOrder(int& start) {
  mut View<_> view{start};
  int x = 1;
  view = View<_>(x);
  Peek<_> peek{x};
  return 0;
}
int main() { int x = 1; return looks() + silent() + order() + wrongOrder(x); }
)",
               {{"looks", rejected, "conflicts with a borrow"},
                {"silent", accepted},
                {"order", accepted},
                {"wrongOrder", accepted}}) != 0;
}

// Places and access kinds: disjoint parts, reborrows and two-phase borrows.
GTI_UNIT_TEST(region_check_places) {
  return check("places", R"(
class Pair {
public:
  mut int left = 1;
  mut int right = 2;
  Pair() = default;
  void add(int more) mut { this.left = this.left + more; }
  int sum() { return this.left + this.right; }
};
int parts(mut Pair& pair) {
  mut int& left = pair.left;
  pair.right = 5;
  left = 6;
  return pair.right;
}
int same(mut Pair& pair) {
  mut int& left = pair.left;
  pair.left = 5;
  left = 6;
  return pair.right;
}
int whole(mut Pair& pair) {
  mut int& left = pair.left;
  int total = pair.sum();
  left = 6;
  return total;
}
int again(mut Pair& pair) {
  mut Pair& inner = pair;
  inner.left = 3;
  pair.left = 4;
  return pair.left;
}
void twoPhase(mut Pair& pair) { pair.add(pair.sum()); }
int main() {
  mut Pair pair{};
  twoPhase(pair);
  return parts(pair) + same(pair) + whole(pair) + again(pair);
}
)",
               {{"parts", accepted},
                {"same", rejected, "conflicts with a borrow"},
                {"whole", rejected, "conflicts with a borrow"},
                {"again", accepted},
                {"twoPhase", accepted}}) != 0;
}

// Borrows that one statement makes and uses later: the reference to a row of
// an assigned element, and the iterator of a range loop.
GTI_UNIT_TEST(region_check_later_uses) {
  return check("later uses", R"(
import std.vector;
class Line {
  mut int cells[2] = {1, 2};
public:
  Line() = default;
  mut int& operator[](int i) mut { return this.cells[i]; }
  int& operator[](int i) { return this.cells[i]; }
};
class Grid {
  mut Line lines[2] = {Line(), Line()};
public:
  Grid() = default;
  mut Line& operator[](int i) mut { return this.lines[i]; }
  Line& operator[](int i) { return this.lines[i]; }
  void clear() mut { this.lines[0][0] = 0; }
};
int cleared(mut Grid& grid) { grid.clear(); return 1; }
void nested(mut Grid& grid) { grid[0][1] = grid[1][0]; }
void changes(mut Grid& grid) { grid[0][1] = cleared(grid); }
void each(mut std::vector<int>& values) {
  for (mut int& value : values) { value = value + 1; }
}
void grows(mut std::vector<int>& values) {
  for (mut int& value : values) { values.push_back(value); }
}
int array(mut int& x) {
  mut int cells[2] = {1, 2};
  for (mut int& cell : cells) { cell = x; }
  return cells[0];
}
int arrayChanged() {
  mut int cells[2] = {1, 2};
  for (mut int& cell : cells) { cells[0] = 3; cell = 4; }
  return cells[0];
}
int main() {
  mut int x = 1;
  x = arrayChanged();
  int seen = array(x);
  mut Grid grid{};
  nested(grid);
  changes(grid);
  mut std::vector<int> values{};
  each(values);
  grows(values);
  return 0;
}
)",
               {{"nested", accepted},
                {"changes", rejected, "conflicts with a borrow"},
                {"each", accepted},
                {"grows", rejected, "conflicts with a borrow"},
                {"array", accepted},
                {"arrayChanged", rejected, "conflicts with a borrow"}}) != 0;
}

// The type arguments of the instance decide what a signature's types are, in
// a pack and in a specialization too. A constructor's object is an input.
GTI_UNIT_TEST(region_check_instances) {
  return check("instances", classes + R"(
class Pick<T, K> {
  T item;
public:
  Pick(T item) : item(item) {}
  T get() { return this.item; }
};
class Pick<void, K> {
public:
  Pick() = default;
  int get() { return 0; }
};
class Hold<T, K> {
  T item;
public:
  Hold(T item) : item(item) {}
};
class Hold<T&, K> {
  T& item;
public:
  Hold(T& item) : item(item) {}
  T& value() { return this.item; }
};
int held() {
  int x = 1;
  Hold<int&, int> hold{x};
  return hold.value();
}
int changed() {
  mut int x = 1;
  Hold<int&, int> hold{x};
  int& seen = hold.value();
  x = 2;
  return seen;
}
int read<T, K>(Pick<T, K>& pick) { return 1; }
class Lease<lifetime held> {
  View<held> view;
public:
  Lease(View<_> view) : view(view) {}
  int get() { return this.view.get(); }
};
int count<Args...>(Args&... args) { return 1; }
int forward<Args...>(Args&... args) { return count(args...); }
int many() {
  int x = 1;
  View<_> view{x};
  Pick<View<_>, int> pick{view};
  Pick<void, int> none{};
  return forward(x, view, pick) + read(none);
}
int leased() {
  mut int x = 1;
  Lease<_> lease{View<_>(x)};
  x = 2;
  return lease.get();
}
int main() { return many() + leased() + held() + changed(); }
)",
               {{"many", accepted},
                {"forward", accepted},
                {"read", accepted},
                {"Hold::value", accepted},
                {"held", accepted},
                {"changed", rejected, "conflicts with a borrow"},
                {"Lease::constructor", accepted},
                {"leased", rejected, "conflicts with a borrow"}}) != 0;
}

// A reference to an interface keeps what the object behind it borrows, though
// the interface's own type names no lifetime.
GTI_UNIT_TEST(region_check_bases) {
  return check("bases", classes + R"(
interface Shape { int get(); };
class Seen<lifetime a> : public Shape {
  View<a> view;
public:
  Seen(View<a> view) : view(view) {}
  int get() override { return this.view.get(); }
};
int early() {
  mut int x = 1;
  Seen<_> seen{View<_>(x)};
  Shape& shape = seen;
  int got = shape.get();
  x = 2;
  return got;
}
int late() {
  mut int x = 1;
  Seen<_> seen{View<_>(x)};
  Shape& shape = seen;
  x = 2;
  return shape.get();
}
int main() { return early() + late(); }
)",
               {{"early", accepted},
                {"late", rejected, "conflicts with a borrow"}}) != 0;
}

// A class that only runs callbacks over another one does not hold it. One that
// also stores it does, and lends itself for good.
GTI_UNIT_TEST(region_check_callback_recursion) {
  return check("callback recursion", R"(
import std.functional;
import std.vector;
class Registry {
  mut std::vector<std::function<void(mut Context&)>> later{};
  mut int seen = 0;
public:
  Registry() {}
  void note(int id) mut { this.seen += id; }
};
class Context {
  mut Registry& registry;
public:
  Context(mut Registry& registry) : registry(registry) {}
  void open(int id) mut { this.registry.note(id); }
};
void update(mut Context& cx) { cx.open(1); }
void drive(mut Registry& registry) {
  for (mut int i = 0; i < 2; i++) {
    mut Context cx{registry};
    update(cx);
  }
  registry.note(1);
}
class Keeper {
  mut std::vector<std::function<void(mut Kept&)>> later{};
  mut std::vector<Kept> kept{};
  mut int seen = 0;
public:
  Keeper() {}
  void note(int id) mut { this.seen += id; }
};
class Kept {
  mut Keeper& keeper;
public:
  Kept(mut Keeper& keeper) : keeper(keeper) {}
  void open(int id) mut { this.keeper.note(id); }
};
void change(mut Kept& cx) { cx.open(1); }
void keep(mut Keeper& keeper) {
  for (mut int i = 0; i < 2; i++) {
    mut Kept cx{keeper};
    change(cx);
  }
  keeper.note(1);
}
int main() {
  mut Registry registry{};
  drive(registry);
  mut Keeper keeper{};
  keep(keeper);
  return 0;
}
)",
               {{"drive", accepted}, {"update", accepted}, {"keep", rejected}});
}

// A method's result that names a base is checked against this object's base.
GTI_UNIT_TEST(region_check_base_results) {
  return check("base results", R"(
class Base {
  int& value;
public:
  Base(int& value) : value(value) {}
  virtual mut Base& put(int n) mut { return this; }
  virtual Base copy(Base& other) { return this; }
  virtual Base other(Base& other) { return this; }
};
class Derived : public Base {
public:
  Derived(int& value) : Base(value) {}
  mut Base& put(int n) mut override { return this; }
  Base copy(Base& other) override { Base& mine = this; return mine; }
  Base other(Base& other) override { return other; }
};
int main() {
  int value = 1;
  mut Derived derived{value};
  mut Base& base = derived;
  mut Base& again = base.put(1).put(2);
  Base copy = base.copy(derived);
  Base other = base.other(copy);
  return 0;
}
)",
               {{"Base::put", accepted},
                {"Derived::put", accepted},
                {"Derived::copy", accepted},
                {"Derived::other", rejected}});
}

// A container's elements are its own, so they are shortened like a field
// (LC-4), and only while nothing can write a shorter one back.
GTI_UNIT_TEST(region_check_owned_elements) {
  int failures = check("owned elements", R"(
import std.vector;
import std.deque;
import std.list;
import std.map;
import std.memory;
import std.queue;
import std.unordered_map;
class V<lifetime a> { public: int&<a> r; V(int&<a> r) : r(r) {} };
class Kept<lifetime a> {
  mut std::vector<V<a>> items{};
public:
  Kept() {}
  std::vector<V<this>>&<this> list() { return this.items; }
};
std::vector<V<b>> vectors<lifetime a, lifetime b>(std::vector<V<a>> x, V<a>&<b> y) { return x; }
std::deque<V<b>> deques<lifetime a, lifetime b>(std::deque<V<a>> x, V<a>&<b> y) { return x; }
std::list<V<b>> lists<lifetime a, lifetime b>(std::list<V<a>> x, V<a>&<b> y) { return x; }
std::queue<V<b>> queues<lifetime a, lifetime b>(std::queue<V<a>> x, V<a>&<b> y) { return x; }
std::map<int, V<b>> ordered<lifetime a, lifetime b>(std::map<int, V<a>> x, V<a>&<b> y) { return x; }
std::unordered_map<int, std::string_view<b>> hashed<lifetime a, lifetime b>(std::unordered_map<int, std::string_view<a>> x, V<a>&<b> y) { return x; }
std::pool<std::string_view<b>> pools<lifetime a, lifetime b>(std::pool<std::string_view<a>> x, V<a>&<b> y) { return x; }
Kept<b> classes<lifetime a, lifetime b>(Kept<a> x, V<a>&<b> y) { return x; }
int main() { return 0; }
)",
                       {{"Kept::list", RegionVerdict::Accepted, ""},
                        {"vectors", RegionVerdict::Accepted, ""},
                        {"deques", RegionVerdict::Accepted, ""},
                        {"lists", RegionVerdict::Accepted, ""},
                        {"queues", RegionVerdict::Accepted, ""},
                        {"ordered", RegionVerdict::Accepted, ""},
                        {"hashed", RegionVerdict::Accepted, ""},
                        {"pools", RegionVerdict::Accepted, ""},
                        {"classes", RegionVerdict::Accepted, ""}});
  constexpr const char *fixed = "lifetime must outlive 'a'";
  failures += check("elements that may be written", R"(
import std.vector;
import std.span;
import std.ref_cell;
import std.mutex;
import std.unordered_map;
import std.unordered_set;
class V<lifetime a> { public: int&<a> r; V(int&<a> r) : r(r) {} };
class Raw<T> { mut T* p = nullptr; public: Raw() {} };
class Late<lifetime a> {
  int&<a> r;
public:
  Late(int&<a> r) : r(r) {}
  Late(Late<a>& other) = delete;
  Late(Late<a>&& other) = default;
  ~Late() { if (this.r == 3) { std::println("three"); } }
};
void grows<lifetime a, lifetime b>(mut std::vector<V<a>>& x, V<b> y) { x.push_back(y); }
// The hasher names the key without storing one.
std::unordered_set<std::string_view<b>> keys<lifetime a, lifetime b>(std::unordered_set<std::string_view<a>> x, V<a>&<b> y) { return x; }
mut std::unordered_map<int, std::string_view<b>>&<b> hashes<lifetime a, lifetime b>(mut std::unordered_map<int, std::string_view<a>>&<b> x) { return x; }
mut std::vector<V<b>>&<b> writes<lifetime a, lifetime b>(mut std::vector<V<a>>&<b> x) { return x; }
std::mutable_span<V<b>, b> spans<lifetime a, lifetime b>(std::mutable_span<V<a>, b> x, V<a>&<b> y) { return x; }
std::ref_cell<std::vector<V<b>>> cells<lifetime a, lifetime b>(std::ref_cell<std::vector<V<a>>> x, V<a>&<b> y) { return x; }
std::vector<std::ref_cell<V<b>>> listed<lifetime a, lifetime b>(std::vector<std::ref_cell<V<a>>> x, V<a>&<b> y) { return x; }
std::mutex<std::vector<V<b>>>&<b> locked<lifetime a, lifetime b>(std::mutex<std::vector<V<a>>>&<b> x) { return x; }
Raw<V<b>> raws<lifetime a, lifetime b>(Raw<V<a>> x, V<a>&<b> y) { return x; }
std::vector<Late<b>> shorter<lifetime a, lifetime b>(std::vector<Late<a>> x, Late<a>&<b> y) { return x; }
void outlives() {
  mut int outer = 1;
  mut std::vector<Late> kept{};
  kept.push_back(Late(outer));
  mut std::vector<Late> last{};
  {
    Late inner = Late(outer);
    last = shorter(std::move(kept), inner);
  }
}
int main() { outlives(); return 0; }
)",
                    {{"shorter", RegionVerdict::Accepted, ""},
                     {"grows", RegionVerdict::Rejected, "'b' must outlive 'a'"},
                     {"keys", RegionVerdict::Rejected, fixed},
                     {"hashes", RegionVerdict::Rejected, fixed},
                     {"writes", RegionVerdict::Rejected, fixed},
                     {"spans", RegionVerdict::Rejected, fixed},
                     {"cells", RegionVerdict::Rejected, fixed},
                     {"listed", RegionVerdict::Rejected, fixed},
                     {"locked", RegionVerdict::Rejected, fixed},
                     {"raws", RegionVerdict::Rejected, fixed},
                     // The destructor of the shortened elements still reads.
                     {"outlives", RegionVerdict::Rejected, "conflicts"}});
  return failures;
}

// Matching an argument with its parameter's type is not a check of it: every
// slot of the actual value must still flow into the parameter.
GTI_UNIT_TEST(region_check_repeated_parameters) {
  return check("repeated parameters", classes + R"(
class Pair<T, U> {
  T one;
  U two;
public:
  Pair(T one, U two) : one(one), two(two) {}
  T first() { return this.one; }
  U second() { return this.two; }
};
T second<T>(Pair<T, T>& pair) { return pair.second(); }
T either<T>(T one, T two, bool first) {
  if (first) { return one; }
  return two;
}
int pairs() {
  int x = 1; mut int y = 2;
  Pair<View<_>, View<_>> pair{View<_>(x), View<_>(y)};
  View<_> seen = second(pair);
  y = 3;
  return seen.get();
}
int pairsAfter() {
  int x = 1; mut int y = 2;
  Pair<View<_>, View<_>> pair{View<_>(x), View<_>(y)};
  int seen = second(pair).get();
  y = 3;
  return seen;
}
int values() {
  int x = 1; mut int y = 2;
  View<_> seen = either(View<_>(x), View<_>(y), false);
  y = 3;
  return seen.get();
}
int main() { return pairs() + pairsAfter() + values(); }
)",
               {{"second", accepted},
                {"either", accepted},
                {"pairs", rejected, "conflicts with a borrow"},
                {"pairsAfter", accepted},
                {"values", rejected, "conflicts with a borrow"}}) != 0;
}

// What a mutable raw pointer refers to keeps its lifetimes, so a store through
// the pointer reaches the object (gti#1353, gti#935).
GTI_UNIT_TEST(region_check_raw_pointers) {
  return check("raw pointers", R"(
import std.string;
mut std::string_view kept = "none";
struct Target {
  mut std::string_view* place = nullptr;
  std::string_view text;
  Target(mut std::string_view* place, std::string_view text)
      : place(place), text(text) {}
};
void keep(mut std::string_view* target, std::string_view text) {
  unsafe { *target = text; }
}
void keepAll(Target target) { unsafe { *target.place = target.text; } }
void relay(mut std::string_view& slot, std::string_view text) {
  keep(&slot, text);
}
bool byCall() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keep(&slot, owner.view()); }
  return slot == "text";
}
bool byObject() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keepAll(Target(&slot, owner.view())); }
  return slot == "text";
}
bool byRelay() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; relay(slot, owner.view()); }
  return slot == "text";
}
bool here() {
  mut std::string_view slot = "none";
  {
    std::string owner{"text"};
    mut std::string_view* place = &slot;
    unsafe { *place = owner.view(); }
  }
  return slot == "text";
}
void global() { std::string owner{"text"}; keep(&kept, owner.view()); }
void globalStatic() { keep(&kept, "text"); }
bool ownerLives() {
  std::string owner{"text"};
  mut std::string_view slot = "none";
  keep(&slot, owner.view());
  return slot == "text";
}
bool notReadAgain() {
  mut std::string_view slot = "none";
  { std::string owner{"text"}; keep(&slot, owner.view()); }
  slot = "other";
  return slot == "text";
}
int main() {
  global();
  globalStatic();
  return byCall() && byObject() && byRelay() && here() && ownerLives() &&
                 notReadAgain()
             ? 0
             : 1;
}
)",
               {{"keep", accepted},
                {"keepAll", accepted},
                {"relay", accepted},
                {"byCall", rejected, "conflicts with a borrow"},
                {"byObject", rejected, "conflicts with a borrow"},
                {"byRelay", rejected, "conflicts with a borrow"},
                {"here", rejected, "conflicts with a borrow"},
                {"global", rejected, "conflicts with a borrow"},
                {"globalStatic", accepted},
                {"ownerLives", accepted},
                {"notReadAgain", accepted}}) != 0;
}

// What callers provide for a store also proves a `return` that needs no more.
GTI_UNIT_TEST(region_check_kept_and_returned) {
  return check("kept and returned", R"(
import std.memory;
import std.string;
import std.utility;
import std.vector;
class Node {
public:
  mut std::vector<std::string_view> names{};
  Node() = default;
  Node keep(std::string_view name) && {
    this.names.push_back(name);
    return std::move(this);
  }
  std::string_view other(std::string_view name) { return name; }
};
enum class Text { none, some(std::string_view value) };
interface Shape { bool check(); };
class Label : public Shape {
  Text text;
public:
  Label(Text text) : text(text) {}
  bool check() override { return true; }
};
std::unique_ptr<Shape> hide<T>(std::unique_ptr<T> object) {
  return std::upcast_unique<Shape, T>(std::move(object));
}
bool fixed() {
  auto shape = hide<Label>(std::make_unique<Label>(Text::some("text")));
  return shape->check();
}
bool borrowed() {
  std::string owner{"text"};
  auto shape = hide<Label>(std::make_unique<Label>(Text::some(owner.view())));
  return shape->check();
}
std::size_t alive() {
  std::string owner{"text"};
  return Node().keep(owner.view()).names.size();
}
std::size_t dead() {
  mut Node node{};
  { std::string owner{"text"}; node = Node().keep(owner.view()); }
  return node.names.size();
}
int main() {
  return fixed() && borrowed() && alive() == dead() &&
                 Node().other("text") == "text"
             ? 0
             : 1;
}
)",
               {{"Node::keep", accepted},
                {"Node::other", rejected, "must outlive"},
                {"hide", accepted},
                {"fixed", accepted},
                {"borrowed", rejected, "conflicts with a borrow"},
                {"alive", accepted},
                {"dead", rejected, "conflicts with a borrow"}}) != 0;
}

// Constructors that nothing calls are checked too (gti#1187).
GTI_UNIT_TEST(region_check_uncalled_constructors) {
  return check("uncalled constructors", R"(
class Plain {
public:
  mut int k = 0;
  Plain() { mut int v = 1; int& q = v; v = 2; this.k = q; }
};
class Holder {
  int& held;
public:
  mut int k = 0;
  Holder(int& x) : held(x) { mut int v = 1; int& q = v; v = 2; this.k = q; }
};
class Shape {
public:
  mut int k = 0;
  Shape() { mut int v = 1; int& q = v; v = 2; this.k = q; }
  virtual int area() { return 0; }
};
class Fine {
public:
  mut int k = 0;
  Fine() { mut int v = 1; int& q = v; this.k = q; v = 2; }
};
int main() { return 0; }
)",
               {{"Plain::constructor", rejected, "conflicts with a borrow"},
                {"Holder::constructor", rejected, "conflicts with a borrow"},
                {"Shape::constructor", rejected, "conflicts with a borrow"},
                {"Fine::constructor", accepted}}) != 0;
}

// Tools match these lines: every body of the program is accounted for, and a
// rejection names its place and kind.
GTI_UNIT_TEST(region_check_report_lines) {
  const std::string source = R"(
class View {
public:
  int& value;
  View(int& value) : value(value) {}
};
void escape(mut View& out) {
  int y = 1;
  out = View(y);
}
void none() {}
int written() {
  mut int x = 1;
  int& seen = x;
  x = 2;
  return seen;
}
int main() {
  int x = 1;
  mut View view{x};
  escape(view);
  none();
  return written() + view.value;
}
)";
  std::string text;
  FrontendOptions options;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  SourceManager sources;
  const std::filesystem::path path =
      std::filesystem::current_path() / "regions.gti";
  sources.set(path.string(), source);
  RegionCheckReport report;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    text = formatRegionReport(report, false, &sources);
  };
  (void)Frontend(options).analyze(path, source);
  int failures = 0;
  for (const std::string_view line :
       {"region-check reject: kind=lifetime-too-short function=escape line=9 ",
        "region-check reject: kind=written-while-borrowed function=written "
        "line=15 column=3 borrow-line=14 borrow-column=3 file=",
        " unaccounted=0 "})
    if (text.find(line) == std::string::npos) {
      std::cerr << "missing: " << line << '\n';
      ++failures;
    }
  if (report.skipped["empty"] == 0)
    ++failures;
  if (report.bodies.empty()) {
    std::cerr << "no MIR\n";
    return failures + 1;
  }
  // A body the check misses must show.
  report.bodies.pop_back();
  if (formatRegionReport(report, false).find(" unaccounted=1 ") ==
      std::string::npos)
    ++failures;
  if (failures)
    std::cerr << text;
  return failures;
}

// Measuring tools read this line, so its form is fixed.
GTI_UNIT_TEST(region_check_summary) {
  RegionCheckReport report{.hasMir = true, .microseconds = 12.75};
  report.bodies.resize(3);
  report.bodies[1].verdict = RegionVerdict::Rejected;
  report.bodies[1].errors.resize(2);
  report.bodies[2].verdict = RegionVerdict::Unsupported;
  report.bodies[2].errors.resize(1);
  const std::string line = formatRegionSummary(report);
  if (line != "region-check summary: mir=yes checked=3 accepted=1 rejected=1 "
              "unsupported=1 errors=2 time-us=12\n" ||
      formatRegionSummary({}) !=
          "region-check summary: mir=no checked=0 accepted=0 rejected=0 "
          "unsupported=0 errors=0 time-us=0\n") {
    std::cerr << line;
    return 1;
  }
  return 0;
}
