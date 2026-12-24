// RFC 0021 lifetime schemes: what a declaration's written types say about
// lifetimes, checked through the text `gti-test --region-schemes` prints.
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_scheme_printer.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <string>
#include <utility>

namespace {
using namespace lang;

using Inspect = std::function<void(SemanticVisitor &, const FrontendResult &)>;

bool analyze(const std::string &source, const Inspect &inspect,
             FrontendPhase phase = FrontendPhase::Semantics) {
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  FrontendOptions options;
  options.stopAfter = phase;
  bool inspected = false;
  options.inspectSemantics = [&](SemanticVisitor &semantics,
                                 const FrontendResult &program) {
    inspected = true;
    inspect(semantics, program);
  };
  const auto result = Frontend(options).analyze(
      std::filesystem::current_path() / "region_scheme.gti", source,
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  return inspected;
}

// Each expectation is a declaration's heading and one line of its scheme.
int check(const std::string &source,
          std::initializer_list<std::pair<const char *, const char *>> lines) {
  std::string printed;
  if (!analyze(source, [&](SemanticVisitor &semantics,
                           const FrontendResult &program) {
        for (const SchemeOwner &owner :
             semantics.regionSchemeOwners(program.sourceGraph.entryUnit()))
          printed += "\n" + printRegionScheme(semantics.regionScheme(owner),
                                              semantics.model());
      }))
    return 1;
  int failures = 0;
  for (const auto &[heading, line] : lines) {
    const auto start = printed.find("\n" + std::string(heading) + "\n");
    const auto end = printed.find("\n\n", start + 1);
    const std::string block =
        start == std::string::npos ? "" : printed.substr(start, end - start);
    if ((block + "\n").find("\n  " + std::string(line) + "\n") ==
        std::string::npos) {
      ++failures;
      std::cerr << heading << " lacks: " << line << block << '\n';
    }
  }
  if (printed.find("incomplete") != std::string::npos) {
    ++failures;
    std::cerr << printed;
  }
  return failures;
}

const SchemeOwner *ownerNamed(const std::vector<SchemeOwner> &owners,
                              SchemeOwner::Kind kind, const std::string &name,
                              const SemanticModel &model) {
  for (const SchemeOwner &owner : owners) {
    if (owner.kind != kind)
      continue;
    if (kind == SchemeOwner::Kind::Class &&
        model.findClassType(owner.id)->qualifiedName == name)
      return &owner;
    if (kind == SchemeOwner::Kind::Function &&
        model.findFunction(owner.id)->qualifiedName == name)
      return &owner;
  }
  return nullptr;
}
} // namespace

// LC-1: every type that contains types has their slots.
GTI_UNIT_TEST(region_scheme_slots) {
  return check(R"(
struct Pair<T> { T a; T b; };
struct Holder {
  int& own;
  Pair<std::string_view> text;
  std::string_view[2] several = {"", ""};
  Holder(int& own, Pair<std::string_view> text) : own(own), text(text) {}
};
struct Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
};
enum class Choice<T> { none, one(T value), text(std::string_view text) };
enum class Plain { a, b };
struct Number { int value; };
int count = 3;
int main() { return 0; }
)",
               {{"class Holder", "self: Holder<'1, '2, '3>"},
                {"class Holder", "field own: int32_t&<'1>"},
                {"class Holder", "field text: Pair<string_view<'2>>"},
                {"class Holder", "field several: string_view<'3>[2]"},
                {"class Named", "self: Named<'a, 'b>"},
                {"enum Choice", "self: Choice<T, '1>"},
                {"enum Choice", "payload one.0: T"},
                {"enum Choice", "payload text.0: string_view<'1>"},
                {"enum Plain", "self: Plain"},
                {"class Number", "self: Number"},
                {"variable count", "type: int32_t"}});
}

