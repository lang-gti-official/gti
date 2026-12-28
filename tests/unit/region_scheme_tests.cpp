// RFC 0021 lifetime schemes: what a declaration's written types say about
// lifetimes, checked through the text `gti-test --region-schemes` prints.
#include "gti/frontend.h"
#include "gti/hir.h"
#include "gti/region_scheme_printer.h"
#include "gti/semantic_analyzer.h"
#include "region_choice.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <set>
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
  // An error can leave a type that has no regions and looks right.
  for (const auto &diagnostic : result.diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error) {
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
      inspected = false;
    }
  return inspected;
}

// Each expectation is a declaration's heading and one line of its scheme.
int check(const std::string &source,
          std::initializer_list<std::pair<const char *, const char *>> lines) {
  std::string printed;
  int failures = 0;
  if (!analyze(source, [&](SemanticVisitor &semantics,
                           const FrontendResult &program) {
        for (const SchemeOwner &owner :
             semantics.regionSchemeOwners(program.sourceGraph.entryUnit())) {
          const RegionScheme &scheme = semantics.regionScheme(owner);
          const std::string text = printRegionScheme(scheme, semantics.model());
          printed += "\n" + text;
          for (const std::string &problem : gti_test::judgeRegionChoice(
                   scheme, semantics, semantics.model())) {
            ++failures;
            std::cerr << text << "wrong region: " << problem << '\n';
          }
        }
      }))
    return 1;
  for (const auto &[heading, line] : lines) {
    // Overloads and generated members share a heading.
    std::string blocks;
    const std::string title = "\n" + std::string(heading) + "\n";
    for (auto start = printed.find(title); start != std::string::npos;
         start = printed.find(title, start + 1))
      blocks += printed.substr(start, printed.find("\n\n", start + 1) - start);
    if ((blocks + "\n").find("\n  " + std::string(line) + "\n") ==
        std::string::npos) {
      ++failures;
      std::cerr << heading << " lacks: " << line << blocks << '\n';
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

// A class that holds a container keeps its elements as a field would. Only the
// owner of the storage is declared, so all of this follows from it.
GTI_UNIT_TEST(region_scheme_owned_storage) {
  return check(
      R"(
import std.vector;
import std.deque;
import std.list;
import std.memory;
import std.map;
import std.mutex;
import std.ref_cell;
import std.span;
import std.unordered_map;
class Vector<std::vector_element T> { std::vector<T> v; public: Vector(std::vector<T> v) : v(std::move(v)) {} };
class Deque<std::vector_element T> { std::deque<T> v; public: Deque(std::deque<T> v) : v(std::move(v)) {} };
class List<std::vector_element T> { std::list<T> v; public: List(std::list<T> v) : v(std::move(v)) {} };
class Map<K, std::vector_element T> { std::map<K, T> v; public: Map(std::map<K, T> v) : v(std::move(v)) {} };
class Hashed<K, std::storage_element T> { std::unordered_map<K, T> v; public: Hashed(std::unordered_map<K, T> v) : v(std::move(v)) {} };
class HashedWritten<K, std::storage_element T> { mut std::unordered_map<K, T>& v; public: HashedWritten(mut std::unordered_map<K, T>& v) : v(v) {} };
class Nested<std::vector_element T> { std::vector<std::vector<T>> v; public: Nested() {} };
class Shared<std::vector_element T> { std::vector<T>& v; public: Shared(std::vector<T>& v) : v(v) {} };
class Written<std::vector_element T> { mut std::vector<T>& v; public: Written(mut std::vector<T>& v) : v(v) {} };
class Reads<std::vector_element T> { std::vector<T>::const_iterator v; public: Reads(std::vector<T>::const_iterator v) : v(v) {} };
class Writes<std::vector_element T> { std::vector<T>::iterator v; public: Writes(std::vector<T>::iterator v) : v(std::move(v)) {} };
class Span<std::vector_element T> { std::mutable_span<T> v; public: Span(std::mutable_span<T> v) : v(std::move(v)) {} };
class CellIn<std::vector_element T> { std::vector<std::ref_cell<T>> v; public: CellIn() {} };
class CellOf<std::vector_element T> { std::ref_cell<std::vector<T>> v; public: CellOf(std::ref_cell<std::vector<T>> v) : v(std::move(v)) {} };
class MutexOf<std::vector_element T> { std::mutex<std::vector<T>>& v; public: MutexOf(std::mutex<std::vector<T>>& v) : v(v) {} };
class raw_buffer<T> { mut T* objects = nullptr; public: raw_buffer() {} };
int main() { return 0; }
)",
      {{"class Vector", "types: T covariant"},
       {"class Deque", "types: T covariant"},
       {"class List", "types: T covariant"},
       {"class Map", "types: K covariant, T covariant"},
       {"class Hashed", "types: K covariant, T covariant"},
       {"class HashedWritten", "types: K invariant, T invariant"},
       {"class Nested", "types: T covariant"},
       {"class Shared", "types: T covariant"},
       {"class Written", "types: T invariant"},
       {"class Reads", "types: T covariant"},
       {"class Writes", "types: T invariant"},
       {"class Span", "types: T invariant"},
       {"class CellIn", "types: T invariant"},
       {"class CellOf", "types: T invariant"},
       {"class MutexOf", "types: T invariant"},
       // The name alone declares nothing.
       {"class raw_buffer", "types: T invariant"}});
}

// A class without storage puts no limit on what it names, so another use
// decides. It does where the class itself may not change.
GTI_UNIT_TEST(region_scheme_empty_classes) {
  return check(
      R"(
import std.functional;
import std.map;
import std.memory;
import std.meta;
import std.ref_cell;
import std.set;
import std.unordered_map;
import std.unordered_set;
class Own<T> { public: Own() {} bool operator()(T& a, T& b) { return true; } };
class Sized<T> { int size = 0; public: Sized() {} };
class Virtual<T> { public: Virtual() {} virtual int f() { return 0; } };
class Derived<T> : public Own<T> { public: Derived() : Own<T>() {} };
class Token<lifetime brand> { public: Token() {} };
class Mixed<T, lifetime brand> { public: Mixed() {} };
namespace demo { class Special<T> { public: Special() {} }; }
class demo::Special<int> { public: int v = 0; Special() {} };
class ByLess<std::totally_ordered T> { T v; std::less<T> c{}; public: ByLess(T v) : v(v) {} };
class ByOwn<T> { T v; Own<T> c{}; public: ByOwn(T v) : v(v) {} };
class ByNested<T> { T v; Own<Own<T>> c{}; public: ByNested(T v) : v(v) {} };
class BySized<T> { T v; Sized<T> c{}; public: BySized(T v) : v(v) {} };
class ByVirtual<T> { T v; Virtual<T> c{}; public: ByVirtual(T v) : v(v) {} };
class ByDerived<T> { T v; Derived<T> c{}; public: ByDerived(T v) : v(v) {} };
class BySpecial<T> { T v; demo::Special<T> c{}; public: BySpecial(T v) : v(v) {} };
class ByToken<lifetime a> { int&<a> v; Token<a> c{}; public: ByToken(int&<a> v) : v(v) {} };
class Names<T> { public: using key = T; Names() {} };
class ByAlias<T> { Names<T>::key v; public: ByAlias(T v) : v(v) {} };
class ByField<T> { std::meta::field_type<T, 0> v; public: ByField(std::meta::field_type<T, 0> v) : v(v) {} };
class ByFieldToo<T> { T k; Own<T> c{}; std::meta::field_type<T, 0> v; public: ByFieldToo(T k, std::meta::field_type<T, 0> v) : k(k), v(v) {} };
class Alone<std::totally_ordered T> { std::less<T> c{}; public: Alone() {} };
class Read<std::totally_ordered T> { T v; std::less<T>& c; public: Read(T v, std::less<T>& c) : v(v), c(c) {} };
class Written<std::totally_ordered T> { T v; mut std::less<T>& c; public: Written(T v, mut std::less<T>& c) : v(v), c(c) {} };
class Cell<T> { T v; std::ref_cell<Own<T>> c; public: Cell(T v, std::ref_cell<Own<T>> c) : v(v), c(std::move(c)) {} };
class Returns<std::totally_ordered T> { T v; std::function<std::less<T>()> c; public: Returns(T v, std::function<std::less<T>()> c) : v(v), c(std::move(c)) {} };
class Takes<std::totally_ordered T> { T v; std::function<void(std::less<T>)> c; public: Takes(T v, std::function<void(std::less<T>)> c) : v(v), c(std::move(c)) {} };
class RefReturns<std::totally_ordered T> { T v; std::function_ref<std::less<T>()> c; public: RefReturns(T v, std::function_ref<std::less<T>()> c) : v(v), c(c) {} };
class RefTakes<std::totally_ordered T> { T v; std::function_ref<void(std::less<T>)> c; public: RefTakes(T v, std::function_ref<void(std::less<T>)> c) : v(v), c(c) {} };
class Set<std::totally_ordered T> { std::set<T> v; public: Set(std::set<T> v) : v(std::move(v)) {} };
class HashedSet<std::hashable T> { std::unordered_set<T> v; public: HashedSet(std::unordered_set<T> v) : v(std::move(v)) {} };
class SharedMap<std::totally_ordered K, T> { std::map<K, T>& v; public: SharedMap(std::map<K, T>& v) : v(v) {} };
class WrittenMap<std::totally_ordered K, T> { mut std::map<K, T>& v; public: WrittenMap(mut std::map<K, T>& v) : v(v) {} };
int main() { return 0; }
)",
      {{"class Own", "stores: nothing"},
       {"class Token", "stores: nothing"},
       {"class ByLess", "types: T covariant"},
       {"class ByOwn", "types: T covariant"},
       {"class ByNested", "types: T covariant"},
       {"class BySized", "types: T invariant"},
       {"class ByVirtual", "types: T invariant"},
       {"class ByDerived", "types: T invariant"},
       {"class BySpecial", "types: T invariant"},
       {"class ByToken", "regions: 'a invariant"},
       {"class ByAlias", "types: T covariant"},
       {"class ByField", "types: T invariant"},
       {"class ByFieldToo", "types: T invariant"},
       {"class Alone", "types: T unused not held"},
       {"class Read", "types: T covariant"},
       {"class Written", "types: T invariant"},
       {"class Cell", "types: T invariant"},
       {"class Returns", "types: T invariant"},
       {"class Takes", "types: T invariant"},
       {"class RefReturns", "types: T invariant"},
       {"class RefTakes", "types: T invariant"},
       {"class Set", "types: T covariant"},
       {"class HashedSet", "types: T covariant"},
       {"class SharedMap", "types: K covariant, T covariant"},
       {"class WrittenMap", "types: K invariant, T invariant"}});
}

// Storage without a field: a virtual table, what the compiler keeps, and a type
// that the compiler replaces by another one.
GTI_UNIT_TEST(region_scheme_storage_without_fields) {
  int failures = 0;
  failures += !analyze(
      R"(
import std.async;
import std.functional;
import std.memory;
import std.meta;
import std.ref_cell;
import std.thread;
class Virtual<T> { public: Virtual() {} virtual int f() { return 0; } };
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        std::size_t virtuals = 0, owned = 0, computed = 0;
        for (const SourceUnit &unit : program.sourceGraph.sourceUnits())
          for (const SchemeOwner &owner :
               semantics.regionSchemeOwners(unit.id)) {
            if (owner.kind != SchemeOwner::Kind::Class)
              continue;
            const ClassTypeInfo &info =
                *semantics.model().findClassType(owner.id);
            const bool replaced =
                info.qualifiedName == "std::meta::field_type" ||
                info.qualifiedName == "std::meta::callable_return_type";
            const bool compiler =
                info.compilerCapability != CompilerCapabilityTypeKind::None;
            virtuals += info.polymorphic;
            owned += compiler;
            computed += replaced;
            if ((info.polymorphic || compiler || replaced) &&
                semantics.regionScheme(owner).storesNothing) {
              ++failures;
              std::cerr << info.qualifiedName
                        << " counts as a class without storage\n";
            }
          }
        if (virtuals == 0 || owned == 0 || computed == 0) {
          ++failures;
          std::cerr << "nothing to look at: " << virtuals << ' ' << owned << ' '
                    << computed << '\n';
        }
      });
  return failures;
}

// Test the operation itself before using it in a fixed point. An operation
// that forgets an earlier constraint could otherwise run forever.
GTI_UNIT_TEST(region_algebra_variance_join) {
  using V = lang::RegionVariance;
  constexpr V values[]{V::Unused, V::Covariant, V::Contravariant, V::Invariant};
  // Each direction is an independent constraint, so a join retains both.
  for (unsigned left = 0; left != 4; ++left)
    for (unsigned right = 0; right != 4; ++right)
      if (lang::joinRegionVariance(values[left], values[right]) !=
          values[left | right]) {
        std::cerr << "incorrect variance join of " << left << " and " << right
                  << '\n';
        return 1;
      }
  return 0;
}

