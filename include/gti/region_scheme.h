#pragma once

// RFC 0021 lifetime schemes: the lifetimes of a declaration, kept for the
// borrow checker after semantic types erase them.
//
// Semantics builds one scheme for each declaration from its written types.
// The MIR region checker instantiates it. Nothing else reads it: schemes never
// affect overload choice, instance identity, layout or generated code.
//
// A scheme describes the generic declaration once. A concrete instance is that
// scheme with a region type substituted for each type parameter, so every use
// of one type parameter keeps the same regions (LC-2).

#include "gti/semantic_core.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lang {

enum class IntrinsicKind;

// Indexes RegionScheme::regions. Region 0 of every scheme is `static`.
using SchemeRegion = std::uint32_t;
inline constexpr SchemeRegion staticSchemeRegion = 0;

// `longer: shorter`.
struct SchemeOutlives {
  using Term = std::variant<SchemeRegion, GenericParameterId>;
  Term longer = staticSchemeRegion;
  SchemeRegion shorter = staticSchemeRegion;

  friend bool operator==(const SchemeOutlives &,
                         const SchemeOutlives &) = default;
};

// A type with its regions. `erased` is the declared type before instance
// substitution; it may name type parameters.
//
// A class definition written for exact arguments, such as `Box<int&>`, can
// appear with or without them. The regions they name are in `regions` as well.
//
// `regions` holds the slots this type constructor introduces (LC-1): one for a
// reference, a text view or an erased callable, a class's or enum's own regions
// in its declaration's order, and none for a type parameter. `arguments` is
// parallel to `erased.arguments` and carries the nested slots.
struct RegionType {
  SemanticType erased = SemanticType::Unknown;
  std::vector<SchemeRegion> regions;
  std::vector<RegionType> arguments;
  // On a callable signature: the scheme regions bound here, of kind Bound. Each
  // call through the value gets fresh ones; they are not caller lifetimes and
  // must not reach the environment (LC-9). One named `this` is the borrow of
  // the callable itself: a caller cannot choose it, so a conversion may assume
  // nothing about how long it lasts.
  std::vector<SchemeRegion> binder;
  // On a callable signature: what each call requires of the regions it binds,
  // such as that every argument its result may borrow outlives the result.
  // Without these the bound regions are independent.
  std::vector<SchemeOutlives> bounds;
  // This type repeats once for each element of the parameter packs it names.
  // An element's regions replace the pack parameter position by position, so
  // LC-2 holds for each element. In `RegionScheme::parameters` it stands for
  // that many consecutive parameters.
  bool packExpansion = false;

  friend bool operator==(const RegionType &, const RegionType &) = default;
};

enum class RegionVariance : std::uint8_t {
  // No storage uses the region. LC-4 allows no change, as for Invariant.
  Unused,
  Covariant,
  Contravariant,
  Invariant,
};

enum class SchemeRegionKind : std::uint8_t {
  Static,
  // Written by the declaration or its enclosing class.
  Declared,
  // Not written; elision or an unnamed stored reference introduced it. Only
  // these and slots that arrive through a type argument can receive an
  // inferred relation (LC-7). An elided region inside a type that repeats for
  // a parameter pack is a different region in each element.
  Elided,
  // Bound by a callable signature inside the declaration; see
  // RegionType::binder.
  Bound,
};

struct SchemeRegionInfo {
  SchemeRegionKind kind = SchemeRegionKind::Elided;
  // The written name; empty for an elided region, except `this` for the borrow
  // of a method's receiver.
  std::string name;
  // Meaningful in a class or enum scheme only.
  RegionVariance variance = RegionVariance::Unused;

  friend bool operator==(const SchemeRegionInfo &,
                         const SchemeRegionInfo &) = default;
};

// Everything reachable through a value of one type parameter. A relation that
// names it applies to every slot of the substituted type.
struct SchemeTypeParameter {
  GenericParameterId id = 0;
  RegionVariance variance = RegionVariance::Unused;
  // In a class or enum scheme: some member can keep a value of this type, so
  // its slots stay the same for the object's life. When false, as for the
  // arguments of an erased callable, only signatures mention the parameter: a
  // Bound region that substitution puts in it is fresh at each method call.
  bool held = false;

  friend bool operator==(const SchemeTypeParameter &,
                         const SchemeTypeParameter &) = default;
};

// A stored part of a class or an enum payload element.
struct SchemeMember {
  enum class Kind : std::uint8_t { Field, Base, Payload };
  Kind kind = Kind::Field;
  // Field: its symbol, or 0 for a capture that only an instance has. Base: its
  // position. Payload: the variant.
  std::size_t selection = 0;
  // Payload: the element's position in the variant. Capture: its position.
  std::size_t element = 0;
  RegionType type;

  friend bool operator==(const SchemeMember &, const SchemeMember &) = default;
};