// LC-2: a type parameter keeps no regions of its own, so each use of it stands
// for the same ones; two parameters stay apart.
GTI_UNIT_TEST(region_scheme_type_parameter_link) {
  int failures = check(
      R"(
class Box<T> {
  mut T item;
public:
  Box(T item) : item(item) {}
  void set(T value) mut { this.item = value; }
  T& get() { return this.item; }
};
class Shelf<U> : public Box<U> {
public:
  Shelf(U item) : Box<U>(item) {}
};
struct Two<T, U> { T a; U b; };
int main() { return 0; }
)",
      {{"class Box", "types: T covariant"},
       {"class Box", "field item: T"},
       {"function Box::set", "receiver: mut Box<T>&<'this>"},
       {"function Box::set", "call: (T) -> void"},
       {"function Box::get", "call: () -> T&<'this>"},
       {"class Shelf", "base 0: Box<U>"},
       {"class Two", "field b: U"}});
  // Applying the scheme gives one substituted type to every use.
  const bool analyzed = analyze(
      "struct Pair<T> { T a; T b; };\nstruct Two<T, U> { T a; U b; };\n"
      "int main() { return 0; }\n",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto fields = [&](const char *name, std::size_t arguments) {
          const RegionScheme &scheme = semantics.regionScheme(*ownerNamed(
              owners, SchemeOwner::Kind::Class, name, semantics.model()));
          RegionSubstitution use;
          for (std::size_t index = 0; index < arguments; ++index)
            use.types.emplace(
                scheme.typeParameters[index].id,
                semantics.freshRegionType(SemanticType::StringView, fresh)
                    .types.front());
          return semantics
              .substituteRegionTypes(
                  {scheme.members[0].type, scheme.members[1].type}, use, {},
                  fresh)
              .types;
        };
        const auto linked = fields("Pair", 1);
        const auto separate = fields("Two", 2);
        if (linked[0].regions.size() != 1 ||
            linked[0].regions != linked[1].regions ||
            separate[0].regions == separate[1].regions) {
          ++failures;
          std::cerr << "a type parameter's uses are not linked\n";
        }
      });
  return failures + !analyzed;
}

// LC-4, each rule beside its nearest opposite. No std type is involved.
GTI_UNIT_TEST(region_scheme_variance) {
  return check(
      R"(
struct Value<T> { mut T v; };
struct ReadOnly<T> { T& r; ReadOnly(T& r) : r(r) {} };
struct Mutable<T> { mut T& r; Mutable(mut T& r) : r(r) {} };
struct MutableHolder<T> {
  Mutable<T> in;
  MutableHolder(mut T& in) : in(Mutable<T>(in)) {}
};
struct ConstPointer<T> { const T* p = nullptr; };
struct Pointer<T> { T* p = nullptr; };
struct Phantom<T> { int n; };
struct PhantomAndValue<T> { Phantom<T> p; T v; };
enum class Payload<T> { some(T value) };
struct MixedText { std::string_view& r; MixedText(std::string_view& r) : r(r) {} };
struct MixedMutable {
  mut std::string_view& r;
  MixedMutable(mut std::string_view& r) : r(r) {}
};
class Plain<T> { T v; public: Plain(T v) : v(v) {} void put(T t) {} };
class Virtual<T> { T v; public: Virtual(T v) : v(v) {} virtual void put(T t) {} };
int main() { return 0; }
)",
      {{"class Value", "types: T covariant"},
       {"class ReadOnly", "types: T covariant"},
       {"class ReadOnly", "regions: '1 elided covariant"},
       {"class Mutable", "types: T invariant"},
       {"class Mutable", "regions: '1 elided covariant"},
       {"class MutableHolder", "types: T invariant"},
       {"class ConstPointer", "types: T covariant"},
       {"class Pointer", "types: T invariant"},
       {"class Phantom", "types: T unused not held"},
       // A slot no field uses allows no change, wherever it is applied.
       {"class PhantomAndValue", "types: T invariant"},
       {"enum Payload", "types: T covariant"},
       {"class MixedText", "regions: '1 elided covariant, '2 elided covariant"},
       {"class MixedMutable",
        "regions: '1 elided covariant, '2 elided invariant"},
       {"class Plain", "types: T covariant"},
       // An override can store what a caller passes through this class.
       {"class Virtual", "types: T invariant"}});
}