// A parameter that fields use in opposite directions allows no change, in
// whatever order the fields come and however deep the uses are.
GTI_UNIT_TEST(region_scheme_joined_variance) {
  return check(
      R"(
import std.functional;
struct Takes<T> {
  std::function_ref<void(T)> f;
  Takes(std::function_ref<void(T)> f) : f(f) {}
};
struct ValueThenTakes<T> {
  T v;
  std::function_ref<void(T)> f;
  ValueThenTakes(T v, std::function_ref<void(T)> f) : v(v), f(f) {}
};
struct TakesThenValue<T> {
  std::function_ref<void(T)> f;
  T v;
  TakesThenValue(std::function_ref<void(T)> f, T v) : f(f), v(v) {}
};
struct TakesAndReturns<T> {
  std::function_ref<T(T)> f;
  TakesAndReturns(std::function_ref<T(T)> f) : f(f) {}
};
struct TakesTaker<T> {
  std::function_ref<void(std::function_ref<void(T)>)> f;
  TakesTaker(std::function_ref<void(std::function_ref<void(T)>)> f) : f(f) {}
};
struct Text<lifetime a> {
  std::function_ref<std::string_view<a>(std::string_view<a>)> f;
  Text(std::function_ref<std::string_view<a>(std::string_view<a>)> f) : f(f) {}
};
struct TakesText<lifetime a> {
  std::function_ref<void(std::string_view<a>)> f;
  TakesText(std::function_ref<void(std::string_view<a>)> f) : f(f) {}
};
int main() { return 0; }
)",
      {{"class Takes", "types: T contravariant not held"},
       {"class ValueThenTakes", "types: T invariant"},
       {"class TakesThenValue", "types: T invariant"},
       {"class TakesAndReturns", "types: T invariant not held"},
       {"class TakesTaker", "types: T covariant not held"},
       {"class Text", "regions: 'a invariant, '2 elided covariant"},
       {"class TakesText", "regions: 'a contravariant, '2 elided covariant"}});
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
import std.ref_cell;
struct Call<T, R> {
  std::function_ref<R(T)> f;
  Call(std::function_ref<R(T)> f) : f(f) {}
};
struct Stored<T, R> { std::function<R(T)> f; };
struct Owner<T> { std::unique_ptr<T> p; };
struct Cell<T> { std::ref_cell<T> c; };
struct Shared<T> { std::shared_ptr<T> p; };
int main() { return 0; }
)",
      {{"class Call", "types: T contravariant not held, R covariant not held"},
       {"class Call", "regions: '1 elided covariant"},
       {"class Stored", "types: T invariant not held, R invariant not held"},
       {"class Owner", "types: T covariant"},
       {"class Cell", "types: T invariant"},
       // It keeps a read-only view of the object.
       {"class Shared", "types: T covariant"}});
}

// A signature describes a call. An object that keeps something with a signature
// keeps none of the call's arguments or results, whatever holds the signature.
GTI_UNIT_TEST(region_scheme_signatures_keep_nothing) {
  int failures = check(
      R"(
struct Keep<F> { const F* callable = nullptr; };
struct Use<T, R> { Keep<R(T)> kept; T value; };
struct Only<T, R> { Keep<R(T)> kept; };
int main() { return 0; }
)",
      {{"class Keep", "types: F covariant"},
       {"class Use", "types: T invariant, R covariant not held"},
       {"class Only",
        "types: T contravariant not held, R covariant not held"}});
  std::size_t pointers = 0;
  failures += !analyze(
      "import std.functional;\nint main() { return 0; }\n",
      [&](SemanticVisitor &semantics, const FrontendResult &) {
        for (const SchemeOwner &owner : semantics.regionSchemeOwners()) {
          if (owner.kind != SchemeOwner::Kind::Class ||
              semantics.model().findClassType(owner.id)->qualifiedName !=
                  "gti_internal::function_pointer")
            continue;
          ++pointers;
          const auto &parameters = semantics.regionScheme(owner).typeParameters;
          if (parameters.size() != 1 || parameters.front().held ||
              parameters.front().variance != RegionVariance::Covariant) {
            ++failures;
            std::cerr << "a function pointer keeps what its type mentions\n";
          }
        }
      });
  return failures + (pointers == 0);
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

// Classes that hold each other share their unwritten slots. A callable's
// parameter holds nothing: a class named there has lifetimes of the call.
GTI_UNIT_TEST(region_scheme_callback_recursion) {
  return check(
      R"(
import std.functional;
import std.memory;
import std.vector;
class Registry {
  mut std::vector<std::function<void(mut Context&)>> later{};
public:
  Registry() {}
};
class Context {
  mut Registry& registry;
public:
  Context(mut Registry& registry) : registry(registry) {}
};
class Keeper {
  mut std::vector<std::function<void(mut Kept&)>> later{};
  mut std::vector<Kept> kept{};
public:
  Keeper() {}
};
class Kept {
  mut Keeper& keeper;
public:
  Kept(mut Keeper& keeper) : keeper(keeper) {}
};
class Giver {
  mut std::vector<std::function<Given()>> give{};
public:
  Giver() {}
};
class Given {
  mut Giver& giver;
public:
  Given(mut Giver& giver) : giver(giver) {}
};
using Callback = std::function<void(mut Deep&)>;
class Nested {
  mut std::vector<std::function<void(std::function<void(mut Deep&)>)>> takes{};
  mut std::vector<std::function<void(std::function<Deep()>)>> returns{};
  mut std::vector<Callback> named{};
  mut std::vector<std::function<void(Callback)>> inner{};
public:
  Nested() {}
};
class Deep {
  mut Nested& nested;
public:
  Deep(mut Nested& nested) : nested(nested) {}
};
interface Handler { void run(mut Handled& handled) mut; };
class Handles {
  mut std::unique_ptr<Handler> handler;
public:
  Handles(std::unique_ptr<Handler> handler) : handler(std::move(handler)) {}
};
class Handled {
  mut Handles& handles;
public:
  Handled(mut Handles& handles) : handles(handles) {}
};
class Node {
  mut std::vector<std::function<void(Node)>> visit{};
  int& own;
public:
  Node(int& own) : own(own) {}
};
enum Event { quiet, call(std::function<void(mut Source&)> action) };
class Source {
  Event& event;
public:
  Source(Event& event) : event(event) {}
};
class Counted {
  mut std::vector<std::function<void(mut Counts&)>> later{};
  mut std::vector<std::function<for<lifetime x, lifetime y> void(Counts<x, y>)>> named{};
  int& own;
public:
  Counted(int& own) : own(own) {}
};
class Counts {
  mut Counted& counted;
public:
  Counts(mut Counted& counted) : counted(counted) {}
};
class Written<lifetime a> {
  mut std::vector<std::function<void(Writes<a, _>)>> later{};
public:
  Written() {}
};
class Writes<lifetime a, lifetime r> {
  mut Written<a>&<r> written;
public:
  Writes(mut Written<a>&<r> written) : written(written) {}
};
int main() { return 0; }
)",
      // Only calls name `Context`, so a registry holds no lifetime of it.
      {{"class Registry", "self: Registry"},
       {"class Registry",
        "field later: std::vector<std::function<for<'1, '2> void(mut "
        "Context<'2>&<'1>)>>"},
       {"class Context", "field registry: mut Registry&<'1>"},
       // Storing the class itself still ties both together, `&'a mut T<'a>`.
       {"class Keeper", "regions: '1 elided invariant, '2 bound, '3 bound"},
       {"class Keeper",
        "field later: std::vector<std::function<for<'2, '3> void(mut "
        "Kept<'3>&<'2>)>>"},
       {"class Keeper", "field kept: std::vector<Kept<'1>>"},
       {"class Kept", "field keeper: mut Keeper<'1>&<'1>"},
       // A callable may return what it holds.
       {"class Giver", "field give: std::vector<std::function<Given<'1>()>>"},
       {"class Given", "field giver: mut Giver<'1>&<'1>"},
       {"class Nested", "self: Nested"},
       {"class Nested",
        "field takes: std::vector<std::function<void(std::function<for<'1, "
        "'2> void(mut Deep<'2>&<'1>)>)>>"},
       {"class Nested",
        "field returns: "
        "std::vector<std::function<void(std::function<Deep<'static>()>)>>"},
       {"class Nested",
        "field named: std::vector<std::function<for<'3, '4> void(mut "
        "Deep<'4>&<'3>)>>"},
       {"class Nested",
        "field inner: std::vector<std::function<void(std::function<for<'5, "
        "'6> void(mut Deep<'6>&<'5>)>)>>"},
       {"class Deep", "field nested: mut Nested&<'1>"},
       // A method's parameter is no member and makes no cycle.
       {"class Handles", "self: Handles"},
       {"class Handled", "field handles: mut Handles&<'1>"},
       {"class Node", "self: Node<'1>"},
       {"class Node",
        "field visit: std::vector<std::function<for<'2> void(Node<'2>)>>"},
       {"enum Event", "payload call.0: std::function<for<'1, '2> void(mut "
                      "Source<'2>&<'1>)>"},
       {"class Source", "field event: Event&<'1>"},
       // The arguments of a callback may name the holder's own lifetime.
       {"class Written", "self: Written<'a>"},
       {"class Written",
        "field later: std::vector<std::function<for<'2> void(Writes<'a, "
        "'2>)>>"},
       {"class Writes", "field written: mut Written<'a>&<'r>"},
       // The holder's own borrow counts wherever the holder is stored.
       {"class Counted", "self: Counted<'1>"},
       {"class Counted",
        "field later: std::vector<std::function<for<'2, '3, '4> void(mut "
        "Counts<'3, '4>&<'2>)>>"},
       {"class Counted",
        "field named: std::vector<std::function<for<'x, 'y> void(Counts<'x, "
        "'y>)>>"},
       {"class Counts", "self: Counts<'1, '2>"},
       {"class Counts", "field counted: mut Counted<'2>&<'1>"}});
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
import std.vector;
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

// What must borrow nothing says so in its scheme: the declared parameter of a
// task group, a thread's task and a task's frame that leaves its type and comes
// back.
GTI_UNIT_TEST(region_scheme_unborrowed_parameters) {
  std::size_t group = 0;
  std::size_t threads = 0;
  std::size_t released = 0;
  std::size_t adopted = 0;
  int failures = 0;
  failures += !analyze(
      "import std.async;\nimport std.thread;\nint main() { return 0; }\n",
      [&](SemanticVisitor &semantics, const FrontendResult &) {
        for (const SchemeOwner &owner : semantics.regionSchemeOwners()) {
          if (owner.kind != SchemeOwner::Kind::Function)
            continue;
          const FunctionInfo &function =
              *semantics.model().findFunction(owner.id);
          const RegionScheme &scheme = semantics.regionScheme(owner);
          const RegionType *type = nullptr;
          if (function.qualifiedName == "std::async::task_group::spawn") {
            ++group;
            type = &scheme.parameters.at(0);
          } else if (function.intrinsic == IntrinsicKind::ThreadSpawn) {
            ++threads;
            type = &scheme.parameters.at(1);
          } else if (function.intrinsic == IntrinsicKind::AsyncTaskRelease) {
            ++released;
            type = &scheme.parameters.at(0);
          } else if (function.intrinsic == IntrinsicKind::AsyncTaskAdopt) {
            ++adopted;
            type = &*scheme.result;
          } else {
            continue;
          }
          const auto lasts = [&](SchemeOutlives::Term term) {
            return term == SchemeOutlives::Term{staticSchemeRegion} ||
                   std::ranges::find(
                       scheme.declared,
                       SchemeOutlives{term, staticSchemeRegion}) !=
                       scheme.declared.end();
          };
          const std::function<bool(const RegionType &)> all =
              [&](const RegionType &part) {
                return std::ranges::all_of(part.regions,
                                           [&](SchemeRegion region) {
                                             return lasts(region);
                                           }) &&
                       (part.erased.kind != SemanticType::TypeParameter ||
                        lasts(part.erased.genericParameterId)) &&
                       std::ranges::all_of(part.arguments, all);
              };
          if (!all(*type)) {
            ++failures;
            std::cerr << printRegionScheme(scheme, semantics.model());
          }
        }
      });
  if (group == 0 || threads != 2 || released != 1 || adopted != 1) {
    ++failures;
    std::cerr << group << ' ' << threads << ' ' << released << ' ' << adopted
              << '\n';
  }
  return failures;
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
// The front end rejects every program that makes such a type (GTI-S2017), so
// this case, which applies the scheme by hand, is the only cover of the rule.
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
        // Each bound region gets the one made for it: a caller can treat the
        // borrow of the callable itself differently from an argument's.
        std::vector<SchemeOutlives> again;
        const RegionType &signature = callable.arguments.front();
        const RegionType mapped = instantiateSignature(
            signature, [](SchemeRegion bound) { return 200 + bound; }, again);
        for (std::size_t index = 0; index < signature.arguments.size(); ++index)
          if (mapped.arguments[index].regions.front() !=
              200 + signature.arguments[index].regions.front()) {
            ++failures;
            std::cerr << "a call exchanged two of its regions\n";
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

// LC-8: whether a destructor runs, and whether it promises not to use what the
// object borrows. Destroying an object is a use of its borrows only if the
// first holds without the second.
GTI_UNIT_TEST(region_scheme_destructor_facts) {
  const std::map<std::string, SchemeDestructor> expected{
      {"Watch", {.written = true, .unobserved = false}},
      {"Quiet", {.written = false, .unobserved = false}},
      {"std::ref_cell", {.written = true, .unobserved = true}},
  };
  std::map<std::string, SchemeDestructor> found;
  const int failures = !analyze(
      R"(
import std.ref_cell;
class Watch {
  int& r;
public:
  Watch(int& r) : r(r) {}
  ~Watch() {}
};
struct Quiet { std::string_view text; };
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &) {
        for (const SchemeOwner &owner : semantics.regionSchemeOwners())
          if (owner.kind == SchemeOwner::Kind::Class) {
            const std::string &name =
                semantics.model().findClassType(owner.id)->qualifiedName;
            if (expected.contains(name))
              found[name] = semantics.regionScheme(owner).destructor;
          }
      });
  if (found == expected)
    return failures;
  for (const auto &[name, facts] : found)
    std::cerr << name << ' ' << facts.written << facts.unobserved << '\n';
  return 1;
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

// The cases below use types whose lifetimes differ in kind and order, so that
// exchanging two of them, or making up a new one, changes a line.
GTI_UNIT_TEST(region_choice_functions) {
  return check(
      R"(
struct Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
};
struct Pair<T, U> { T first; U second; };
using Turned<lifetime p, lifetime q> = Named<q, p>;
int&<b> second<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return y; }
Named<b, a> turned<lifetime a, lifetime b>(int&<a> x, int&<b> y) {
  return Named(y, x);
}
void alias<lifetime a, lifetime b>(Turned<a, b> v, int&<b> y) {}
void nested<lifetime a, lifetime b>(Pair<int&<b>, Named<a, b>>&<a> v) {}
void apart(Pair<int&, std::string_view> v, Named<_, _> w) {}
int&<static> fixed<lifetime a>(int&<a> x, int&<static> y) { return y; }
U other<T, U>(Pair<T, U> v, T first) { return v.second; }
async int&<b> later<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return y; }
int main() { return 0; }
)",
      {{"function second",
        "call: (int32_t&<'a>, int32_t&<'b>) -> int32_t&<'b>"},
       {"function turned",
        "call: (int32_t&<'a>, int32_t&<'b>) -> Named<'b, 'a>"},
       {"function alias", "call: (Named<'b, 'a>, int32_t&<'b>) -> void"},
       {"function nested",
        "call: (Pair<int32_t&<'b>, Named<'a, 'b>>&<'a>) -> void"},
       {"function apart",
        "call: (Pair<int32_t&<'1>, string_view<'2>>, Named<'3, '4>) -> void"},
       {"function fixed",
        "call: (int32_t&<'a>, int32_t&<'static>) -> int32_t&<'static>"},
       {"function other", "call: (Pair<T, U>, T) -> U"},
       {"function later", "call: (int32_t&<'a>, int32_t&<'b>) -> "
                          "std::task<int32_t&<'b>, '3>"},
       {"function later", "outlives: 'a: '3, 'b: '3"}});
}

