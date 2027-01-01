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

#include "gti/instance_identities.h"
#include "gti/semantic_core.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lang {

namespace regions {
class WrittenTypes;
}

class Expr;
class HirConstantInstances;
class Stmt;
class VariableDecl;

enum class IntrinsicKind;

// The classes of `gti_internal` that own the elements behind their raw pointer
// (LC-4). tests/unit/storage_capability.cpp pins what that needs of them.
inline constexpr std::array<std::string_view, 2> elementStorageClasses{
    "raw_buffer", "sparse_slots"};

// A reason of the RFC 0021 check to leave a body unsupported that no program
// should lead to starts with this.
inline constexpr std::string_view internalErrorReason = "internal error: ";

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

// What a callable signature binds. Each call through the value gets fresh
// regions for these; they are not caller lifetimes and must not reach the
// environment (LC-9). One named `this` is the borrow of the callable itself: a
// caller cannot choose it, so a conversion may assume nothing about how long
// it lasts.
//
// Without `bounds` the bound regions would look independent, so a call takes
// both through instantiateSignature, and nothing else gives them out.
class RegionBinder {
public:
  struct Description {
    // Scheme regions of kind Bound.
    std::vector<SchemeRegion> regions;
    // What each call requires of them, such as that every argument its result
    // may borrow outlives the result.
    std::vector<SchemeOutlives> bounds;

    friend bool operator==(const Description &, const Description &) = default;
  };

  [[nodiscard]] bool empty() const { return bound.regions.empty(); }
  // For showing a signature. A call has to use instantiateSignature.
  [[nodiscard]] const Description &printable() const { return bound; }

  friend bool operator==(const RegionBinder &, const RegionBinder &) = default;

private:
  friend struct RegionBinderContents;
  Description bound;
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
  // On a callable signature.
  RegionBinder binder;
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

// Combine all uses of a slot. Each step in variance inference may only
// retain or strengthen its constraints.
[[nodiscard]] RegionVariance joinRegionVariance(RegionVariance left,
                                                RegionVariance right);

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
  // `Args...`: it takes all the arguments that are left.
  bool pack = false;
  RegionVariance variance = RegionVariance::Unused;
  // In a class or enum scheme: some member can keep a value of this type, so
  // its slots stay the same for the object's life. When false, as for the
  // arguments of an erased callable, only signatures mention the parameter: a
  // Bound region that substitution puts in it is fresh at each method call.
  bool held = false;
  // A specialization pattern or stored member mentions this parameter through
  // a callable signature, transitively through classes, bases and payloads.
  // With !held this distinguishes signature-only slots from unused or opaque
  // ones.
  bool signature = false;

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
  // How many of them the declaration writes. They come first. The types show
  // the others wherever they are used, but a written one can be about a type
  // argument that nothing in the call has.
  std::size_t written = 0;

  // Functions, constructors, destructors and lambdas. For a constructor the
  // receiver is the object being built. A class or enum publishes its own open
  // type here: its regions and type parameters, or its argument patterns, in
  // the places where an application supplies them (see bindRegionType).
  std::optional<RegionType> receiver;
  std::vector<RegionType> parameters;
  std::optional<RegionType> result;
  // The lifetime of an async lambda's task. Its body never names it, so only
  // `declared` says that the task holds what the call was given.
  std::optional<SchemeRegion> task;

  // Classes and enums. A lambda lists its captures as fields.
  std::vector<SchemeMember> members;
  SchemeDestructor destructor;
  // LC-4: a class without any storage, as `std::less<K>`. A value of it says
  // nothing about its type arguments, so its unused parameters put no limit on
  // them, except where the type itself may not change: behind `mut` and in a
  // signature. Its own lifetimes still allow no change.
  bool storesNothing = false;
  // What reflection gives for a type, a member of it or a list of them, such as
  // `std::meta::method<T, 0>`. It names its type arguments and has no value of
  // them, so they can be types that nothing made concrete.
  bool describesType = false;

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

// What a binding leaves for its caller to relate.
struct RegionBindingRemainder {
  // `first` is what the substitution has for a place, or `static` where the
  // open type says so; `second` is what `actual` has there. They differ. A
  // parameter that occurs twice can only stand for one type.
  std::vector<std::pair<SchemeRegion, SchemeRegion>> differing;
  // What `actual`'s signatures require of regions that they bind and that the
  // substitution now holds.
  std::vector<SchemeOutlives> bounds;
};

// Records what `actual` supplies for each region and type parameter of `open`,
// the first occurrence of each, and adds what else has to hold to `remainder`.
// False means the shapes differ.
//
// This is never a check of a value: it only names regions. The flow of the
// value into the substituted type is still owed (LC-3).
[[nodiscard]] bool bindRegionType(const RegionType &open,
                                  const RegionType &actual,
                                  RegionSubstitution &substitution,
                                  RegionBindingRemainder &remainder);

// Adds the regions that two types of one shape have in the same place and that
// differ, those of `left` first. Signatures inside them have to bind and
// require the same. False means that they do not or that the shapes differ.
[[nodiscard]] bool
pairRegions(const RegionType &left, const RegionType &right,
            std::vector<std::pair<SchemeRegion, SchemeRegion>> &differing);

// One call through a callable's type: `signature` with a region from `fresh`,
// which is told the bound region it replaces, for each one it binds, and
// nothing bound. What the call requires is added to `required`.
[[nodiscard]] RegionType instantiateSignature(
    const RegionType &signature,
    const std::function<SchemeRegion(SchemeRegion bound)> &fresh,
    std::vector<SchemeOutlives> &required);

// Types that a use of a scheme produced, or why they cannot be described.
struct RegionTypes {
  std::vector<RegionType> types;
  std::optional<std::string> incomplete;
};

// The type that a body writes for a local, if it names a lifetime.
struct WrittenLocal {
  std::optional<RegionType> type;
  // `T<a>` says that all of `T` outlives `a`. The body has to show that.
  std::vector<SchemeOutlives> bounds;
  std::optional<std::string> incomplete;
};

// What an expression in a body writes about lifetimes.
struct WrittenRegions {
  // The class it constructs, the target of a cast, or the type before `::`.
  std::optional<RegionType> type;
  // Nothing is written for the class before `::`, but it has bases, and one of
  // them can supply the member and have its lifetimes written.
  bool inherits = false;
  // The type arguments and the lifetime arguments of a call, in order.
  std::vector<RegionType> arguments;
  std::vector<SchemeRegion> lifetimes;
  // The type arguments that the call leaves to their defaults, by position,
  // where the default names a lifetime. They count as written.
  std::vector<std::pair<std::size_t, RegionType>> defaults;
  // A bare type parameter can carry slots even when no lifetime was
  // written. Its identity is evidence only at a matching concrete call.
  std::vector<std::pair<std::size_t, GenericParameterId>> forwarded;
  // All type arguments of a call that writes no lifetime, if one of them has a
  // type parameter anywhere inside. Evidence only, like `forwarded`. One that
  // is computed from other types is `Unknown`.
  std::vector<RegionType> open;
  // As for a local.
  std::vector<SchemeOutlives> bounds;
  std::optional<std::string> incomplete;
};

// Supplies the next region of a use.
using RegionSource = std::function<SchemeRegion()>;

// Schemes on demand. Building one never changes the analysis, and a program
// that asks for none does none of this work.
// A body in generic code. It gets MIR only where something instantiates it.
struct GenericBody {
  std::string name;
  const Token *place = nullptr;
  // The declarations that an instance can name as its source.
  std::vector<const void *> sources;
};

// Semantic classification of a real storage declaration. An empty identity
// prevents persistence; it does not turn a mutable or thread-local object into
// immutable process storage. Concrete generic-static owner identity is added
// by the MIR inventory, separately from this declaration's identity.
struct RegionStorageDeclaration {
  std::string identity;
  bool mutableStorage = false;
  bool threadLocal = false;
  // Native declarations are not owned process roots; calls into C may access
  // them independently of the GTI callback family.
  bool foreignStorage = false;
};

class RegionSchemeProvider {
public:
  virtual ~RegionSchemeProvider() = default;