// What a function stores through a pointer that can be written has to fit the
// caller's object exactly; one that only reads can take a longer-lived object.
// The two parameters of `keep` have slots of their own, so a store between them
// is a relation its callers see.
GTI_UNIT_TEST(region_scheme_pointer_parameters) {
  return check(
      R"(
import std.functional;
struct Slot { mut std::string_view label; Slot(std::string_view label) : label(label) {} };
void keep(mut Slot* target, std::string_view text) { unsafe { *target = Slot(text); } }
void look(const Slot* target, std::string_view text) {}
struct Writes { Slot* target = nullptr; };
struct Reads { const Slot* target = nullptr; };
struct Nested { const Slot** target = nullptr; };
struct PassesWritable<T> {
  std::function_ref<void(T*)> f;
  PassesWritable(std::function_ref<void(T*)> f) : f(f) {}
};
struct PassesReadOnly<T> {
  std::function_ref<void(const T*)> f;
  PassesReadOnly(std::function_ref<void(const T*)> f) : f(f) {}
};
struct ReturnsWritable<T> {
  std::function_ref<T*()> f;
  ReturnsWritable(std::function_ref<T*()> f) : f(f) {}
};
int main() { return 0; }
)",
      {{"function keep", "call: (Slot<'1>*, string_view<'2>) -> void"},
       {"function look", "call: (Slot<'1> const*, string_view<'2>) -> void"},
       {"class Writes", "regions: '1 elided invariant"},
       {"class Reads", "regions: '1 elided covariant"},
       {"class Nested", "regions: '1 elided invariant"},
       {"class PassesWritable", "types: T invariant not held"},
       {"class PassesReadOnly", "types: T contravariant not held"},
       {"class ReturnsWritable", "types: T invariant not held"}});
}

GTI_UNIT_TEST(region_scheme_library_variance) {
  return check(
      R"(
import std.functional;
import std.memory;
struct Call<T, R> {
  std::function_ref<R(T)> f;
  Call(std::function_ref<R(T)> f) : f(f) {}
};
struct Stored<T, R> { std::function<R(T)> f; };
struct Owner<T> { std::unique_ptr<T> p; };
struct Cell<T> { std::ref_cell<T> c; };
int main() { return 0; }
)",
      {{"class Call", "types: T contravariant not held, R covariant not held"},
       {"class Call", "regions: '1 elided covariant"},
       {"class Stored", "types: T invariant not held, R invariant not held"},
       {"class Owner", "types: T covariant"},
       {"class Cell", "types: T invariant"}});
}

// A recursive occurrence shares the declaration's unwritten slots whatever its
// type arguments, so growing arguments end after one step.
GTI_UNIT_TEST(region_scheme_recursion) {
  return check(
      R"(
struct Two<T> { T a; T b; };
struct Chain<T> {
  T item;
  int& own;
  const Chain<T>* next = nullptr;
  Chain(T item, int& own) : item(item), own(own) {}
};
struct Growing<T> {
  T item;
  int& own;
  const Growing<Two<T>>* next = nullptr;
  Growing(T item, int& own) : item(item), own(own) {}
};
struct Left<T> { const T* t = nullptr; const Right<T>* right = nullptr; };
struct Right<T> {
  const Left<T>* left = nullptr;
  int& own;
  Right(int& own) : own(own) {}
};
struct LeftMutable<T> { mut T& t; const RightMutable<T>* right = nullptr;
  LeftMutable(mut T& t) : t(t) {} };
struct RightMutable<T> { const LeftMutable<T>* left = nullptr; T v; };
struct Unused<T> { const Unused<T>* next = nullptr; };
int main() { return 0; }
)",
      {{"class Chain", "self: Chain<T, '1>"},
       {"class Chain", "field next: Chain<T, '1> const*"},
       {"class Chain", "types: T covariant"},
       {"class Growing", "self: Growing<T, '1>"},
       {"class Growing", "field next: Growing<Two<T>, '1> const*"},
       {"class Growing", "types: T covariant"},
       {"class Left", "self: Left<T, '1>"},
       {"class Left", "field right: Right<T, '1> const*"},
       {"class Left", "types: T covariant"},
       {"class Right", "types: T covariant"},
       {"class Right", "self: Right<T, '1>"},
       {"class RightMutable", "types: T invariant"},
       {"class Unused", "types: T invariant not held"}});
}