GTI_UNIT_TEST(region_choice_members) {
  return check(
      R"(
class Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
public:
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
  int&<b> second() { return this.y; }
  int&<a> first(int& other) { return this.x; }
  int& near(int& other) { return this.x; }
  Named<b, a> turned(Named<b, a> other) { return other; }
  int&<c> given<lifetime c>(int&<a> p, int&<c> q) { return q; }
  bool operator==(Named<a, b>& other) { return true; }
  static int&<b> of(int&<a> p, int&<b> q) { return q; }
};
class Mixed<T> {
  mut T value;
  std::string_view text;
public:
  Mixed(std::string_view text, T value) : value(value), text(text) {}
  T& inner() { return this.value; }
  std::string_view words(T other) { return this.text; }
  T take() && { return std::move(this.value); }
};
int main() { return 0; }
)",
      {{"class Named", "self: Named<'a, 'b>"},
       {"class Named", "field x: int32_t&<'a>"},
       {"class Named", "field y: int32_t&<'b>"},
       {"constructor Named", "receiver: Named<'a, 'b>"},
       {"constructor Named", "call: (int32_t&<'a>, int32_t&<'b>)"},
       {"function Named::second", "receiver: Named<'a, 'b>&<'this>"},
       {"function Named::second", "call: () -> int32_t&<'b>"},
       {"function Named::first", "call: (int32_t&<'4>) -> int32_t&<'a>"},
       {"function Named::near", "call: (int32_t&<'4>) -> int32_t&<'this>"},
       {"function Named::turned", "call: (Named<'b, 'a>) -> Named<'b, 'a>"},
       {"function Named::given",
        "call: (int32_t&<'a>, int32_t&<'c>) -> int32_t&<'c>"},
       {"function Named::of",
        "call: (int32_t&<'a>, int32_t&<'b>) -> int32_t&<'b>"},
       {"constructor Mixed", "receiver: Mixed<T, '1>"},
       {"function Mixed::inner", "call: () -> T&<'this>"},
       {"function Mixed::words", "call: (T) -> string_view<'this>"},
       {"function Mixed::take", "call: () -> T"}});
}

// A constructor's object is an input: an unwritten parameter lifetime is its
// own, and only a generated constructor takes the object's.
GTI_UNIT_TEST(region_choice_constructors) {
  return check(
      R"(
struct Two { int& number; std::string_view text; };
struct Written {
  int& number;
  std::string_view text;
  Written(std::string_view text, int& number) : number(number), text(text) {}
};
class Copied<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
public:
  Copied(int&<b> y, int&<a> x) : x(x), y(y) {}
  Copied(Copied& other) = default;
  Copied(Copied&& other) = default;
};
struct Only<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Only(int&<a> x, int&<b> y) requires outlives<b, a> : x(x), y(y) {}
};
int main() { return 0; }
)",
      {{"constructor Only", "outlives: 'b: 'a"},
       {"constructor Written", "receiver: Written<'1, '2>"},
       {"constructor Written", "call: (string_view<'3>, int32_t&<'4>)"},
       {"constructor Copied", "receiver: Copied<'a, 'b>"},
       {"constructor Copied", "call: (int32_t&<'b>, int32_t&<'a>)"},
       // No body relates a copy to its source, so the scheme does.
       {"constructor Copied", "call: (Copied<'a, 'b>&<'3>)"},
       // A designated constructor has a generated body, which relates its
       // parameters to the object as a written one does.
       {"constructor Two", "call: (int32_t&<'3>, string_view<'4>)"},
       {"constructor Two", "receiver: Two<'1, '2>"}});
}

GTI_UNIT_TEST(region_choice_types) {
  return check(
      R"(
struct Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
};
struct Pair<T, U> {
  T first;
  U second;
  Pair(T first, U second) : first(first), second(second) {}
};
struct Turned<lifetime a, lifetime b> : public Named<b, a> {
  Turned(int&<a> x, int&<b> y) : Named<b, a>(y, x) {}
};
struct Own<lifetime c> : public Pair<int&<c>, std::string_view> {
  Pair<std::string_view, int&<c>> more;
  Named<c, static> fixed;
  Own(int&<c> n, std::string_view t, Pair<std::string_view, int&<c>> more,
      Named<c, static> fixed)
      : Pair<int&<c>, std::string_view>(n, t), more(more), fixed(fixed) {}
};
enum class Choice<lifetime a, lifetime b> {
  none,
  both(int&<b> y, int&<a> x),
  whole(Named<b, a> value)
};
enum class Loose<T> { left(int& n, T value), right(std::string_view text) };
struct Part<T, U> { T a; U b; };
struct Part<T&, U> { U b; T& a; Part(U b, T& a) : b(b), a(a) {} };
struct Fixed {
  Part<int&, std::string_view> part;
  Fixed(Part<int&, std::string_view> part) : part(part) {}
};
int main() { return 0; }
)",
      {{"class Turned", "self: Turned<'a, 'b>"},
       {"class Turned", "base 0: Named<'b, 'a>"},
       {"class Own", "self: Own<'c, '2, '3>"},
       {"class Own", "base 0: Pair<int32_t&<'c>, string_view<'2>>"},
       {"class Own", "field more: Pair<string_view<'3>, int32_t&<'c>>"},
       {"class Own", "field fixed: Named<'c, 'static>"},
       {"enum Choice", "self: Choice<'a, 'b>"},
       {"enum Choice", "payload both.0: int32_t&<'b>"},
       {"enum Choice", "payload both.1: int32_t&<'a>"},
       {"enum Choice", "payload whole.0: Named<'b, 'a>"},
       {"enum Loose", "self: Loose<T, '1, '2>"},
       {"enum Loose", "payload left.0: int32_t&<'1>"},
       {"enum Loose", "payload right.0: string_view<'2>"},
       {"class Fixed", "field part: Part<int32_t&<'1>, string_view<'2>, '3>"}});
}

GTI_UNIT_TEST(region_choice_callables) {
  return check(
      R"(
import std.functional;
void pick(std::function_ref<for<lifetime a, lifetime b>
              int&<b>(int&<a>, int&<b>)> f, int& other) {}
void outer<lifetime a, lifetime b>(
    std::function_ref<int&<b>(int&<a>)> f, int&<a> x) {}
int main() {
  int number = 1;
  std::string_view held = "x";
  auto f = [held, &number](int& n, std::string_view s) -> int& { return n; };
  return 0;
}
)",
      {{"function pick",
        "call: (std::function_ref<for<'a, 'b> int32_t&<'b>(int32_t&<'a>, "
        "int32_t&<'b>), '3>, int32_t&<'4>) -> void"},
       {"function outer", "call: (std::function_ref<int32_t&<'b>(int32_t&<'a>)"
                          ", '3>, int32_t&<'a>) -> void"},
       {"lambda at line 10", "capture held: string_view<'1>"},
       {"lambda at line 10", "capture number: int32_t&<'2>"}});
}

GTI_UNIT_TEST(region_choice_captures) {
  return check(
      R"(
import std.async;
int main() {
  int a = 1;
  mut int b = 2;
  std::string_view held = "x";
  auto f = [mut &b, held, &a](int n) -> int { b = a; return n; };
  auto g = async [&held](std::string_view o) -> int { return 1; };
  return 0;
}
)",
      {{"lambda at line 7",
        "receiver: mut [mut int32_t&<'1>, string_view<'2>, int32_t&<'3>] "
        "int32_t(int32_t)&<'this>"},
       {"lambda at line 7", "capture b: mut int32_t&<'1>"},
       {"lambda at line 7", "capture held: string_view<'2>"},
       {"lambda at line 7", "capture a: int32_t&<'3>"},
       // The task borrows the closure as well as what the call was given.
       {"lambda at line 8",
        "receiver: [string_view<'2>&<'1>] for<'6, '7, 'this.8 where 'this.8: "
        "'6, '7: '6> std::task<int32_t, '6>(string_view<'7>)&<'this.4>"},
       {"lambda at line 8", "outlives: 'this.4: '5, '3: '5, '1: 'this.4, '2: "
                            "'this.4, '2: '1"}});
}

GTI_UNIT_TEST(region_choice_variables) {
  return check(
      R"(
struct Pair<T, U> { T first; U second; };
constexpr std::string_view word = "x";
struct Table { static constexpr std::string_view title = "t"; };
int main() { return 0; }
)",
      {{"variable word", "type: string_view<'static>"}});
}

// A specialized signature's explicit result belongs to the enclosing object.
// Only an ordinary, unwritten nullary result is implicitly static.
GTI_UNIT_TEST(region_choice_specialized_result) {
  int failures = 0;
  failures += !analyze(
      R"(
struct Callback<R&<environment>(Args...), lifetime environment> {
  R&<environment> value;
  Callback(R&<environment> input) : value(input) {}
};
void zero<lifetime a>(Callback<int&<a>(), a> input) {}
void one<lifetime a>(Callback<int&<a>(int&), a> input) {}
void many<lifetime a>(Callback<int&<a>(int&, bool&), a> input) {}
struct Wrapper<R(Args...)> { int marker = 0; };
void plainZero(Wrapper<int&()> input) {}
void plainOne(Wrapper<int&(int&)> input) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const RegionScheme &owner = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Class, "Callback", semantics.model()));
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        std::set<SchemeRegion> seen;
        for (const auto name : {"zero", "one", "many"}) {
          const auto &use = semantics.regionScheme(*ownerNamed(
              owners, SchemeOwner::Kind::Function, name, semantics.model()));
          const auto &type = use.parameters.at(0).erased;
          for (int i = 0; i < 2; ++i) {
            const auto value = semantics.freshRegionType(type, fresh);
            if (value.incomplete || value.types.size() != 1) {
              std::cerr << name << ": " << value.incomplete.value_or("no type")
                        << '\n';
              ++failures;
              continue;
            }
            const auto &self = value.types.front();
            const auto environment = self.regions.at(0);
            const auto &signature = self.arguments.at(0);
            std::vector<SchemeOutlives> required;
            const auto instantiate = [&] {
              return instantiateSignature(
                  signature, [&](SchemeRegion) { return next++; }, required);
            };
            const auto first = instantiate(), second = instantiate();
            if (first.arguments.at(0).regions.at(0) != environment ||
                second.arguments.at(0).regions.at(0) != environment)
              ++failures;
            for (std::size_t j = 1; j < signature.arguments.size(); ++j) {
              for (const auto *instance : {&first, &second}) {
                auto slot = instance->arguments.at(j).regions.at(0);
                if (slot == staticSchemeRegion || slot == environment ||
                    !seen.insert(slot).second) {
                  std::cerr << name
                            << " input lifetime escaped its invocation\n";
                  ++failures;
                }
              }
            }
            RegionSubstitution substitution;
            RegionBindingRemainder remainder;
            if (environment == staticSchemeRegion ||
                !seen.insert(environment).second ||
                signature.arguments.at(0).regions.at(0) != environment ||
                !bindRegionType(*owner.receiver, self, substitution,
                                remainder) ||
                !remainder.differing.empty()) {
              std::cerr << name << " lost the enclosing lifetime\n";
              ++failures;
              continue;
            }
            const auto member = semantics.substituteRegionTypes(
                {owner.members.at(0).type}, substitution, {}, fresh);
            if (member.incomplete ||
                member.types.at(0).regions.at(0) != environment)
              ++failures;
            if (signature.arguments.size() == 1) {
              const auto plain =
                  semantics.freshRegionType(signature.erased, fresh);
              if (plain.incomplete ||
                  plain.types.at(0).arguments.at(0).regions.at(0) !=
                      staticSchemeRegion)
                ++failures;
            }
          }
        }
        for (const auto name : {"plainZero", "plainOne"}) {
          const auto &use = semantics.regionScheme(*ownerNamed(
              owners, SchemeOwner::Kind::Function, name, semantics.model()));
          const auto value =
              semantics.freshRegionType(use.parameters.at(0).erased, fresh);
          std::vector<std::pair<SchemeRegion, SchemeRegion>> differing;
          if (value.incomplete ||
              !pairRegions(value.types.at(0).arguments.at(0),
                           use.parameters.at(0).arguments.at(0), differing) ||
              !differing.empty()) {
            std::cerr << name << " changed ordinary result elision\n";
            ++failures;
          }
        }
      });
  return failures;
}