  [[nodiscard]] virtual std::optional<RegionStorageDeclaration>
  storageDeclaration(SymbolId) const {
    return std::nullopt;
  }
  [[nodiscard]] virtual std::optional<std::string>
  storageMemberIdentity(SymbolId) const {
    return std::nullopt;
  }

  // All in the program's own sources, in no order.
  [[nodiscard]] virtual std::vector<GenericBody> genericBodies() const {
    return {};
  }

  // What an analysis of the same sources in another build finds each instance
  // of `program` by.
  [[nodiscard]] virtual PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const = 0;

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
  // The same for the type of an instance, which no longer has the lifetimes
  // that were written. A callable's result that no parameter lends is `static`
  // in a signature by itself, and here it can have any lifetime.
  [[nodiscard]] virtual RegionTypes
  instanceRegionType(const SemanticType &type, const RegionSource &fresh) = 0;

  // The scheme of a lambda type. It is the lambda's own scheme except in
  // generic code where a capture's or the result's type is known only for one
  // instance. Then the lambda's own scheme is incomplete, and this one
  // describes the instance's type.
  [[nodiscard]] virtual const RegionScheme &
  lambdaScheme(const SemanticType &type) = 0;

  // The lifetimes that a body writes (LC-3). `body` is the innermost
  // declaration around them, so a closure's for what is inside it. A name has
  // its number in the scheme of `body`, an unwritten slot takes a region from
  // `fresh`, and in generic code the types are open. Nothing at all in the
  // answer means that no lifetime is written, not even through an alias. The
  // answer is incomplete where a type cannot be described, and where a closure
  // names a lifetime of the function or class around it.
  //
  // Both read the syntax they are given.
  //
  // The type written for a local. A parameter's is in its scheme.
  [[nodiscard]] virtual WrittenLocal
  writtenLocalType(const SchemeOwner &body, const VariableDecl &local,
                   const RegionSource &fresh) = 0;
  // What a call, a construction, a cast or a qualified name writes itself,
  // without its operands.
  [[nodiscard]] virtual WrittenRegions
  writtenRegions(const SchemeOwner &body, const Expr &expression,
                 const RegionSource &fresh) = 0;
  // The default of each type parameter of a function, as its own declaration
  // writes it, in order and as for a local. Empty where there is none, and no
  // answer where nobody can say what the declaration writes.
  [[nodiscard]] virtual std::optional<std::vector<std::optional<WrittenLocal>>>
  typeDefaults(const SchemeOwner &, const RegionSource &) {
    return std::nullopt;
  }

  // The functions that declare a compiler intrinsic. Several can declare one
  // operation for different types.
  [[nodiscard]] virtual std::vector<SchemeOwner>
  intrinsicDeclarations(IntrinsicKind kind) = 0;

  // The instances that the analysis evaluated constants from, if it kept them.
  [[nodiscard]] virtual const HirConstantInstances *constantInstances() const {
    return nullptr;
  }

  // Every type alias, class, enum, function, concept and conformance of the
  // program, in no particular order.
  [[nodiscard]] virtual std::vector<const Stmt *> declarations() = 0;

  // Where a check leaves what it read from them for the next check of the same
  // analysis. Null if there is none.
  [[nodiscard]] virtual std::shared_ptr<const regions::WrittenTypes> *
  keptWrittenTypes() {
    return nullptr;
  }
};

} // namespace lang
