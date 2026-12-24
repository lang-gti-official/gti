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
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace lang {

// Indexes RegionScheme::regions. Region 0 of every scheme is `static`.
using SchemeRegion = std::uint32_t;
inline constexpr SchemeRegion staticSchemeRegion = 0;

// A type with its regions. `erased` is the declared type before instance
// substitution; it may name type parameters.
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
  // must not reach the environment (LC-9).
  std::vector<SchemeRegion> binder;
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
  // these and slots
  // that arrive through a type argument can receive an inferred relation
  // (LC-7).
  Elided,
  // Bound by a callable signature inside the declaration; see
  // RegionType::binder.
  Bound,
};

struct SchemeRegionInfo {
  SchemeRegionKind kind = SchemeRegionKind::Elided;
  // The written name; empty for an elided region.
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

  friend bool operator==(const SchemeTypeParameter &,
                         const SchemeTypeParameter &) = default;
};

// `longer: shorter`.
struct SchemeOutlives {
  using Term = std::variant<SchemeRegion, GenericParameterId>;
  Term longer = staticSchemeRegion;
  SchemeRegion shorter = staticSchemeRegion;

  friend bool operator==(const SchemeOutlives &,
                         const SchemeOutlives &) = default;
};

// A stored part of a class or an enum payload element.
struct SchemeMember {
  enum class Kind : std::uint8_t { Field, Base, Payload };
  Kind kind = Kind::Field;
  // Field: its symbol. Base: its position. Payload: the variant.
  std::size_t selection = 0;
  // Payload only: the element's position in the variant.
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
  std::vector<SchemeRegionInfo> regions;
  std::vector<SchemeTypeParameter> typeParameters;

  // Declared `outlives` clauses and the bounds the types imply. Relations a
  // body needs and its signature does not write (LC-7) are not here: they
  // belong to one erased instance and relate individual slots, which can lie
  // inside type arguments, so the checker keeps them beside its instances.
  std::vector<SchemeOutlives> declared;

  // Functions, constructors, destructors and lambdas. For a constructor the
  // receiver is the object being built.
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

} // namespace lang