// An outer class can tie a callable's nominal result to its own lifetime,
// including through another specialization.
GTI_UNIT_TEST(region_choice_nested_specialized_result) {
  int failures = 0;
  failures += !analyze(
      R"(
namespace api { struct View<lifetime a> { int&<a> n; View(int&<a> x):n(x){} }; }
struct Lens<R&<environment>(),api::View<environment>(Args...), lifetime environment> {
  int&<environment> n;
  Lens(int&<environment> x):n(x){}
};
struct Outer<T&<environment>(), Lens<R&<environment>(),api::View<environment>(Args...),environment>,lifetime environment> {
  int&<environment> n;
  Outer(int&<environment> x):n(x){}
};
void direct<lifetime a>(Lens<int&<a>(),api::View<a>(),a> input){}
void nested<lifetime a>(Outer<int&<a>(), Lens<int&<a>(),api::View<a>(),a>,a> input){}
int main(){return 0;}
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        SchemeRegion next = 100;
        for (const std::string name : {"direct", "nested"}) {
          const auto &use = semantics.regionScheme(*ownerNamed(
              owners, SchemeOwner::Kind::Function, name, semantics.model()));
          const auto value = semantics.freshRegionType(
              use.parameters.at(0).erased, [&] { return next++; });
          if (value.incomplete) {
            std::cerr << *value.incomplete << '\n';
            ++failures;
            continue;
          }
          const auto &object = value.types.at(0);
          const auto &lens = name == "nested" ? object.arguments.at(1) : object;
          const auto &view = lens.arguments.at(1).arguments.at(0);
          const auto region = object.regions.at(0);
          if (region == staticSchemeRegion || lens.regions.at(0) != region ||
              view.regions.at(0) != region) {
            std::cerr << name << " lost the outer lifetime\n";
            ++failures;
          }
        }
      });
  return failures;
}

// Applying a scheme moves each lifetime to the place it names and nowhere else.
GTI_UNIT_TEST(region_choice_application) {
  int failures = 0;
  failures += !analyze(
      R"(
struct Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
};
struct Mixed<lifetime a, T, U> {
  U last;
  int&<a> own;
  T first;
  Mixed(U last, int&<a> own, T first) : last(last), own(own), first(first) {}
};
void use(Mixed<_, Named<_, _>, std::string_view> value) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const RegionScheme &mixed = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Class, "Mixed", semantics.model()));
        const RegionScheme &use = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Function, "use", semantics.model()));
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        const RegionTypes value =
            semantics.freshRegionType(use.parameters.front().erased, fresh);
        std::vector<SchemeRegion> places;
        const std::function<void(const RegionType &)> visit =
            [&](const RegionType &type) {
              places.insert(places.end(), type.regions.begin(),
                            type.regions.end());
              for (const RegionType &argument : type.arguments)
                visit(argument);
            };
        visit(value.types.front());
        RegionSubstitution substitution;
        RegionBindingRemainder remainder;
        const std::vector<SchemeRegion> given = places;
        if (std::set<SchemeRegion>(given.begin(), given.end()).size() != 4 ||
            given.size() != 4 || next != 104 ||
            !bindRegionType(*mixed.receiver, value.types.front(), substitution,
                            remainder)) {
          ++failures;
          std::cerr << "a fresh type does not have four lifetimes\n";
          return;
        }
        std::vector<RegionType> open{*mixed.receiver};
        for (const SchemeMember &member : mixed.members)
          open.push_back(member.type);
        const RegionTypes applied =
            semantics.substituteRegionTypes(open, substitution, {}, fresh);
        places.clear();
        for (const RegionType &type : applied.types)
          visit(type);
        // self, then `last`, `own` and `first`.
        const std::vector<SchemeRegion> expected{given[0], given[1], given[2],
                                                 given[3], given[3], given[0],
                                                 given[1], given[2]};
        if (places != expected || next != 104) {
          ++failures;
          std::cerr << "applying a scheme gave";
          for (const SchemeRegion place : places)
            std::cerr << ' ' << place;
          std::cerr << '\n';
        }
        for (std::size_t index = 0; index < open.size(); ++index)
          for (const std::string &problem : gti_test::judgeSubstitution(
                   open[index], substitution, applied.types[index])) {
            ++failures;
            std::cerr << problem << '\n';
          }
      });
  return failures;
}

// A field whose type is computed from `T` has one lifetime of its class for
// everything the computed type turns out to borrow. Every mention of the field
// has to say that one: what `set` stores through one mention, `get` reads
// through another.
GTI_UNIT_TEST(region_choice_computed_types) {
  int failures = 0;
  failures += !analyze(
      R"(
import std.meta;
struct Texts { std::string_view left; std::string_view right; };
struct Carrier { Texts texts; };
struct Keep<T> {
  mut std::meta::field_type<T, 0> item;
  Keep(std::meta::field_type<T, 0> item) : item(item) {}
};
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const RegionScheme &keep = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Class, "Keep", semantics.model()));
        const RegionScheme &carrier = semantics.regionScheme(*ownerNamed(
            owners, SchemeOwner::Kind::Class, "Carrier", semantics.model()));
        if (keep.incomplete || carrier.incomplete ||
            keep.receiver->regions.size() != 1) {
          ++failures;
          std::cerr << "a computed field has no lifetime of its class\n";
          return;
        }
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        RegionSubstitution substitution;
        substitution.types.emplace(
            keep.typeParameters.front().id,
            semantics.freshRegionType(carrier.receiver->erased, fresh)
                .types.front());
        substitution.regions.emplace(keep.receiver->regions.front(), 50);
        const SchemeRegion before = next;
        const RegionType &item = keep.members.front().type;
        // Two mentions in one use, and one more in another.
        const RegionTypes both = semantics.substituteRegionTypes(
            {item, item}, substitution, {}, fresh);
        const RegionTypes again =
            semantics.substituteRegionTypes({item}, substitution, {}, fresh);
        if (both.incomplete || again.incomplete || next != before ||
            both.types[0].regions != std::vector<SchemeRegion>{50, 50} ||
            !(both.types[0] == both.types[1]) ||
            !(both.types[0] == again.types[0])) {
          ++failures;
          std::cerr << "two mentions of a computed field differ: "
                    << both.incomplete.value_or("") << '\n'
                    << printRegionScheme(keep, semantics.model());
        }
      });
  return failures;
}

// A checker that only inspects MIR gets the schemes of generic lambdas too,
// also when an ordinary build has analyzed the same library before it.
GTI_UNIT_TEST(region_scheme_lambdas_for_mir) {
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const std::string source = R"(
int keep<T>(T input) {
  int near = 1;
  auto borrows = [&near](x) -> int { return near; };
  return borrows(input);
}
int main() { return keep(2); }
)";
  std::size_t described = 0;
  int failures = 0;
  FrontendOptions options;
  const auto analyze = [&] {
    static_cast<void>(Frontend(options).analyze(
        std::filesystem::current_path() / "region_scheme.gti", source,
        {root / "prelude.gti"}, {}, {root}));
  };
  analyze();
  options.inspectMir = [&](RegionSchemeProvider &schemes,
                           const HirProgram &program, const MirProgram &) {
    for (const HirLambda &lambda : program.lambdaInstances()) {
      const RegionScheme &scheme = schemes.lambdaScheme(lambda.type);
      if (scheme.incomplete) {
        ++failures;
        std::cerr << *scheme.incomplete << '\n';
      } else if (scheme.members.size() == 1 &&
                 scheme.members.front().type.regions.size() == 1) {
        ++described;
      }
    }
  };
  analyze();
  if (described != 1) {
    ++failures;
    std::cerr << described << " lambdas\n";
  }
  return failures;
}

// Lifetimes written on types that declare none, on exact specializations and
// on a recursive type.
GTI_UNIT_TEST(region_choice_written_places) {
  return check(
      R"(
struct Bare {
  int& x;
  std::string_view y;
  Bare(int& x, std::string_view y) : x(x), y(y) {}
};
struct Exact<int&<p>, int&<q>> {
  int&<q> u;
  int&<p> t;
  Exact(int&<q> u, int&<p> t) : u(u), t(t) {}
};
struct Node<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  const Node<b, a>* next = nullptr;
  Node(int&<a> x, int&<b> y) : x(x), y(y) {}
};
void bare<lifetime a, lifetime b>(Bare<b, a> v, int&<a> w) {}
void text<lifetime a, lifetime b>(std::string_view<b> v, int&<a> w) {}
T<b> bounded<T, lifetime a, lifetime b>(int&<a> v, T<b> w) { return w; }
void exact<lifetime a, lifetime b>(Exact<int&<b>, int&<a>> v, int&<a> w) {}
int main() { return 0; }
)",
      {{"function bare", "call: (Bare<'b, 'a>, int32_t&<'a>) -> void"},
       {"function text", "call: (string_view<'b>, int32_t&<'a>) -> void"},
       {"function bounded", "outlives: T: 'b"},
       {"class Exact", "self: Exact<int32_t&<'p>, int32_t&<'q>, 'p, 'q>"},
       {"class Exact", "field u: int32_t&<'q>"},
       {"class Exact", "field t: int32_t&<'p>"},
       {"function exact", "call: (Exact<int32_t&<'b>, int32_t&<'a>, 'b, 'a>, "
                          "int32_t&<'a>) -> void"},
       {"class Node", "field next: Node<'b, 'a> const*"}});
}

// `std::string_view<b>` is an alias that declares no lifetime. The one written
// on it has to reach the text in every position.
GTI_UNIT_TEST(region_choice_text_views) {
  return check(
      R"(
struct Pair<T, U> { T first; U second; };
using Text<lifetime t> = std::string_view<t>;
using Turned<lifetime p, lifetime q> = Pair<std::string_view<q>, int&<p>>;
struct Held<lifetime a, lifetime b> {
  std::string_view<b> text;
  int&<a> n;
  Held(int&<a> n, std::string_view<b> text) : text(text), n(n) {}
  std::string_view<b> words() { return this.text; }
};
enum class Choice<lifetime a, lifetime b> {
  none,
  one(int&<a> n, std::string_view<b> text)
};
void parameter<lifetime a, lifetime b>(std::string_view<b> v, int&<a> w) {}
std::string_view<b> result<lifetime a, lifetime b>(int&<a> w,
                                                   std::string_view<b>[2] v) {
  return v[0];
}
void alias<lifetime a, lifetime b>(Text<b> v, Turned<a, b> w) {}
void argument<lifetime a, lifetime b>(Pair<std::string_view<b>, int&<a>> v) {}
int main() { return 0; }
)",
      {{"function parameter", "call: (string_view<'b>, int32_t&<'a>) -> void"},
       {"function result",
        "call: (int32_t&<'a>, string_view<'b>[2]) -> string_view<'b>"},
       {"class Held", "field text: string_view<'b>"},
       {"constructor Held", "call: (int32_t&<'a>, string_view<'b>)"},
       {"function Held::words", "call: () -> string_view<'b>"},
       {"enum Choice", "payload one.1: string_view<'b>"},
       {"function alias",
        "call: (string_view<'b>, Pair<string_view<'b>, int32_t&<'a>>) -> void"},
       {"function argument",
        "call: (Pair<string_view<'b>, int32_t&<'a>>) -> void"}});
}

// An unwritten result of a method borrows the receiver, whatever its body
// returns. To return a parameter's borrow the method writes its lifetime, and
// then the receiver is not involved.
GTI_UNIT_TEST(region_choice_written_method_results) {
  return check(
      R"(
import std.string;
struct Hold { std::string_view text; Hold(std::string_view text) : text(text) {} };
class Page {
  mut std::string title{"title"};
public:
  Page() = default;
  virtual std::string_view unwritten(std::string& text) = 0;
  virtual std::string_view<a> owner<lifetime a>(std::string&<a> text) = 0;
  virtual std::string_view<a> view<lifetime a>(std::string_view<a> text,
                                               std::string& other) = 0;
  int&<a> number<lifetime a>(int&<a> value) { return value; }
  Hold<a> hold<lifetime a>(std::string_view<a> text) { return Hold(text); }
};
int main() { return 0; }
)",
      {{"function Page::unwritten", "receiver: Page&<'this>"},
       {"function Page::unwritten",
        "call: (std::string&<'2>) -> string_view<'this>"},
       {"function Page::owner", "receiver: Page&<'this>"},
       {"function Page::owner", "call: (std::string&<'a>) -> string_view<'a>"},
       {"function Page::view",
        "call: (string_view<'a>, std::string&<'3>) -> string_view<'a>"},
       {"function Page::number", "call: (int32_t&<'a>) -> int32_t&<'a>"},
       {"function Page::hold", "call: (string_view<'a>) -> Hold<'a>"}});
}