GTI_UNIT_TEST(region_scheme_aliases) {
  return check(
      R"(
struct Loan<lifetime a> { int&<a> r; Loan(int&<a> r) : r(r) {} };
struct Pair<T> { T a; T b; };
using Text = std::string_view;
using Texts = Pair<Text>;
using Named<lifetime q> = Loan<q>;
class Owner<T> {
public:
  using Item = T;
  using Row = Pair<T>;
  Item first(Row& row) { return row.a; }
};
struct Uses { Text one; Texts two; Owner<Text>::Row row; };
Named<z> same<lifetime z>(Named<z> v) { return v; }
Named<_> make(int& x) { return Loan(x); }
struct Defaulted<T, U = Pair<T>> { T t; U u; };
struct UsesDefault { Defaulted<Text> d; };
int main() { return 0; }
)",
      {{"class Uses", "field one: string_view<'1>"},
       {"class Uses", "field two: Pair<string_view<'2>>"},
       {"class Uses", "field row: Pair<string_view<'3>>"},
       {"function Owner::first", "call: (Pair<T>&<'2>) -> T"},
       {"function same", "call: (Loan<'z>) -> Loan<'z>"},
       {"function make", "call: (int32_t&<'1>) -> Loan<'1>"},
       // The default repeats the argument, so it repeats its regions.
       {"class UsesDefault",
        "field d: Defaulted<string_view<'1>, Pair<string_view<'1>>>"}});
}

GTI_UNIT_TEST(region_scheme_elision_and_bounds) {
  return check(
      R"(
int& first(int& a) { return a; }
std::string_view greeting() { return "x"; }
int&<a> choose<lifetime a, lifetime b>(int&<a> x, int&<b> y)
    requires outlives<b, a> { return x; }
void store(mut std::vector<std::string_view>& list, std::string_view text) {
  list.push_back(text);
}
T copy<T>(T& value) { return value; }
void each<Args...>(Args&... args) {}
async int job(std::string_view text, int& n) { return n; }
class View {
  std::string_view text;
public:
  View(std::string_view text) : text(text) {}
  std::string_view get(std::string_view other) { return this.text; }
  std::string_view take() && { return this.text; }
  static std::string_view pick(std::string_view a) { return a; }
};
int main() { return 0; }
)",
      {{"function first", "call: (int32_t&<'1>) -> int32_t&<'1>"},
       {"function greeting", "call: () -> string_view<'static>"},
       {"function choose", "outlives: 'b: 'a"},
       {"function store",
        "call: (mut std::vector<string_view<'2>>&<'1>, string_view<'3>) -> "
        "void"},
       // Only the reference's own content is implied, never the store.
       {"function store", "outlives: '2: '1"},
       {"function copy", "outlives: T: '1"},
       {"function each", "call: (Args&<'1>...) -> void"},
       {"function job",
        "call: (string_view<'1>, int32_t&<'2>) -> std::task<int32_t, '3>"},
       {"function job", "outlives: '1: '3, '2: '3"},
       {"function View::get", "call: (string_view<'3>) -> string_view<'this>"},
       {"function View::take", "receiver: View<'1>"},
       {"function View::take", "call: () -> string_view<'1>"},
       {"function View::pick", "call: (string_view<'2>) -> string_view<'2>"}});
}

GTI_UNIT_TEST(region_scheme_callables) {
  return check(
      R"(
import std.functional;
void run(std::function_ref<int&(int&)> f) {}
void both(std::function_ref<std::string_view(std::string_view,
                                             std::string_view)> f) {}
void none(std::function_ref<std::string_view()> f) {}
int main() {
  std::string_view held = "x";
  auto f = [held](std::string_view other) -> std::string_view { return held; };
  return 0;
}
)",
      {{"function run",
        "call: (std::function_ref<for<'1> int32_t&<'1>(int32_t&<'1>), '2>) -> "
        "void"},
       {"function both",
        "call: (std::function_ref<for<'1, '2, '3 where '1: '3, '2: '3> "
        "string_view<'3>(string_view<'1>, string_view<'2>), '4>) -> void"},
       {"function none",
        "call: (std::function_ref<string_view<'static>(), '1>) -> void"},
       // The closure's type says that a result can be what it captured.
       {"lambda at line 9",
        "receiver: [string_view<'1>] for<'5, '6 where '6: '5, '1: '5> "
        "string_view<'5>(string_view<'6>)&<'this>"},
       {"lambda at line 9", "capture held: string_view<'1>"}});
}

