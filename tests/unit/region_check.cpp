// The RFC 0021 borrow check on GTI programs. Each function's verdict is the
// new check's own; today's checker may disagree with it.
#include "gti/region_check.h"
#include "gti/frontend.h"
#include "unit_test.h"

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
  const FrontendResult result =
      Frontend(options).analyze("regions.gti", source);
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