// The class's own name in a method's result means this object's lifetimes, as
// `Self` does in Rust. With a written lifetime, `_` included, it does not.
GTI_UNIT_TEST(region_scheme_own_class_results) {
  return check(
      R"(
import std.functional;
import std.optional;
import std.utility;
import std.vector;
struct Pair<A, B> { A first; B second; };
class List {
  int& value;
public:
  List(int& value) : value(value) {}
  std::vector<std::vector<List>> deep() {
    mut std::vector<std::vector<List>> lists{};
    return std::move(lists);
  }
};
struct Other { int& value; Other(int& value) : value(value) {} };
class Out {
  int& value;
public:
  using Same = Out;
  class Part { public: int& value; Part(int& value) : value(value) {} };
  Out(int& value) : value(value) {}
  virtual mut Out& put(int n) mut = 0;
  virtual Out& peek() = 0;
  virtual Out copy() = 0;
  virtual std::optional<Out> maybe() = 0;
  virtual Pair<Out, Out> both() = 0;
  virtual Out* address() = 0;
  virtual std::function<Out(Out)> maker() = 0;
  virtual std::function<void(Out&)> sink() = 0;
  virtual std::function<void(std::function<Out()>)> asked() = 0;
  virtual std::function<void(std::function<Out(Out)>)> mapped() = 0;
  virtual std::function<std::function<Out(Out)>(Out)> curried() = 0;
  virtual Same alias() = 0;
  virtual Outside outside() = 0;
  virtual std::optional<Out, _> elided() = 0;
  virtual Out<_> open() = 0;
  virtual Out<_>& opened() = 0;
  virtual Part part() = 0;
  virtual Other other() = 0;
  virtual int with(Out& before, Out after) = 0;
};
using Outside = Out;
class Box<T, lifetime a> {
  int&<a> value;
public:
  using Same = Box<T>;
  Box(int&<a> value) : value(value) {}
  virtual mut Box<T>& set(T held) mut = 0;
  virtual Box<int> number() = 0;
  virtual Box<int>::Same through() = 0;
};
int main() { return 0; }
)",
      {{"function Out::put", "call: (int32_t) -> mut Out<'1>&<'this>"},
       {"function Out::peek", "call: () -> Out<'1>&<'this>"},
       {"function Out::copy", "call: () -> Out<'1>"},
       {"function Out::maybe", "call: () -> std::optional<Out<'1>>"},
       {"function List::deep",
        "call: () -> std::vector<std::vector<List<'1>>>"},
       {"function Out::both", "call: () -> Pair<Out<'1>, Out<'1>>"},
       {"function Out::address", "call: () -> Out<'1>*"},
       // A callable's result is this object's as well, its parameters are not.
       {"function Out::maker",
        "call: () -> std::function<for<'3> Out<'1>(Out<'3>)>"},
       {"function Out::sink",
        "call: () -> std::function<for<'3, '4> void(Out<'4>&<'3>)>"},
       {"function Out::asked",
        "call: () -> std::function<void(std::function<Out<'static>()>)>"},
       {"function Out::mapped",
        "call: () -> std::function<void(std::function<for<'3> "
        "Out<'3>(Out<'3>)>)>"},
       {"function Out::curried",
        "call: () -> std::function<for<'3> std::function<for<'4> "
        "Out<'1>(Out<'4>)>(Out<'3>)>"},
       {"function Out::alias", "call: () -> Out<'1>"},
       {"function Out::outside", "call: () -> Out<'1>"},
       {"function Out::elided", "call: () -> std::optional<Out<'this>>"},
       {"function Out::open", "call: () -> Out<'this>"},
       {"function Out::opened", "call: () -> Out<'this>&<'this>"},
       {"function Out::part", "call: () -> Out::Part<'this>"},
       {"function Out::other", "call: () -> Other<'this>"},
       {"function Out::with", "call: (Out<'4>&<'3>, Out<'5>) -> int32_t"},
       {"function Box::set", "call: (T) -> mut Box<T, 'a>&<'this>"},
       {"function Box::number", "call: () -> Box<int32_t, 'this>"},
       {"function Box::through", "call: () -> Box<int32_t, 'this>"}});
}

// Without an object the name keeps the ordinary reading, and each occurrence
// has its own lifetime. That includes a conformance block's functions.
GTI_UNIT_TEST(region_scheme_own_class_without_object) {
  const std::string source = R"(
struct Pair<A, B> { A first; B second; };
class Base {
  int& value;
public:
  Base(int& value) : value(value) {}
  static Base of(int& value) { return Base(value); }
  static int two(Base& one, Base& other) { return one.value; }
  virtual Base& same() { return this; }
};
class Derived : public Base {
public:
  Derived(int& value) : Base(value) {}
  Base& same() override { return this; }
};
concept Copies<T> { T copied(T& item, int other); };
for concept Copies<Base> {
  Base copied(Base& item, int other) { return item; }
};
int main() { return 0; }
)";
  bool copied = false;
  int failures =
      analyze(source,
              [&](SemanticVisitor &semantics, const FrontendResult &program) {
                // The block's scope has a generated name.
                for (const SchemeOwner &owner : semantics.regionSchemeOwners(
                         program.sourceGraph.entryUnit())) {
                  const std::string text = printRegionScheme(
                      semantics.regionScheme(owner), semantics.model());
                  if (text.find("::copied\n") != std::string::npos)
                    copied =
                        text.find(
                            "call: (Base<'2>&<'1>, int32_t) -> Base<'1>\n") !=
                        std::string::npos;
                }
              })
          ? 0
          : 1;
  if (!copied) {
    ++failures;
    std::cerr << "a conformance block's function reads its own class\n";
  }
  return failures +
         check(source,
               {{"function Base::of", "call: (int32_t&<'2>) -> Base<'2>"},
                {"function Base::two",
                 "call: (Base<'3>&<'2>, Base<'5>&<'4>) -> int32_t"},
                {"function Base::same", "call: () -> Base<'1>&<'this>"},
                {"function Derived::same", "call: () -> Base<'1>&<'this>"}});
}

// In a derived class's method the bare name of a base means this object's base
// part. An override then promises what the text it repeats promised.
GTI_UNIT_TEST(region_scheme_base_class_results) {
  return check(
      R"(
import std.functional;
import std.vector;
class Base {
  int& value;
public:
  Base(int& value) : value(value) {}
  virtual Base& same() { return this; }
};
namespace other {
class Base { public: int& value; Base(int& value) : value(value) {} };
}
class Derived : public Base {
  int& more;
public:
  Derived(int& more, int& value) : Base(value), more(more) {}
  Base& same() override { return this; }
  virtual Base copy() = 0;
  virtual std::vector<Base> all() = 0;
  virtual std::function<Base(Base)> maker() = 0;
  virtual Base<_> elided() = 0;
  virtual other::Base another() = 0;
  static Base of(int& value) { return Base(value); }
  virtual int with(Base& before) = 0;
};
class Last : public Derived {
public:
  Last(int& more, int& value) : Derived(more, value) {}
  Base& same() override { return this; }
  virtual Derived& derived() = 0;
};
class Named<lifetime a> {
  int&<a> value;
public:
  Named(int&<a> value) : value(value) {}
  virtual Named& same() { return this; }
};
class Naming<lifetime a, lifetime b> : public Named<b> {
  int&<a> more;
public:
  Naming(int&<a> more, int&<b> value) : Named<b>(value), more(more) {}
  Named& same() override { return this; }
};
class Box<T, lifetime a> {
  int&<a> value;
public:
  Box(int&<a> value) : value(value) {}
  virtual Box<T>& same() { return this; }
};
class Crate<T, lifetime a> : public Box<T, a> {
public:
  Crate(int&<a> value) : Box<T, a>(value) {}
  Box<T>& same() override { return this; }
  virtual Box<int>& number() = 0;
};
class Case<lifetime a> : public Crate<int, a> {
public:
  Case(int&<a> value) : Crate<int, a>(value) {}
  Box<int>& same() override { return this; }
};
interface Shown<lifetime a> { Shown& shown(); };
class Page<lifetime a, lifetime b> : public Shown<b> {
  int&<a> value;
  int&<b> other;
public:
  Page(int&<a> value, int&<b> other) : value(value), other(other) {}
  Shown& shown() override { return this; }
};
int main() { return 0; }
)",
      {{"function Base::same", "call: () -> Base<'1>&<'this>"},
       {"function Derived::same", "call: () -> Base<'1>&<'this>"},
       {"function Derived::copy", "call: () -> Base<'1>"},
       {"function Derived::all", "call: () -> std::vector<Base<'1>>"},
       {"function Derived::maker",
        "call: () -> std::function<for<'4> Base<'1>(Base<'4>)>"},
       {"function Derived::elided", "call: () -> Base<'this>"},
       {"function Derived::another", "call: () -> other::Base<'this>"},
       {"function Derived::of", "call: (int32_t&<'3>) -> Base<'3>"},
       {"function Derived::with", "call: (Base<'5>&<'4>) -> int32_t"},
       {"function Last::same", "call: () -> Base<'1>&<'this>"},
       {"function Last::derived", "call: () -> Derived<'1, '2>&<'this>"},
       {"function Named::same", "call: () -> Named<'a>&<'this>"},
       {"function Naming::same", "call: () -> Named<'b>&<'this>"},
       {"function Box::same", "call: () -> Box<T, 'a>&<'this>"},
       {"function Crate::same", "call: () -> Box<T, 'a>&<'this>"},
       {"function Crate::number", "call: () -> Box<int32_t, 'this>&<'this>"},
       {"function Case::same", "call: () -> Box<int32_t, 'a>&<'this>"},
       {"function Shown::shown", "call: () -> Shown<'a>&<'this>"},
       {"function Page::shown", "call: () -> Shown<'b>&<'this>"}});
}

// A lifetime behind a raw pointer supplies an unwritten result only if nothing
// else does. The pointer itself has none, and a type parameter behind it is no
// lifetime.
GTI_UNIT_TEST(region_scheme_pointer_inputs) {
  return check(
      R"(
import std.functional;
import std.string_view;
class View<lifetime a> { public: int&<a> value; View(int&<a> value) : value(value) {} };
std::string_view at(std::string_view* item) { unsafe { return *item; } }
std::string_view inner(std::string_view** item) { unsafe { return **item; } }
std::string_view number(int* item) { return "text"; }
std::string_view other(std::string_view* item, std::string_view other) { return other; }
std::string_view either(std::string_view* item, std::string_view* other) { unsafe { return *item; } }
int& first(int& value, std::string_view* item) { return value; }
std::string_view typed<T>(T value, std::string_view* item) { return "text"; }
std::string_view generic<T>(T* item) { return "text"; }
std::string_view* moved(std::string_view* item) { return item; }
void taken(std::function<std::string_view(std::string_view*)> pick);
class Table {
public:
  Table() {}
  std::string_view own(std::string_view* item) { return "text"; }
  static std::string_view of(std::string_view* item) { unsafe { return *item; } }
};
int main() { return 0; }
)",
      {{"function at", "call: (string_view<'1>*) -> string_view<'1>"},
       {"function inner", "call: (string_view<'1>**) -> string_view<'1>"},
       {"function number", "call: (int32_t*) -> string_view<'static>"},
       {"function either",
        "call: (string_view<'1>*, string_view<'2>*) -> string_view<'3>"},
       {"function other",
        "call: (string_view<'1>*, string_view<'2>) -> string_view<'2>"},
       {"function first",
        "call: (int32_t&<'1>, string_view<'2>*) -> int32_t&<'1>"},
       {"function typed", "call: (T, string_view<'1>*) -> string_view<'2>"},
       {"function generic", "call: (T*) -> string_view<'static>"},
       {"function moved", "call: (string_view<'1>*) -> string_view<'1>*"},
       {"function taken", "call: (std::function<for<'1> "
                          "string_view<'1>(string_view<'1>*)>) -> void"},
       {"function Table::own",
        "call: (string_view<'2>*) -> string_view<'this>"},
       {"function Table::of", "call: (string_view<'1>*) -> string_view<'1>"}});
}

// A member alias means its class's lifetimes, whatever has the same name where
// it is used.
GTI_UNIT_TEST(region_choice_member_aliases) {
  return check(
      R"(
struct Loan<lifetime a> { int&<a> r; Loan(int&<a> r) : r(r) {} };
struct Pair<T, U> { T first; U second; };
struct Both<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Both(int&<a> x, int&<b> y) : x(x), y(y) {}
  using Row = Loan<b>;
  using Again<lifetime b> = Pair<Row, Loan<b>>;
  void inside(Row v) {}
  void shadow<lifetime b>(Row v, int&<b> w) {}
};
struct Typed<lifetime a, lifetime b, T> {
  T x;
  int&<a> y;
  int&<b> z;
  Typed(T x, int&<a> y, int&<b> z) : x(x), y(y), z(z) {}
  using Row = Pair<Loan<b>, T>;
};
void row<lifetime a, lifetime b>(Both<b, a>::Row v, int&<b> w) {}
void unwritten(Both::Row v) {}
void again<lifetime a, lifetime b, lifetime c>(Both<b, a>::Again<c> v,
                                               int&<b> w) {}
void typed<lifetime a, lifetime b>(Typed<b, a, int&<b>>::Row v) {}
int main() { return 0; }
)",
      {{"function Both::inside", "call: (Loan<'b>) -> void"},
       {"function Both::shadow", "receiver: Both<'a, 'b.2>&<'this>"},
       {"function Both::shadow", "call: (Loan<'b.2>, int32_t&<'b.3>) -> void"},
       {"function row", "call: (Loan<'a>, int32_t&<'b>) -> void"},
       {"function unwritten", "call: (Loan<'2>) -> void"},
       {"function again",
        "call: (Pair<Loan<'a>, Loan<'c>>, int32_t&<'b>) -> void"},
       {"function typed", "call: (Pair<Loan<'a>, int32_t&<'b>>) -> void"}});
}

