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
  // Not written; elision or an unnamed stored reference introduced it.
  Elided,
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
  };
  Kind kind = Kind::Function;
  // The semantic identity of `kind`: FunctionId, ConstructorId, ClassId (also
  // for a destructor), EnumId or LambdaId.
  std::size_t id = 0;

  friend bool operator==(const SchemeOwner &, const SchemeOwner &) = default;
};

struct RegionScheme {
  SchemeOwner owner;
  std::vector<SchemeRegionInfo> regions;
  std::vector<SchemeTypeParameter> typeParameters;

  // Declared `outlives` clauses and the bounds the types imply.
  std::vector<SchemeOutlives> declared;
  // Relations a body needs that its signature does not write (LC-7). The
  // checker produces them; semantics leaves them empty.
  std::vector<SchemeOutlives> inferred;

  // Functions, constructors, destructors and lambdas.
  std::optional<RegionType> receiver;
  std::vector<RegionType> parameters;
  std::optional<RegionType> result;

  // Classes and enums. A lambda lists its captures as fields.
  std::vector<SchemeMember> members;

  // Why this declaration's lifetimes could not be described. A body that uses
  // an incomplete scheme is rejected (LC-10); it is never treated as having no
  // regions.
  std::optional<std::string> incomplete;

  friend bool operator==(const RegionScheme &, const RegionScheme &) = default;
};

} // namespace lang