// A task given to a group must borrow nothing, and its scheme says so.
GTI_UNIT_TEST(region_scheme_unborrowed_parameters) {
  std::string printed;
  if (!analyze(
          "import std.async;\nint main() { return 0; }\n",
          [&](SemanticVisitor &semantics, const FrontendResult &) {
            for (const SchemeOwner &owner : semantics.regionSchemeOwners())
              if (owner.kind == SchemeOwner::Kind::Function &&
                  semantics.model().findFunction(owner.id)->qualifiedName ==
                      "std::async::task_group::spawn")
                printed = printRegionScheme(semantics.regionScheme(owner),
                                            semantics.model());
          }))
    return 1;
  const bool stated = printed.find("'2: 'static") != std::string::npos &&
                      printed.find("T: 'static") != std::string::npos;
  if (!stated)
    std::cerr << printed;
  return !stated;
}

// Arguments can select a definition with slots of its own. One region among
// them fills such a slot. With several, no answer would be the same for every
// use of the type, so there is none.
GTI_UNIT_TEST(region_scheme_specializations) {
  const std::string source = R"(
struct Two<T, U> { T a; U b; };
struct Slot<T, U> { U value; };
struct Slot<void, U> {
  std::string_view text;
  Slot(std::string_view text) : text(text) {}
};
struct Exact<T> { T value; };
struct Exact<T&> { T& value; Exact(T& value) : value(value) {} };
struct Use<T> { Exact<T> exact; Slot<T, T> open; };
int main() { return 0; }
)";
  int failures = 0;
  failures += !analyze(source, [&](SemanticVisitor &semantics,
                                   const FrontendResult &program) {
    const auto owners =
        semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
    const RegionScheme *use = nullptr;
    const RegionScheme *two = nullptr;
    for (const SchemeOwner &owner : owners) {
      if (owner.kind != SchemeOwner::Kind::Class)
        continue;
      const auto &name =
          semantics.model().findClassType(owner.id)->qualifiedName;
      const RegionScheme &scheme = semantics.regionScheme(owner);
      if (scheme.incomplete) {
        ++failures;
        std::cerr << name << ": " << *scheme.incomplete << '\n';
      } else if (name == "Use") {
        use = &scheme;
      } else if (name == "Two") {
        two = &scheme;
      }
    }
    if (use == nullptr || two == nullptr) {
      ++failures;
      return;
    }
    const auto reference = [](SchemeRegion region) {
      RegionType type;
      type.erased =
          SemanticType::referenceTo(SemanticType::Int32, AccessMode::ReadOnly);
      type.regions = {region};
      type.arguments.push_back({.erased = SemanticType::Int32});
      return type;
    };
    SchemeRegion next = 100;
    const RegionSource fresh = [&] { return next++; };
    const auto member = [&](const RegionType &type, RegionType argument) {
      RegionSubstitution substitution;
      substitution.types.emplace(use->typeParameters.front().id,
                                 std::move(argument));
      return semantics.substituteRegionTypes({type}, substitution, {}, fresh);
    };
    const RegionTypes one = member(use->members[0].type, reference(40));
    if (one.incomplete ||
        one.types.front().regions != std::vector<SchemeRegion>{40}) {
      ++failures;
      std::cerr << "the reference specialization lost its argument's region: "
                << one.incomplete.value_or("") << '\n';
    }
    // `Slot<void, U>` is chosen only once the first argument is known.
    const SemanticType &open = use->members[1].type.erased;
    RegionType late = use->members[1].type;
    late.arguments[0] = {.erased = SemanticType::Void};
    late.erased = SemanticType::classType(
        open.classId, {SemanticType::Void, open.arguments[1]});
    RegionSubstitution both;
    both.types.emplace(two->typeParameters[0].id, reference(41));
    both.types.emplace(two->typeParameters[1].id, reference(42));
    const RegionTypes pair =
        semantics.substituteRegionTypes({*two->receiver}, both, {}, fresh);
    if (pair.incomplete) {
      ++failures;
      std::cerr << *pair.incomplete << '\n';
      return;
    }
    const RegionTypes text = member(late, pair.types.front());
    if (!text.incomplete) {
      ++failures;
      std::cerr << "one of two regions was chosen for a specialization\n";
    }
  });
  return failures;
}