// An associated type family gives each argument's lifetimes to the place the
// conformance puts that argument in, written directly or once an instance
// selects the conformance.
GTI_UNIT_TEST(region_choice_associated_types) {
  const std::string source = R"(
concept storage<P> { typename pair<Left, Right>; };
struct Loan<lifetime a> { int&<a> r; Loan(int&<a> r) : r(r) {} };
struct Heap {};
struct Duo<T, U> { T first; U second; };
for concept storage<Heap> { using pair<X, Y> = Duo<Y, X>; };
void direct<lifetime a, lifetime b>(storage<Heap>::pair<Loan<a>, Loan<b>> v,
                                    int&<a> w) {}
void open<P, lifetime a, lifetime b>(storage<P>::pair<Loan<a>, Loan<b>> v)
    requires storage<P> {}
int main() { return 0; }
)";
  int failures = check(
      source, {{"function direct",
                "call: (Duo<Loan<'b>, Loan<'a>>, int32_t&<'a>) -> void"}});
  failures += !analyze(source, [&](SemanticVisitor &semantics,
                                   const FrontendResult &program) {
    const auto owners =
        semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
    const RegionScheme &open = semantics.regionScheme(*ownerNamed(
        owners, SchemeOwner::Kind::Function, "open", semantics.model()));
    const RegionScheme &heap = semantics.regionScheme(*ownerNamed(
        owners, SchemeOwner::Kind::Class, "Heap", semantics.model()));
    RegionSubstitution substitution;
    substitution.types.emplace(open.typeParameters.front().id, *heap.receiver);
    substitution.regions = {{1, 40}, {2, 41}};
    SchemeRegion next = 100;
    const RegionTypes type = semantics.substituteRegionTypes(
        open.parameters, substitution, {}, [&] { return next++; });
    if (type.incomplete || type.types.front().arguments.size() != 2 ||
        type.types.front().arguments[0].regions !=
            std::vector<SchemeRegion>{41} ||
        type.types.front().arguments[1].regions !=
            std::vector<SchemeRegion>{40}) {
      ++failures;
      std::cerr << "a selected family has other lifetimes: "
                << type.incomplete.value_or("") << '\n';
    }
  });
  return failures;
}

// Where a lifetime comes from more than one place, or is a bound between two.
GTI_UNIT_TEST(region_choice_sources_and_bounds) {
  return check(
      R"(
import std.async;
import std.memory;
import std.meta;
struct Loan<lifetime a> { int&<a> r; Loan(int&<a> r) : r(r) {} };
struct Behind<lifetime a, lifetime b> {
  Loan<b>&<a> r;
  Behind(Loan<b>&<a> r) : r(r) {}
};
class Watch<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
public:
  Watch(int&<a> x, int&<b> y) : x(x), y(y) {}
  ~Watch() {}
  async int later(int& n) { return n; }
};
Loan<_> mixed(std::erased_object& object, int& n) { return Loan(n); }
void behind<lifetime a, lifetime b>(Behind<b, a> v) {}
std::meta::field_type<T, 0> pick<T>(T& object, int n) { while (true) {} }
int main() { return 0; }
)",
      {{"destructor Watch", "receiver: Watch<'a, 'b>"},
       {"function Watch::later",
        "outlives: 'this: '5, 'a: '5, 'b: '5, '4: '5, 'a: 'this, 'b: 'this"},
       // An erased object supplies a result only when nothing typed does.
       {"function mixed",
        "call: (gti_internal::erased_object&<'1>, int32_t&<'2>) -> Loan<'2>"},
       {"function behind", "outlives: 'a: 'b"},
       {"function pick", "outlives: '1: '2, T: '2, T: '1"}});
}

GTI_UNIT_TEST(region_choice_application_order) {
  int failures = 0;
  failures += !analyze(
      R"(
struct Named<lifetime a, lifetime b> {
  int&<a> x;
  int&<b> y;
  Named(int&<a> x, int&<b> y) : x(x), y(y) {}
};
void turned<lifetime a, lifetime b>(Named<b, a> v) {}
void each<Args...>(Args&... args) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto function = [&](const char *name) -> const RegionScheme & {
          return semantics.regionScheme(*ownerNamed(
              owners, SchemeOwner::Kind::Function, name, semantics.model()));
        };
        SchemeRegion next = 100;
        const RegionSource fresh = [&] { return next++; };
        const auto expect = [&](bool holds, const char *what) {
          failures += !holds;
          if (!holds)
            std::cerr << what << '\n';
        };
        using Regions = std::vector<SchemeRegion>;
        const RegionScheme &turned = function("turned");
        RegionSubstitution both;
        both.regions = {{1, 40}, {2, 41}};
        const RegionTypes one =
            semantics.substituteRegionTypes(turned.parameters, both, {}, fresh);
        expect(!one.incomplete && one.types.front().regions == Regions{41, 40},
               "a type's lifetimes changed places");

        // `Args&...` with two elements: each keeps its own type's lifetimes,
        // in order, behind a reference of its own.
        const RegionScheme &each = function("each");
        const GenericParameterId id = each.typeParameters.front().id;
        const SemanticType named = one.types.front().erased;
        const RegionTypes pack = semantics.freshRegionType(
            SemanticType::concreteTypePack(id, {named, named}), fresh);
        RegionSubstitution elements;
        elements.types.emplace(id, pack.types.front());
        const auto &given = pack.types.front().arguments;
        const RegionTypes calls = semantics.substituteRegionTypes(
            each.parameters, elements, {each.parameters[0].regions[0]}, fresh);
        expect(!calls.incomplete && calls.types.size() == 2 &&
                   given.size() == 2 && given[0].regions != given[1].regions &&
                   calls.types[0].arguments[0] == given[0] &&
                   calls.types[1].arguments[0] == given[1],
               "a pack's elements changed places");
        expect(calls.types.size() == 2 &&
                   calls.types[0].regions != calls.types[1].regions,
               "a pack's elements share a borrow");
      });
  return failures;
}

// An owner that a program writes over raw storage shows its element's borrows
// as a library container does, also where the element is no type parameter.
GTI_UNIT_TEST(region_choice_raw_storage_owners) {
  return check(
      R"(
import std.memory;
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
class Slot<std::layout_queryable T> {
  mut std::uninitialized<T> bytes{};
  mut T* cursor = nullptr;
public:
  Slot() {}
  void put(T value) mut {
    unsafe { std::construct_at(this.bytes.data(), value); }
  }
  T& get() {
    unsafe { return std::assume_ref(this.bytes.data(), this.bytes); }
  }
  T* address() mut { return this.bytes.data(); }
  void clear() mut { unsafe { std::destroy_at(this.bytes.data()); } }
};
class Kept<lifetime a> {
  mut std::uninitialized<View<a>> bytes{};
public:
  Kept() {}
};
void fill(mut Slot<View<_>>& slot, View<_> value) {}
int main() { return 0; }
)",
      {{"class Slot", "types: T invariant"},
       {"class Slot", "field bytes: std::uninitialized<T>"},
       {"class Slot", "field cursor: T*"},
       {"function Slot::put", "receiver: mut Slot<T>&<'this>"},
       {"function Slot::put", "call: (T) -> void"},
       {"function Slot::get", "call: () -> T&<'this>"},
       {"function Slot::address", "call: () -> T*"},
       {"class Kept", "regions: 'a invariant"},
       {"class Kept", "field bytes: std::uninitialized<View<'a>>"},
       // Nothing relates these two until a body or a call does.
       {"function fill", "call: (mut Slot<View<'2>>&<'1>, View<'3>) -> void"}});
}

// LC-3: what a body writes about lifetimes. A name is its declaration's
// lifetime, and nothing is said where nothing is written.
GTI_UNIT_TEST(region_scheme_written_in_bodies) {
  // Each body's answers: `local name: type` and `name(...): type | arguments |
  // lifetimes`. An unwritten slot is a number.
  std::map<std::string, std::string> found;
  const auto tell = [&](SemanticVisitor &semantics, const SchemeOwner &owner,
                        const std::string &prefix, const HirBody &body) {
    RegionScheme names = semantics.regionScheme(owner);
    const std::size_t declared = names.regions.size();
    const auto reset = [&] {
      names.regions.resize(declared);
      return RegionSource([&names] {
        names.regions.push_back({});
        return static_cast<SchemeRegion>(names.regions.size() - 1);
      });
    };
    const auto spell = [&](const RegionType &type) {
      const std::string text =
          printRegionScheme({.owner = {SchemeOwner::Kind::Variable, 0},
                             .regions = names.regions,
                             .variable = type},
                            semantics.model());
      const auto start = text.find("type: ") + 6;
      return text.substr(start, text.find('\n', start) - start);
    };
    const auto boundsText = [&](const std::vector<SchemeOutlives> &bounds) {
      std::string result;
      for (const auto &bound : bounds) {
        result += " requires ";
        if (const auto *region = std::get_if<SchemeRegion>(&bound.longer))
          result += "'" + names.regions.at(*region).name;
        else
          result += "type";
        result += ": '" + names.regions.at(bound.shorter).name;
      }
      return result;
    };
    for (const HirBinding &binding : body.bindings) {
      if (binding.variable == nullptr)
        continue;
      const auto type =
          semantics.writtenLocalType(owner, *binding.variable, reset());
      found[prefix + "local " + binding.variable->name().lexeme] =
          type.incomplete      ? "incomplete: " + *type.incomplete
          : type.types.empty() ? "nothing"
                               : spell(type.types.front());
      found[prefix + "local " + binding.variable->name().lexeme] +=
          boundsText(type.bounds);
    }
    for (const HirValue &value : body.values) {
      if (value.source == nullptr)
        continue;
      std::string name;
      if (const auto *call = exprAs<Call>(value.source)) {
        if (const auto *callee = exprAs<Variable>(call->callee().get()))
          name = callee->name().lexeme;
        else if (const auto *callee =
                     exprAs<QualifiedName>(call->callee().get()))
          name = callee->name().last().lexeme;
        else if (const auto *callee = exprAs<Get>(call->callee().get()))
          name = callee->name().lexeme;
      } else if (const auto *path = exprAs<QualifiedName>(value.source)) {
        name = path->name().last().lexeme;
      }
      if (name.empty())
        continue;
      const WrittenRegions written =
          semantics.writtenRegions(owner, *value.source, reset());
      std::string text = written.incomplete
                             ? "incomplete: " + *written.incomplete
                             : std::string();
      if (written.type)
        text += spell(*written.type);
      for (const RegionType &argument : written.arguments)
        text += " | " + spell(argument);
      for (const SchemeRegion region : written.lifetimes)
        text +=
            " '" + (region < names.regions.size() ? names.regions[region].name
                                                  : std::string("?"));
      text += boundsText(written.bounds);
      found[prefix + "call " + name] = text.empty() ? "nothing" : text;
    }
  };
  int failures = !analyze(
      R"(
import std.optional;
class View<lifetime v> {
public:
  int&<v> value;
  View(int&<v> value) : value(value) {}
  static View<v> make(int&<v> value) { return View<v>(value); }
  static int read(int&<v> value) { return value; }
};
class Both<lifetime a, lifetime b> {
public:
  int&<a> x;
  int&<b> y;
  Both(int&<a> x, int&<b> y) : x(x), y(y) {}
};
class Box<T> { public: T value; Box(T value) : value(value) {} };
using Fixed = View<static>;
using Plain = View;
using Same<lifetime s> = Both<s, s>;
concept Observed<T> { typename element; int id(T source); };
class Source { public: Source() {} };
for concept Observed<Source> {
  using element = View<static>;
  int id(Source source) { return 1; }
};
void take<T>(T value) {}
int number = 3;
View<a> pass<T, lifetime a>(View<a> view) { return view; }
void names<lifetime a, lifetime b>(View<a> x, int&<b> y) {
  View<a> named = x;
  View<_> underscored = x;
  View plain = x;
  auto inferred = x;
  int count = 1;
  int&<b> reference = y;
  Both<a, _> half = Both<a, b>(x.value, y);
  Same linked = Same(y, y);
  Plain alias = Plain(y);
}
void constant() {
  Fixed fixed = Fixed(number);
  std::string_view<static> text = "text";
  take<Observed<Source>::element>(fixed);
  Observed<Source>::element element = fixed;
  std::optional<View<static>> nested = fixed;
}
void calls<lifetime a>(View<a> x) {
  [[discard]] pass<int, a>(x);
}
void unwritten<lifetime a>(View<a> x) {
  [[discard]] pass<int>(x);
  Box<View<a>> made = Box<View<a>>(x);
}
int longer<lifetime b>(int&<b> y) { return View<static>::read(y); }
int shorter<lifetime b>(int&<b> y) { return View<_>::read(y); }
void owned<T, lifetime a>(View<a> x, T value) {
  Box<T> open = Box<T>(value);
  Box<T, a> bounded = Box<T>(value);
  [[discard]] View<a>::make(x.value);
}
enum class Slot<lifetime s> { none, some(View<s> view) };
enum class Kept<T> { none, some(T value) };
void fixed_case(View<_> x) { auto held = Slot<static>::some(x); }
void named_case<lifetime a>(View<a> x) {
  auto held = Slot<a>::some(x);
  auto empty = Slot<a>::none;
}
void open_case(View<_> x) { auto held = Slot<_>::some(x); }
void typed_case<lifetime a>(View<a> x) {
  auto held = Kept<View<a>>::some(x);
}
class Holder<lifetime h> {
  View<h> held;
public:
  Holder(View<h> held) : held(held) { View<h> local = held; }
  int get<lifetime m>(View<m> other) {
    View<h> own = this.held;
    View<m> theirs = other;
    return 1;
  }
  int me() { int&<this> mine = this.held.value; return mine; }
  int outside<lifetime m, lifetime n>(View<m> first, View<n> second);
};
int Holder::outside<lifetime n, lifetime k>(View<n> first, View<k> second) {
  View<n> one = first;
  View<k> two = second;
  return 1;
}
void closures<lifetime a>(View<a> x) {
  auto inner = [x]() -> int {
    View<_> open = x;
    std::string_view<static> text = "t";
    View<a> outer = x;
    return 1;
  };
  [[discard]] inner();
}
int main() {
  constant();
  int n = 1;
  names(View(n), n);
  calls(View(n));
  unwritten(View(n));
  owned<int>(View(n), 2);
  [[discard]] longer(n);
  [[discard]] shorter(n);
  fixed_case(View(n));
  named_case(View(n));
  open_case(View(n));
  typed_case(View(n));
  Holder holder{View(n)};
  [[discard]] holder.get(View(n));
  [[discard]] holder.me();
  [[discard]] holder.outside(View(n), View(n));
  closures(View(n));
  return 0;
}
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        for (const HirFunctionInstance &function :
             program.hir.functionInstances())
          if (const FunctionInfo *info =
                  semantics.model().findFunction(function.declaration))
            tell(semantics, {SchemeOwner::Kind::Function, function.declaration},
                 info->qualifiedName + " ", function.body);
        for (const HirConstructorInstance &constructor :
             program.hir.constructorInstances())
          tell(semantics,
               {SchemeOwner::Kind::Constructor, constructor.declaration},
               "constructor ", constructor.body);
        for (const HirLambda &lambda : program.hir.lambdaInstances())
          tell(semantics, {SchemeOwner::Kind::Lambda, lambda.declaration},
               "closure ", lambda.body);
      },
      FrontendPhase::Hir);
  for (const auto &[what, expected] : std::map<std::string, std::string>{
           {"names local named", "View<'a>"},
           {"names local underscored", "nothing"},
           {"names local plain", "nothing"},
           {"names local inferred", "nothing"},
           {"names local count", "nothing"},
           {"names local reference", "int32_t&<'b>"},
           {"names local half", "Both<'a, '3>"},
           {"names call Both", "Both<'a, 'b>"},
           {"names local linked", "Both<'3, '3>"},
           {"names call Same", "Both<'3, '3>"},
           {"names local alias", "nothing"},
           {"names call Plain", "nothing"},
           {"constant local fixed", "View<'static>"},
           {"constant call Fixed", "View<'static>"},
           {"constant local text", "string_view<'static>"},
           {"constant call take", " | View<'static>"},
           {"constant local element", "View<'static>"},
           {"constant local nested", "std::optional<View<'static>>"},
           {"calls call pass", " | int32_t 'a"},
           {"unwritten call pass", "nothing"},
           {"unwritten local made", "Box<View<'a>>"},
           {"unwritten call Box", "Box<View<'a>>"},
           {"owned local open", "nothing"},
           {"owned call Box", "nothing"},
           {"owned local bounded", "Box<T> requires type: 'a"},
           {"owned call make", "View<'a>"},
           {"longer call read", "View<'static>"},
           {"shorter call read", "nothing"},
           {"fixed_case call some", "Slot<'static>"},
           {"named_case call some", "Slot<'a>"},
           {"named_case call none", "Slot<'a>"},
           {"open_case call some", "nothing"},
           {"typed_case call some", "Kept<View<'a>>"},
           {"constructor local local", "View<'h>"},
           {"Holder::get local own", "View<'h>"},
           {"Holder::get local theirs", "View<'m>"},
           {"Holder::me local mine", "int32_t&<'this>"},
           // Its scheme calls the two `m` and `n`.
           {"Holder::outside local one", "View<'m>"},
           {"Holder::outside local two", "View<'n>"},
           {"closure local open", "nothing"},
           {"closure local outer",
            "incomplete: lifetime 'a' is not declared here"},
           {"closure local text", "string_view<'static>"},
           {"main call View", "nothing"},
           {"main call owned", "nothing"}}) {
    const auto at = found.find(what);
    if (at == found.end() || at->second != expected) {
      ++failures;
      std::cerr << what << ": " << (at == found.end() ? "missing" : at->second)
                << ", expected " << expected << '\n';
    }
  }
  return failures;
}