struct SchemeOwner {
  enum class Kind : std::uint8_t {
    Function,
    Constructor,
    Destructor,
    Class,
    Enum,
    Lambda,
    // A global, static or thread-local variable.
    Variable,
  };
  Kind kind = Kind::Function;
  // The semantic identity of `kind`: FunctionId, ConstructorId, ClassId (also
  // for a destructor), EnumId, LambdaId or SymbolId.
  std::size_t id = 0;

  friend bool operator==(const SchemeOwner &, const SchemeOwner &) = default;
};

// What destroying a class value needs (LC-8). Members are judged by their own
// schemes in addition to this.
struct SchemeDestructor {
  // The class writes a destructor.
  bool written = false;
  // `[[unsafe_drop_unobserved]]`: that destructor neither reads nor writes
  // through anything the object borrows.
  bool unobserved = false;

  friend bool operator==(const SchemeDestructor &,
                         const SchemeDestructor &) = default;
};

struct RegionScheme {
  SchemeOwner owner;
  // In a class or enum scheme its own regions follow `static`, in the order of
  // `receiver->regions`; a member function's scheme starts with the same ones
  // under the same numbers.
  std::vector<SchemeRegionInfo> regions;
  std::vector<SchemeTypeParameter> typeParameters;

  // Declared `outlives` clauses and `[[unborrowed]]` parameters, and the bounds
  // the types imply. A relation that names an elided region of a type that
  // repeats for a pack holds for each element. Relations a
  // body needs and its signature does not write (LC-7) are not here: they
  // belong to one erased instance and relate individual slots, which can lie
  // inside type arguments, so the checker keeps them beside its instances.
  std::vector<SchemeOutlives> declared;

  // Functions, constructors, destructors and lambdas. For a constructor the
  // receiver is the object being built. A class or enum publishes its own open
  // type here: its regions and type parameters, or its argument patterns, in
  // the places where an application supplies them (see bindRegionType).
  std::optional<RegionType> receiver;
  std::vector<RegionType> parameters;
  std::optional<RegionType> result;

  // Classes and enums. A lambda lists its captures as fields.
  std::vector<SchemeMember> members;
  SchemeDestructor destructor;

  // Variables. Every region of the type is `static`.
  std::optional<RegionType> variable;

  // Why this declaration's lifetimes could not be described. A body that uses
  // an incomplete scheme is rejected (LC-10); it is never treated as having no
  // regions.
  std::optional<std::string> incomplete;

  friend bool operator==(const RegionScheme &, const RegionScheme &) = default;
};

// What one use of a declaration supplies for its regions and type parameters.
// A concrete parameter pack is a TypePack whose `arguments` are its elements.
struct RegionSubstitution {
  std::unordered_map<SchemeRegion, SchemeRegion> regions;
  std::unordered_map<GenericParameterId, RegionType> types;
  std::unordered_map<GenericParameterId, CompileTimeValue> values;
};

// Records what `actual` supplies for each region and type parameter of `open`.
// The first occurrence decides. False means the shapes differ.
[[nodiscard]] bool bindRegionType(const RegionType &open,
                                  const RegionType &actual,
                                  RegionSubstitution &substitution);

// Types that a use of a scheme produced, or why they cannot be described.
struct RegionTypes {
  std::vector<RegionType> types;
  // Arguments can select a specialization with slots of its own. Several of
  // the arguments' regions may supply such a slot; each of them outlives it.
  std::vector<SchemeOutlives> bounds;
  std::optional<std::string> incomplete;
};

// Supplies the next region of a use.
using RegionSource = std::function<SchemeRegion()>;

// Schemes on demand. Building one never changes the analysis, and a program
// that asks for none does none of this work.
class RegionSchemeProvider {
public:
  virtual ~RegionSchemeProvider() = default;

  [[nodiscard]] virtual const RegionScheme &
  regionScheme(const SchemeOwner &owner) = 0;

  // `types` with `substitution` applied: packs expand, and an associated type
  // whose arguments became concrete is replaced by the conformance's type. A
  // region without an entry in the substitution keeps its number, except that
  // each element of an expanded pack takes its own region from `fresh` for
  // every region listed in `repeated`.
  [[nodiscard]] virtual RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) = 0;

  // `type` with a region from `fresh` in every slot, for a value whose type
  // was not written.
  [[nodiscard]] virtual RegionTypes
  freshRegionType(const SemanticType &type, const RegionSource &fresh) = 0;

  // The scheme of a lambda type. It is the lambda's own scheme except in
  // generic code where a capture's or the result's type is known only for one
  // instance. Then the lambda's own scheme is incomplete, and this one
  // describes the instance's type.
  [[nodiscard]] virtual const RegionScheme &
  lambdaScheme(const SemanticType &type) = 0;

  // The functions that declare a compiler intrinsic. Several can declare one
  // operation for different types.
  [[nodiscard]] virtual std::vector<SchemeOwner>
  intrinsicDeclarations(IntrinsicKind kind) = 0;
};

} // namespace lang