// Two accesses to one field have to agree about its borrow: `set` stores what a
// later `get` reads. The field's own slot can hold either argument's borrow.
GTI_UNIT_TEST(region_scheme_specialization_with_two_suppliers) {
  int failures = 0;
  failures += !analyze(
      R"(
struct Duo<T, U> { T first; U second; Duo(T a, U b) : first(a), second(b) {} };
struct Duo<T&, U&> {
  mut std::string_view text;
  Duo(std::string_view text) : text(text) {}
};
struct G<T, U> {
  mut Duo<T, U> open;
  G(Duo<T, U> open) : open(open) {}
};
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const RegionScheme &scheme = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Class, "G", semantics.model()));
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        const auto field = [&](const SemanticType &first,
                               const SemanticType &second) {
          RegionSubstitution use;
          use.types.emplace(
              scheme.typeParameters[0].id,
              semantics.freshRegionType(first, fresh).types.front());
          use.types.emplace(
              scheme.typeParameters[1].id,
              semantics.freshRegionType(second, fresh).types.front());
          return semantics.substituteRegionTypes({scheme.members[0].type}, use,
                                                 {}, fresh);
        };
        const SemanticType reference = SemanticType::referenceTo(
            SemanticType::Int32, AccessMode::ReadOnly);
        const RegionTypes both = field(reference, reference);
        if (!both.incomplete ||
            both.incomplete->find("several of them") == std::string::npos) {
          ++failures;
          std::cerr << "the field's borrow was chosen without a rule\n";
        }
        // The primary definition has nothing of its own to choose.
        if (field(reference, SemanticType::Int32).incomplete) {
          ++failures;
          std::cerr << "the primary definition is incomplete\n";
        }
      });
  return failures;
}

// Binding names regions; it does not check a value. Where the two types say
// different things about one place, the caller is told.
GTI_UNIT_TEST(region_scheme_binding_reports_disagreements) {
  int failures = 0;
  failures += !analyze(
      R"(
struct Pair<T, U> { T a; U b; };
void twice<T>(Pair<T, T> value) {}
void apart<T, U>(Pair<T, U> value) {}
void fixed(Pair<int&<static>, int> value) {}
void named<lifetime a>(Pair<int&<a>, int&<a>> value) {}
void views(Pair<std::string_view, std::string_view> value) {}
void references(Pair<int&, int&> value) {}
void one(Pair<int&, int> value) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto parameter = [&](const char *name) {
          return semantics
              .regionScheme(*ownerNamed(owners, SchemeOwner::Kind::Function,
                                        name, semantics.model()))
              .parameters.front();
        };
        using Pairs = std::vector<std::pair<SchemeRegion, SchemeRegion>>;
        const auto expect = [&](const char *open, const char *actual,
                                const Pairs &differing) {
          RegionSubstitution substitution;
          RegionBindingRemainder remainder;
          if (!bindRegionType(parameter(open), parameter(actual), substitution,
                              remainder) ||
              remainder.differing != differing) {
            ++failures;
            std::cerr << "binding '" << open << "' to '" << actual << "' left "
                      << remainder.differing.size() << " pairs\n";
          }
        };
        expect("twice", "views", {{1, 2}});
        expect("twice", "references", {{1, 2}});
        expect("named", "references", {{1, 2}});
        expect("apart", "views", {});
        expect("fixed", "one", {{staticSchemeRegion, 1}});
        expect("fixed", "fixed", {});
        // One parameter cannot be two types.
        RegionSubstitution substitution;
        RegionBindingRemainder remainder;
        if (bindRegionType(parameter("twice"), parameter("one"), substitution,
                           remainder)) {
          ++failures;
          std::cerr << "a parameter was bound to two types\n";
        }
      });
  return failures;
}