// Signature-only parameter occurrences propagate through aliases, bases and
// nested holders; an opaque polymorphic parameter is not positive evidence.
GTI_UNIT_TEST(region_scheme_signature_occurrences) {
  std::map<std::string, std::pair<bool, bool>> found;
  int failures = 0;
  failures += !analyze(
      R"(
import std.functional;
import std.memory;
struct Call<T> { std::function_ptr<int(T)> target; };
struct Alias<T> { using Callback = std::function_ptr<int(T)>; Callback target; };
struct Nested<T> { Call<T> target; };
struct Derived<T> : public Call<T> {};
struct Mixed<T> { Call<T> target; T value; };
struct Pattern<int(T)> { T value; };
struct Unused<T> { int value = 0; };
interface Opaque<T> { void take(T value); };
struct Indirect<T> { std::unique_ptr<Opaque<T>> target; };
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        for (const SchemeOwner &owner :
             semantics.regionSchemeOwners(program.sourceGraph.entryUnit())) {
          if (owner.kind != SchemeOwner::Kind::Class)
            continue;
          const auto *type = semantics.model().findClassType(owner.id);
          if (!type)
            continue;
          const auto &parameters = semantics.regionScheme(owner).typeParameters;
          if (parameters.size() == 1)
            found[type->qualifiedName] = {parameters.front().signature,
                                          parameters.front().held};
        }
      });
  for (const auto &[name, expected] :
       std::map<std::string, std::pair<bool, bool>>{
           {"Call", {true, false}},
           {"Alias", {true, false}},
           {"Nested", {true, false}},
           {"Derived", {true, false}},
           {"Mixed", {true, true}},
           {"Pattern", {true, true}},
           {"Unused", {false, false}},
           {"Opaque", {false, false}},
           {"Indirect", {false, false}}}) {
    if (!found.contains(name) || found.at(name) != expected) {
      ++failures;
      std::cerr << "wrong signature occurrence: " << name << '\n';
    }
  }
  return failures;
}