// A call gets the signature's regions and what it requires of them together.
GTI_UNIT_TEST(region_scheme_signature_calls) {
  int failures = 0;
  failures += !analyze(
      R"(
import std.functional;
void both(std::function_ref<std::string_view(std::string_view,
                                             std::string_view)> f) {}
void hold<R, Args...>(std::function_ref<R(Args...)> f) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const RegionType callable =
            semantics
                .regionScheme(*ownerNamed(owners, SchemeOwner::Kind::Function,
                                          "both", semantics.model()))
                .parameters.front();
        SchemeRegion next = 100;
        std::vector<SchemeOutlives> required;
        const RegionType call = instantiateSignature(
            callable.arguments.front(), [&](SchemeRegion) { return next++; },
            required);
        const auto region = [&](std::size_t index) {
          return call.arguments[index].regions.front();
        };
        if (!call.binder.empty() || next != 103 || required.size() != 2 ||
            std::ranges::find(required, SchemeOutlives{region(1), region(0)}) ==
                required.end() ||
            std::ranges::find(required, SchemeOutlives{region(2), region(0)}) ==
                required.end()) {
          ++failures;
          std::cerr << "a call lost what its signature requires\n";
        }
        // Binding `R(Args...)` takes a signature apart and says so.
        const RegionScheme &holder = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Function, "hold", semantics.model()));
        RegionSubstitution substitution;
        RegionBindingRemainder remainder;
        if (!bindRegionType(holder.parameters.front(), callable, substitution,
                            remainder) ||
            remainder.bounds.size() != 2 || !remainder.differing.empty()) {
          ++failures;
          std::cerr << "a binding lost what a signature requires\n";
        }
      });
  return failures;
}

// A lambda that only an instance checks still says which captures it borrows.
GTI_UNIT_TEST(region_scheme_instance_lambdas) {
  int failures = 0;
  std::size_t borrowing = 0;
  std::size_t copying = 0;
  failures += !analyze(
      R"(
struct Marked {
  int mark;
  Marked(int mark) : mark(mark) {}
  int marked() { return this.mark; }
};
concept HasMark<T> = requires(T& value) { { value.marked() } -> int; };
int run<T>(T input) {
  int near = 1;
  if constexpr (HasMark<T>) {
    auto borrows = [&near]() -> int { return near; };
    return borrows();
  } else {
    auto copies = [near]() -> int { return near; };
    auto same = [](x) { return x; };
    [[discard]] same(input);
    return copies();
  }
  return 0;
}
int main() {
  Marked marked{1};
  return run(marked) + run(2);
}
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        SchemeRegion next = 1;
        for (const HirLambda &lambda : program.hir.lambdaInstances()) {
          const SchemeRegion before = next;
          const RegionTypes type =
              semantics.freshRegionType(lambda.type, [&] { return next++; });
          if (type.incomplete) {
            ++failures;
            std::cerr << *type.incomplete << '\n';
          } else if (lambda.type.lambdaCaptureTypes().empty()) {
            continue;
          } else if (next == before) {
            ++copying;
          } else {
            ++borrowing;
          }
        }
      },
      FrontendPhase::Hir);
  if (borrowing != 1 || copying != 1) {
    ++failures;
    std::cerr << borrowing << " borrowing and " << copying
              << " copying lambdas\n";
  }
  return failures;
}

GTI_UNIT_TEST(region_scheme_destructors) {
  return check(
      R"(
class Watch {
  int& r;
public:
  Watch(int& r) : r(r) {}
  ~Watch() {}
};
class Quiet {
  int& r;
public:
  Quiet(int& r) : r(r) {}
};
int main() { return 0; }
)",
      {{"class Watch", "destructor: written"},
       {"destructor Watch", "receiver: Watch<'1>"},
       {"class Quiet", "self: Quiet<'1>"}});
}

// A scheme is a fact about the declaration: asking twice, or in another order,
// gives the same answer.
GTI_UNIT_TEST(region_scheme_queries_are_stable) {
  const std::string source = R"(
struct A<T> { const B<T>* b = nullptr; T v; };
struct B<T> { const A<T>* a = nullptr; int& r; B(int& r) : r(r) {} };
int& f(int& a) { return a; }
int main() { return 0; }
)";
  std::string forward;
  std::string backward;
  const auto print = [&](bool reverse, std::string &out) {
    return analyze(source, [&](SemanticVisitor &semantics,
                               const FrontendResult &program) {
      auto owners =
          semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
      if (reverse)
        for (auto owner = owners.rbegin(); owner != owners.rend(); ++owner)
          (void)semantics.regionScheme(*owner);
      for (const SchemeOwner &owner : owners)
        out +=
            printRegionScheme(semantics.regionScheme(owner), semantics.model());
    });
  };
  if (!print(false, forward) || !print(true, backward))
    return 1;
  if (forward != backward)
    std::cerr << forward << "\n---\n" << backward;
  return forward != backward;
}