GTI_UNIT_TEST(region_scheme_occurrence_origins) {
  using Origin = RegionSlotOrigin;
  int failed = 0;
  const bool ok = analyze(
      R"(
struct Writer<lifetime a> {
  std::string_view<a> value;
  Writer(std::string_view<a> value) : value(value) {}
};
struct Hidden {
  std::string_view value;
  Hidden(std::string_view value) : value(value) {}
  Hidden& self() mut { return this; }
};
using Alias<lifetime q> = Writer<q>;
using Fixed<lifetime q> = Writer<static>;
Writer& omitted(Writer& value) { return value; }
Writer<a>& promised<lifetime a>(Writer<a>& value) { return value; }
Writer<static>& static_result(Writer<static>& value) { return value; }
Alias<_>& aliased(Alias<_>& value) { return value; }
Fixed<_>& fixed_alias(Fixed<_>& value) { return value; }
Hidden& hidden(Hidden& value) { return value; }
Hidden<a>& hidden_promised<lifetime a>(Hidden<a>& value) { return value; }
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        for (const auto &[name, expected] :
             std::vector<std::pair<const char *, Origin>>{
                 {"omitted", Origin::Omitted},
                 {"promised", Origin::Promised},
                 {"static_result", Origin::Promised},
                 {"aliased", Origin::Omitted},
                 {"fixed_alias", Origin::Promised},
                 {"hidden", Origin::Omitted},
                 {"hidden_promised", Origin::Promised},
                 {"Hidden::self", Origin::Promised}}) {
          auto owner = ownerNamed(owners, SchemeOwner::Kind::Function, name,
                                  semantics.model());
          if (!owner) {
            ++failed;
            continue;
          }
          const auto &scheme = semantics.regionScheme(*owner);
          if (scheme.incomplete || !scheme.result ||
              scheme.result->arguments.size() != 1) {
            ++failed;
            std::cerr << name << ": missing result shape\n";
            continue;
          }
          const auto &object = scheme.result->arguments.front();
          if (object.regions.size() != 1 || object.slotOrigin(0) != expected) {
            ++failed;
            std::cerr << name << ": wrong occurrence origin\n";
          }
        }
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_origin_substitution) {
  using Origin = RegionSlotOrigin;
  RegionType open;
  open.erased = SemanticType(SemanticType::TypeParameter);
  open.erased.genericParameterId = 7;
  RegionType actual{.erased = SemanticType::StringView, .regions = {1}};
  actual.origins = {Origin::Omitted};
  RegionSubstitution bound;
  RegionBindingRemainder remainder;
  if (!bindRegionType(open, actual, bound, remainder) ||
      bound.types.at(7).slotOrigin(0) != Origin::Omitted)
    return 1;
  actual.origins = {Origin::Promised};
  if (!bindRegionType(open, actual, bound, remainder) ||
      !remainder.differing.empty() ||
      bound.types.at(7).slotOrigin(0) != Origin::Unknown)
    return 1;
  actual.origins.clear();
  if (actual.slotOrigin(0) != Origin::Unknown)
    return 1;
  actual.origins = {Origin::Omitted, Origin::Omitted};
  return actual.slotOrigin(0) != Origin::Unknown;
}

GTI_UNIT_TEST(region_scheme_origin_binder_shadow) {
  int failed = 0;
  const bool ok = analyze(
      R"(
import std.functional;
using Bound<lifetime q> =
    std::function_ref<for<lifetime q> int&<q>(int&<q>)>;
void shadow(Bound<_> function) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        auto owner = ownerNamed(owners, SchemeOwner::Kind::Function, "shadow",
                                semantics.model());
        if (!owner) {
          ++failed;
          return;
        }
        const auto &scheme = semantics.regionScheme(*owner);
        if (scheme.incomplete || scheme.parameters.size() != 1 ||
            scheme.parameters.front().arguments.size() != 1) {
          ++failed;
          return;
        }
        const auto &signature = scheme.parameters.front().arguments.front();
        const auto check = [&](const RegionType &callable) {
          if (callable.arguments.size() != 2)
            return false;
          for (const auto &argument : callable.arguments)
            if (argument.regions.size() != 1 ||
                argument.slotOrigin(0) != RegionSlotOrigin::Promised)
              return false;
          return true;
        };
        if (!check(signature) || signature.binder.empty())
          ++failed;
        std::vector<SchemeOutlives> required;
        auto instance = instantiateSignature(
            signature, [](SchemeRegion region) { return region + 100; },
            required);
        if (!instance.binder.empty() || !check(instance))
          ++failed;
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_origin_occurrence_identity) {
  int failed = 0;
  const bool ok = analyze(
      R"(
struct Writer<lifetime a> {
  std::string_view<a> value;
  Writer(std::string_view<a> value) : value(value) {}
};
struct Hidden { std::string_view value; Hidden(std::string_view v):value(v) {} };
struct Pair<T, U> {
  T first; U second;
  Pair(T first, U second):first(first),second(second) {}
};
struct Wrap<T> { T value; Wrap(T value):value(value) {} };
Wrap<Hidden,a>& nested<lifetime a>(Wrap<Hidden,a>& v) { return v; }
// This test inspects a declaration's lifetime spelling, not its body proof.
Pair<Writer<a>, Writer> mixed<lifetime a>(Writer<a>&<a> value);
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto result = [&](const char *name) -> const RegionType * {
          auto owner = ownerNamed(owners, SchemeOwner::Kind::Function, name,
                                  semantics.model());
          if (!owner)
            return nullptr;
          const auto &scheme = semantics.regionScheme(*owner);
          return scheme.incomplete || !scheme.result ? nullptr
                                                     : &*scheme.result;
        };
        const auto *nested = result("nested"), *mixed = result("mixed");
        if (!nested || nested->arguments.size() != 1 ||
            nested->arguments[0].arguments.size() != 1 ||
            nested->arguments[0].arguments[0].slotOrigin(0) !=
                RegionSlotOrigin::Promised)
          ++failed;
        if (!mixed || mixed->arguments.size() != 2) {
          ++failed;
          return;
        }
        const auto &left = mixed->arguments[0], &right = mixed->arguments[1];
        if (left.regions.size() != 1 || left.regions != right.regions ||
            left.slotOrigin(0) != RegionSlotOrigin::Promised ||
            right.slotOrigin(0) != RegionSlotOrigin::Omitted) {
          ++failed;
          std::cerr << "equal lifetime IDs lost distinct occurrence origins\n";
        }
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_origin_specialization) {
  int failed = 0;
  const bool ok = analyze(
      R"(
struct Slot<T, U> { std::string_view value; Slot(std::string_view v):value(v) {} };
struct Slot<void, U> { std::string_view value; Slot(std::string_view v):value(v) {} };
struct Use<T> { Slot<T, int> value; Use(Slot<T, int> v):value(v) {} };
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        auto owner = ownerNamed(owners, SchemeOwner::Kind::Class, "Use",
                                semantics.model());
        if (!owner) {
          ++failed;
          return;
        }
        const auto &scheme = semantics.regionScheme(*owner);
        if (scheme.incomplete || scheme.typeParameters.size() != 1 ||
            scheme.members.size() != 1) {
          ++failed;
          return;
        }
        RegionType original = scheme.members[0].type;
        if (original.regions.size() != 1) {
          ++failed;
          return;
        }
        original.origins = {RegionSlotOrigin::Omitted};
        RegionSubstitution substitution;
        substitution.types.emplace(scheme.typeParameters[0].id,
                                   RegionType{.erased = SemanticType::Void});
        SchemeRegion next = 100;
        auto selected = semantics.substituteRegionTypes(
            {original}, substitution, {}, [&] { return next++; });
        if (selected.incomplete || selected.types.size() != 1) {
          ++failed;
          return;
        }
        const auto &type = selected.types.front();
        if (type.erased.classId == original.erased.classId ||
            type.regions.size() != original.regions.size() ||
            type.slotOrigin(0) != RegionSlotOrigin::Unknown) {
          ++failed;
          std::cerr << "specialization kept a stale same-size origin mask\n";
        }
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_origin_placeholder) {
  int failed = 0;
  const bool ok = analyze(
      R"(
struct AliasOwner<T> { using Forward<lifetime q> = T<q>; };
void ordinary<T>(T value) {}
void promised<T, lifetime a>(T<a> value) {}
void omitted<T>(T<_> value) {}
void alias_promised<T, lifetime a>(AliasOwner<T>::Forward<a> value) {}
void alias_omitted<T>(AliasOwner<T>::Forward<_> value) {}
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        for (const char *name : {"ordinary", "promised", "omitted",
                                 "alias_promised", "alias_omitted"}) {
          const auto *owner = ownerNamed(owners, SchemeOwner::Kind::Function,
                                         name, semantics.model());
          if (!owner) {
            ++failed;
            continue;
          }
          const auto &scheme = semantics.regionScheme(*owner);
          if (scheme.incomplete || scheme.parameters.size() != 1 ||
              scheme.typeParameters.size() != 1) {
            ++failed;
            continue;
          }
          const bool promises =
              std::string_view(name).find("promised") != std::string_view::npos;
          const auto id = scheme.typeParameters[0].id;
          for (auto origin :
               {RegionSlotOrigin::Omitted, RegionSlotOrigin::Promised,
                RegionSlotOrigin::Unknown}) {
            RegionType actual{.erased = SemanticType::StringView,
                              .regions = {100}};
            actual.origins = {origin};
            RegionSubstitution substitution;
            substitution.types.emplace(id, actual);
            SchemeRegion next = 200;
            auto result = semantics.substituteRegionTypes(
                scheme.parameters, substitution, {}, [&] { return next++; });
            const auto wanted = promises ? RegionSlotOrigin::Promised : origin;
            if (result.incomplete || result.types.size() != 1 ||
                result.types[0].regions != actual.regions ||
                result.types[0].slotOrigin(0) != wanted) {
              ++failed;
              std::cerr << name << ": lost whole-type provenance constraint\n";
            }
          }
          // A first substitution may still leave a symbolic type parameter.
          for (bool existingPromise : {false, true}) {
            RegionType symbol;
            symbol.erased = SemanticType(SemanticType::TypeParameter);
            symbol.erased.genericParameterId = 10000;
            if (existingPromise)
              symbol.substitutionOrigin = RegionSlotOrigin::Promised;
            RegionSubstitution first;
            first.types.emplace(id, symbol);
            SchemeRegion next = 300;
            auto intermediate = semantics.substituteRegionTypes(
                scheme.parameters, first, {}, [&] { return next++; });
            if (intermediate.incomplete || intermediate.types.size() != 1) {
              ++failed;
              continue;
            }
            RegionType text{.erased = SemanticType::StringView,
                            .regions = {100}};
            text.origins = {RegionSlotOrigin::Omitted};
            RegionSubstitution second;
            second.types.emplace(10000, text);
            auto material = semantics.substituteRegionTypes(
                intermediate.types, second, {}, [&] { return next++; });
            const auto wanted = existingPromise || promises
                                    ? RegionSlotOrigin::Promised
                                    : RegionSlotOrigin::Omitted;
            if (material.incomplete || material.types.size() != 1 ||
                material.types[0].regions != text.regions ||
                material.types[0].slotOrigin(0) != wanted) {
              ++failed;
              std::cerr << name << ": lost a partial-substitution promise\n";
            }
          }
          // Each pack lane owns its origin; an underscore cannot erase a
          // promise in one lane because a different lane was omitted.
          for (std::size_t count : {0u, 1u, 2u}) {
            SchemeRegion next = 400;
            auto pack = semantics.freshRegionType(
                SemanticType::concreteTypePack(
                    id,
                    std::vector<SemanticType>(count, SemanticType::StringView)),
                [&] { return next++; });
            if (pack.incomplete || pack.types.size() != 1 ||
                pack.types[0].arguments.size() != count) {
              ++failed;
              continue;
            }
            for (std::size_t i = 0; i < count; ++i)
              pack.types[0].arguments[i].origins = {
                  i == 0 ? RegionSlotOrigin::Omitted
                         : RegionSlotOrigin::Promised};
            RegionSubstitution elements;
            elements.types.emplace(id, pack.types[0]);
            RegionType pattern = scheme.parameters[0];
            pattern.packExpansion = true;
            auto lanes = semantics.substituteRegionTypes(
                {pattern}, elements, {}, [&] { return next++; });
            if (lanes.incomplete || lanes.types.size() != count) {
              ++failed;
              continue;
            }
            for (std::size_t i = 0; i < count; ++i) {
              const auto wanted = i != 0 || promises
                                      ? RegionSlotOrigin::Promised
                                      : RegionSlotOrigin::Omitted;
              if (lanes.types[i].slotOrigin(0) != wanted ||
                  lanes.types[i].regions !=
                      pack.types[0].arguments[i].regions) {
                ++failed;
                std::cerr << name << ": mixed pack origins changed\n";
              }
            }
          }
        }
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_origin_generic_self) {
  int failed = 0;
  const bool ok = analyze(
      R"(
struct Wrap<T> {
  T value;
  Wrap(T value):value(value) {}
  Wrap<T>& self() mut { return this; }
};
int main() { return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto *owner = ownerNamed(owners, SchemeOwner::Kind::Function,
                                       "Wrap::self", semantics.model());
        if (!owner) {
          ++failed;
          return;
        }
        const auto &scheme = semantics.regionScheme(*owner);
        if (scheme.incomplete || !scheme.result ||
            scheme.typeParameters.size() != 1) {
          ++failed;
          return;
        }
        RegionType actual{.erased = SemanticType::StringView, .regions = {100}};
        actual.origins = {RegionSlotOrigin::Omitted};
        RegionSubstitution substitution;
        substitution.types.emplace(scheme.typeParameters[0].id, actual);
        SchemeRegion next = 200;
        auto result = semantics.substituteRegionTypes(
            {*scheme.result}, substitution, {}, [&] { return next++; });
        if (result.incomplete || result.types.size() != 1 ||
            result.types[0].arguments.size() != 1 ||
            result.types[0].arguments[0].arguments.size() != 1 ||
            result.types[0].arguments[0].arguments[0].regions !=
                actual.regions ||
            result.types[0].arguments[0].arguments[0].slotOrigin(0) !=
                RegionSlotOrigin::Promised)
          ++failed;
      });
  return failed + !ok;
}

GTI_UNIT_TEST(region_scheme_whole_type_bound_substitution) {
  int failures = 0;
  failures +=
      !analyze("int main() { return 0; }", [&](SemanticVisitor &semantics,
                                               const FrontendResult &) {
        const GenericParameterId parameter = 700;
        const std::vector<SchemeOutlives> bounds{{parameter, 9}};
        const auto check = [&](RegionType type,
                               std::vector<SchemeOutlives> expected,
                               bool incomplete = false) {
          RegionSubstitution substitution;
          substitution.types.emplace(parameter, std::move(type));
          const auto result =
              semantics.substituteRegionBounds(bounds, substitution);
          failures += result.incomplete.has_value() != incomplete ||
                      result.bounds != expected;
        };
        const RegionType integer{.erased = SemanticType::Int32};
        const RegionType text{.erased = SemanticType::StringView,
                              .regions = {3}};
        const RegionType permanent{.erased = SemanticType::StringView,
                                   .regions = {0}};
        check(integer, {});
        check(permanent, {});
        check(text, {{SchemeRegion{3}, 9}});
        check(RegionType{}, {}, true);
        check(RegionType{.erased = SemanticType::StringView}, {}, true);
        check(RegionType{.erased = SemanticType::Int32, .regions = {3}}, {},
              true);
        const auto pack = [&](std::vector<RegionType> parts) {
          std::vector<SemanticType> erased;
          for (const auto &part : parts)
            erased.push_back(part.erased);
          return RegionType{
              .erased = SemanticType::concreteTypePack(701, std::move(erased)),
              .arguments = std::move(parts)};
        };
        check(pack({}), {});
        check(pack({integer, permanent}), {});
        check(pack({text, integer,
                    RegionType{.erased = SemanticType::StringView,
                               .regions = {4}}}),
              {{SchemeRegion{3}, 9}, {SchemeRegion{4}, 9}});
        check(pack({integer, RegionType{}}), {}, true);
        auto missing = pack({integer, text});
        missing.arguments.pop_back();
        check(missing, {}, true);
        check(pack({integer, text}), {{SchemeRegion{3}, 9}});
        const auto unresolved =
            semantics.substituteRegionBounds(bounds, RegionSubstitution{});
        failures +=
            unresolved.incomplete.has_value() || unresolved.bounds != bounds;
      });
  return failures;
}

GTI_UNIT_TEST(region_scheme_whole_type_bound_binders) {
  int failures = 0;
  failures += !analyze(
      R"(
import std.functional;
using Bound = std::function_ref<for<lifetime q> int&<q>(int&<q>)>;
struct Hidden<lifetime a> { std::string_view<a> text; };
void typed<lifetime a>(Bound function, Hidden<a> object, int&<a> reference) {}
void captured(std::string_view text) {
  auto function = [text](int& value) -> int& {
    [[discard]] text.size();
    return value;
  };
  int n = 1;
  [[discard]] function(n);
}
int main() { captured("permanent"); return 0; }
)",
      [&](SemanticVisitor &semantics, const FrontendResult &program) {
        const GenericParameterId parameter = 700;
        const std::vector<SchemeOutlives> bounds{{parameter, 99}};
        const auto evaluate = [&](const RegionType &type) {
          RegionSubstitution substitution;
          substitution.types.emplace(parameter, type);
          return semantics.substituteRegionBounds(bounds, substitution);
        };
        const auto owners =
            semantics.regionSchemeOwners(program.sourceGraph.entryUnit());
        const auto *owner = ownerNamed(owners, SchemeOwner::Kind::Function,
                                       "typed", semantics.model());
        if (!owner) {
          ++failures;
          return;
        }
        const auto &scheme = semantics.regionScheme(*owner);
        if (scheme.incomplete || scheme.parameters.size() != 3 ||
            scheme.parameters[0].arguments.size() != 1) {
          ++failures;
          return;
        }
        const auto signature = scheme.parameters[0].arguments.front();
        if (signature.binder.empty()) {
          ++failures;
          return;
        }
        const auto bound = signature.binder.printable().regions.front();
        const auto good = evaluate(signature);
        failures += good.incomplete.has_value() || !good.bounds.empty();
        std::vector<SchemeOutlives> callRequirements;
        const auto instantiated = instantiateSignature(
            signature, [](SchemeRegion region) { return region + 3000; },
            callRequirements);
        const auto freeSignature = evaluate(instantiated);
        failures +=
            freeSignature.incomplete.has_value() ||
            freeSignature.bounds !=
                std::vector<SchemeOutlives>{{SchemeRegion{bound + 3000}, 99}};
        RegionSubstitution rename;
        for (const auto region : signature.binder.printable().regions)
          rename.regions.emplace(region, region + 1000);
        SchemeRegion next = 2000;
        const auto renamed = semantics.substituteRegionTypes(
            {signature}, rename, {}, [&] { return next++; });
        if (renamed.incomplete || renamed.types.size() != 1)
          ++failures;
        else {
          const auto result = evaluate(renamed.types.front());
          failures += result.incomplete.has_value() || !result.bounds.empty();
        }
        for (RegionType material :
             {RegionType{.erased = SemanticType::StringView,
                         .regions = {bound}},
              scheme.parameters[1], scheme.parameters[2]}) {
          material.binder = signature.binder;
          if (!material.regions.empty())
            material.regions.front() = bound;
          const auto bad = evaluate(material);
          failures += !bad.incomplete || !bad.bounds.empty();
        }
        // A sibling that has the same numeric ID as a callable binder stays
        // free.
        const RegionType sibling{.erased = SemanticType::StringView,
                                 .regions = {bound}};
        RegionType pack{.erased = SemanticType::concreteTypePack(
                            701, {signature.erased, sibling.erased}),
                        .arguments = {signature, sibling}};
        const auto siblings = evaluate(pack);
        failures += siblings.incomplete.has_value() ||
                    siblings.bounds != std::vector<SchemeOutlives>{{bound, 99}};
        std::size_t captures = 0;
        for (const auto &lambda : program.hir.lambdaInstances()) {
          if (lambda.type.lambdaCaptureTypes().empty())
            continue;
          const auto fresh =
              semantics.freshRegionType(lambda.type, [&] { return next++; });
          if (fresh.incomplete || fresh.types.size() != 1) {
            ++failures;
            continue;
          }
          auto actual = fresh.types.front();
          const auto result = evaluate(actual);
          if (result.incomplete || result.bounds.size() != 1) {
            ++failures;
            continue;
          }
          ++captures;
          // Its material environment cannot be hidden by a callable binder.
          actual.binder = signature.binder;
          const auto supplier = std::get<SchemeRegion>(result.bounds[0].longer);
          const std::function<void(RegionType &)> mask = [&](RegionType &part) {
            for (auto &region : part.regions)
              if (region == supplier)
                region = bound;
            for (auto &child : part.arguments)
              mask(child);
          };
          mask(actual);
          const auto bad = evaluate(actual);
          failures += !bad.incomplete || !bad.bounds.empty();
        }
        failures += captures != 1;
        const auto after = evaluate(signature);
        failures += after.incomplete.has_value() || !after.bounds.empty();
      },
      FrontendPhase::Hir);
  return failures;
}
