#pragma once

// Lifetime slots of concrete types (RFC 0021 LC-1, LC-2, LC-4, LC-8).
//
// A type's slots are one flat list: those its outermost constructor adds,
// then those of each type argument in order. The slots of a callable's
// signature are fresh at each call (LC-9) and are not in the list.
//
// Schemes are applied once for each concrete type or declaration instance,
// with slot numbers in place of regions; each use renames the numbers.

#include "gti/mir.h"
#include "gti/region_check.h"
#include "gti/region_intrinsic_flow.h"
#include "problem.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang::regions {

// In the slot of a callable's signature: each call chooses the lifetime (LC-9).
inline constexpr Region boundRegion = ~Region{0};
// Above it are the numbers for lifetimes in a type written in a body that
// neither the text nor the body's signature says.
inline constexpr Region unwrittenRegion = Region{1} << 30;

// Above this one: a lifetime from outside in a part of a type parameter that
// has no slots, such as the call of a closure. The body does not know which one
// it is. It is not `static`, each has a number of its own in this body, and it
// proves nothing. Where it would become a slot, as when a written signature is
// taken apart into its types, `flatten` reports it.
inline constexpr Region lostRegions = unwrittenRegion + unwrittenRegion / 2;
inline constexpr Region lastLostRegion = lostRegions + unwrittenRegion / 4;
[[nodiscard]] constexpr bool isLost(Region region) {
  return region > lostRegions && region <= lastLostRegion;
}

// A slot in a callable's signature says what a call takes or gives. A value
// whose slots are bound can be used where lifetimes from outside are named, if
// the place takes it as a whole (`Callable`). Behind a `mut` reference both
// sides have to be the same (`FixedCallable`).
enum class SlotKind : std::uint8_t {
  Value,
  Callable,
  FixedCallable,
  // A generic parameter mentioned only through signatures keeps its declared
  // variance when both values name outside lifetimes.
  CovariantCallable,
  ContravariantCallable,
  // The same in the signature of a callable that another signature takes or
  // gives. Who gets it can need it for any lifetime, so the slots that are
  // bound have to be the same.
  FixedCovariantCallable,
  FixedContravariantCallable
};
[[nodiscard]] constexpr bool isFixed(SlotKind kind) {
  return kind == SlotKind::FixedCallable ||
         kind == SlotKind::FixedCovariantCallable ||
         kind == SlotKind::FixedContravariantCallable;
}
[[nodiscard]] constexpr bool isCovariant(SlotKind kind) {
  return kind == SlotKind::CovariantCallable ||
         kind == SlotKind::FixedCovariantCallable;
}
[[nodiscard]] constexpr bool isContravariant(SlotKind kind) {
  return kind == SlotKind::ContravariantCallable ||
         kind == SlotKind::FixedContravariantCallable;
}

// A concrete type and the region in each of its slots.
struct Typed {
  SemanticType type = SemanticType::Unknown;
  std::vector<Region> regions;
};

// The parts of a class or enum value. Two different parts are disjoint.
[[nodiscard]] inline Projection fieldPart(SymbolId symbol) {
  return {Projection::Kind::Part, std::uint64_t{symbol} * 4};
}
[[nodiscard]] inline Projection basePart(std::size_t position) {
  return {Projection::Kind::Part, std::uint64_t{position} * 4 + 1};
}
[[nodiscard]] inline Projection payloadPart(std::size_t variant,
                                            std::size_t element) {
  return {Projection::Kind::Part,
          (std::uint64_t{variant} << 20 | element) * 4 + 2};
}

[[nodiscard]] inline Projection capturePart(std::size_t position) {
  return {Projection::Kind::Part, std::uint64_t{position} * 4 + 3};
}

struct TypeLayout {
  // Slots the constructor itself adds.
  std::size_t own = 0;
  std::size_t count = 0;
  // LC-4, composed through the type, for each slot.
  std::vector<RegionVariance> variance;
  std::vector<SlotKind> kinds;
  // For a slot that is only fixed because its class is not known to let a
  // signature change: that class, as a number in `TypeTable::carriers`.
  std::vector<std::size_t> carriers;
  // What such a slot is if that class lets the signature change after all.
  std::vector<SlotKind> whole;
  // Where each argument's slots start; for a closure, each capture's own.
  std::vector<std::size_t> offsets;
};

// Relations that a body needs of its callers: the longer and the shorter
// lifetime, by position in its signature.
using InferredRelations = std::vector<std::pair<std::size_t, std::size_t>>;

// A declaration's signature with a number for each lifetime, for one instance.
// Number 0 is `static`; number n is position n - 1.
// The reason for a type that still has a type parameter.
inline constexpr std::string_view openType =
    "a type the compiler did not make concrete";
// The reason for a closure that the program names and doesn't have.
inline constexpr std::string_view undefinedClosure =
    "a closure without its definition";
// Whether an open type is only that: it names type parameters of a declaration,
// and nothing in it is unknown.
[[nodiscard]] bool isOpenType(const SemanticType &type);

struct SignatureShape {
  std::optional<Typed> receiver;
  std::vector<Typed> parameters;
  std::optional<Typed> result;
  // The signature's lifetimes in a fixed order: the scheme's own, then the
  // slots of each type argument. Inferred relations name them by position.
  // LC-7: whether nothing written names the lifetime.
  std::vector<bool> unwritten;
  // Whether it is the written lifetime of the class that a constructor makes,
  // and no parameter names it. As long as `names`.
  std::vector<bool> ofClass;
  // The scheme's own come first, with the names they are written with.
  std::vector<std::string> names;
  std::vector<std::pair<Region, Region>> declared;
  // The slots of type arguments that something in `declared` is about and that
  // no input has. Only what the call writes says what they are.
  std::vector<Region> hidden;
  // Slots in the signatures of callables that the body only hands on: those of
  // its type arguments, and that of the callable a constructor makes. It holds
  // for any lifetimes there, except for what it needs of them. Such a slot can
  // also be bound.
  std::vector<Region> generic;
  // Whether some of them belong to a type argument or a capture.
  bool passesCallables = false;
  // The parameters that come from a pack: the first, and how many.
  std::optional<std::pair<std::size_t, std::size_t>> pack;
  // A method that takes its parameters from an erased callable's signature.
  bool callable = false;
  // Receiver occurrences bound inside its callable type that also reach
  // material formal arguments. Diagnostic provenance only, before numbering.
  std::vector<std::size_t> invocationSlots;
  // Receiver slots that only the signature of a callable names, where a
  // parameter has the lifetime that a call chooses for it.
  std::vector<std::size_t> chosenSlots;
  // What an argument of such a call or of a virtual one owes the lifetime that
  // the type of the callable or object names there: the longer and the shorter
  // one. An argument that gives a borrow has the longer one, one that takes a
  // borrow the shorter. An override may rely on it.
  std::vector<std::pair<Region, Region>> askedOfCall;

  // LC-7: the lifetimes that an input brings, rather than only the result.
  std::vector<bool> input;

  // LC-3: what the program can write for this signature, with numbers as
  // above. The slots of the type arguments a call can write, in order; a pack
  // takes all that are left. Then the lifetimes it can write, and the slots of
  // the class before the `::` of a static member.
  struct Argument {
    GenericParameterId parameter = 0;
    // Only a direct T* result can use this argument as its whole pointee.
    bool returnedPointee = false;
    bool canonical = false;
    std::vector<Region> regions;
    bool pack = false;
  };
  std::vector<Argument> arguments;
  std::vector<Region> lifetimes;
  std::optional<std::vector<Region>> owner;
  // What the scheme's lifetimes and type parameters are inside the body.
  RegionSubstitution substitution;

  // Whether a body could relate an unwritten lifetime at all. A checked body
  // shows whether it does.
  [[nodiscard]] bool mayRelate() const {
    return std::find(unwritten.begin(), unwritten.end(), true) !=
           unwritten.end();
  }

  // Whether an unresolved relation inside a present body can affect the
  // caller's own verdict. The linked program still needs both judgments.
  [[nodiscard]] bool mayBeDoubted() const {
    return mayRelate() || (result && !result->regions.empty());
  }

  // Whether the callers can have to provide that a position is `static`, or
  // outlives another one (LC-7). A slot of a type argument is their choice in
  // any case. `K(int& x)` may need `x` to outlive the `a` of its `K<a>`, and
  // `K<lifetime b>(int&<b> x)` has to say so.
  [[nodiscard]] bool inferableStatic(std::size_t longer) const {
    if (longer >= names.size())
      return true;
    return unwritten[longer] && input[longer];
  }
  [[nodiscard]] bool inferableOutlives(std::size_t longer,
                                       std::size_t shorter) const {
    return unwritten[shorter] ||
           (shorter < ofClass.size() && ofClass[shorter] && unwritten[longer]);
  }
  // All that a body with this signature could ask of its callers.
  [[nodiscard]] InferredRelations everyNeed() const {
    InferredRelations needs;
    for (std::size_t longer = 0; longer < unwritten.size(); ++longer) {
      if (inferableStatic(longer))
        needs.emplace_back(longer, staticSlotPosition);
      for (std::size_t shorter = 0; shorter < unwritten.size(); ++shorter)
        if (longer != shorter && inferableOutlives(longer, shorter))
          needs.emplace_back(longer, shorter);
    }
    return needs;
  }
};
// How a message calls a lifetime of a signature, by its position there.
[[nodiscard]] std::string lifetimeName(const SignatureShape &signature,
                                       std::size_t position);

// What one compiler operation does with the borrows of its inputs, for one set
// of concrete types (LC-3). Number n is the n-th slot of the parameters, in
// order, and then of the result; 0 is `static`.
struct IntrinsicShape {
  std::vector<Typed> parameters;
  Typed result;
  // Of the declaration, where the operation has one that says something.
  std::optional<SignatureShape> signature;
  std::vector<std::pair<Region, Region>> relations;
  std::vector<std::pair<Region, Region>> callableIdentities;
  // What enters a place, and that place.
  std::vector<std::pair<Typed, Typed>> moves;
  // The object made from the inputs that follow the first `firstArgument`.
  std::optional<Typed> construction;
  std::size_t firstArgument = 0;
  // Slots of the result that come from an untyped address.
  std::vector<Region> unverified;
  // Why its borrows cannot be described. It may still take and give none.
  std::optional<std::string> incomplete;
};

class TypeTable {
public:
  // `report` receives why a type or scheme is not supported (LC-10).
  using Report = std::function<void(std::string)>;

  using BodyKey = std::pair<MirBodyKind, std::size_t>;
  using ClassQueries = std::map<BodyKey, RegionClassQueries>;
  TypeTable(const MirProgram &program, RegionSchemeProvider &schemes,
            bool trackClasses = false);

  // Only enabled when comparing build records. The consumer is selected
  // for each generation and override check, including repeated rounds.
  void observeClasses(BodyKey key) { consumer = key; }
  [[nodiscard]] ClassQueries classQueries() const;

  void setReport(Report value) { report = std::move(value); }
  // Whether this is the program of a constant. See `Generator::onlyNames`.
  bool staged = false;

  // Declaration facts are cached independently of each body's access modes.
  [[nodiscard]] const std::optional<RegionStorageDeclaration> &
  globalStorage(SymbolId, const HirProgram &);
  [[nodiscard]] std::optional<RegionGlobalProjection>
  globalProjection(const Projection &);

  [[nodiscard]] const RegionScheme *scheme(SchemeOwner::Kind kind,
                                           std::size_t id);
  [[nodiscard]] const TypeLayout &layout(const SemanticType &type);
  // Whether `type` is what reflection gives for its arguments, which has no
  // value of them.
  [[nodiscard]] bool describes(const SemanticType &type) {
    const RegionScheme *scheme =
        type.kind == SemanticType::Class ? declaration(type) : nullptr;
    return scheme && scheme->describesType;
  }
  [[nodiscard]] std::size_t slots(const SemanticType &type) {
    return layout(type).count;
  }

  // Nothing should lead here. The body is unsupported, and the report names an
  // internal error.
  void defect(const std::string &what) {
    fail(std::string(internalErrorReason) + what);
  }

  // The slots leave out what a callable's signature names. That loses nothing
  // where the signature binds it, as if nothing were written: such a lifetime
  // is new at each call. A caller's or class's own lifetime, a `static` one or
  // a written relation would be lost without a word, so it is reported
  // (LC-10). `fresh` are the lifetimes that an enclosing signature binds.
  // With `outside`, the slots keep the first two, and only a relation that is
  // not the unwritten signature's is reported.
  void checkSignatures(const RegionType &type,
                       const std::unordered_set<Region> &fresh = {},
                       bool outside = false);

  // LC-4: what a value of one type requires when it enters a place of a type
  // with the same slots. False when they differ.
  template <class Relate>
  [[nodiscard]] bool flows(const Typed &from, const Typed &to,
                           const Relate &relate) {
    bool kinds = true;
    return flows(from, to, relate,
                 [&](Region given, Region place, SlotKind kind) {
                   kinds &= joinCallables(given, place, kind, relate);
                 }) &&
           kinds;
  }
  // Two slots in callables' signatures. What a call takes can be for a shorter
  // lifetime than the place names, and what it gives for a longer one. Where
  // that is not known, lifetimes from outside have to be the same. False if the
  // callable is needed for any lifetime and has one.
  template <class Relate>
  [[nodiscard]] static bool joinCallables(Region from, Region to, SlotKind kind,
                                          const Relate &relate) {
    if (from == to)
      return true;
    if (to == boundRegion)
      return false;
    if (from == boundRegion)
      return !isFixed(kind);
    if (!isContravariant(kind))
      relate(from, to);
    if (!isCovariant(kind))
      relate(to, from);
    return true;
  }
  template <class Relate, class Callable>
  [[nodiscard]] bool flows(const Typed &from, const Typed &to,
                           const Relate &relate, const Callable &callable) {
    const TypeLayout &outer = layout(to.type);
    if (from.regions.size() != to.regions.size() ||
        outer.count != to.regions.size())
      return false;
    for (std::size_t i = 0; i < to.regions.size(); ++i) {
      const RegionVariance variance = outer.variance[i];
      if (outer.kinds[i] != SlotKind::Value) {
        callable(from.regions[i], to.regions[i],
                 outer.carriers[i] != 0 && !fixes(outer.carriers[i])
                     ? outer.whole[i]
                     : outer.kinds[i]);
        continue;
      }
      if (variance != RegionVariance::Contravariant)
        relate(from.regions[i], to.regions[i]);
      if (variance != RegionVariance::Covariant)
        relate(to.regions[i], from.regions[i]);
    }
    return true;
  }

  // What a class's own clauses say about the slots of an object.
  [[nodiscard]] std::vector<std::pair<Region, Region>>
  bounds(const Typed &object);

  // The signature of one instance; null when it cannot be described.
  [[nodiscard]] const SignatureShape *
  signature(SchemeOwner owner, MirBodyKind kind, std::size_t instance,
            const SemanticType *object,
            const std::vector<SemanticType> &typeArguments,
            const std::vector<SemanticType> &parameters,
            const SemanticType *result);

  // From now on the signatures inside type arguments of this body are for any
  // lifetime: it calls one with what its caller can't name.
  void bindCallables(MirBodyKind kind, std::size_t instance);
  void unbindCallables(MirBodyKind kind, std::size_t instance);
  // Bodies that ask something of the callables in their type arguments, and
  // were also judged and accepted with those for any lifetime.
  void setAlsoForAny(const BodyKey &body, bool any) {
    if (any)
      forAny.insert(body);
    else
      forAny.erase(body);
  }
  [[nodiscard]] bool alsoForAny(const BodyKey &body) const {
    return forAny.contains(body);
  }
  [[nodiscard]] bool bindsCallables(MirBodyKind kind,
                                    std::size_t instance) const;
  // What a virtual method or a destructor asks of the callables inside its
  // object. Its own signature takes them for any lifetime, and neither a call
  // through a base nor the end of an object can check that. So whoever makes
  // the object does. The slots are the object's.
  struct CreationNeeds {
    // Must be for any lifetime.
    std::set<std::size_t> any;
    // The second is `staticSlotPosition` for `static`.
    std::set<std::pair<std::size_t, std::size_t>> outlives;

    friend bool operator==(const CreationNeeds &,
                           const CreationNeeds &) = default;
  };
  void setCreationNeeds(const BodyKey &body, CreationNeeds needs) {
    if (const auto owner = ownerOf(body))
      creationNeeds[*owner].insert_or_assign(body, std::move(needs));
  }
  // The needs of the virtual methods and the destructor that this class itself
  // has.
  void
  eachCreationNeeds(HirClassInstanceId object,
                    const std::function<void(const CreationNeeds &)> &visit);
  // An object that a value of some type is, holds or leads to, of a class that
  // has a virtual method or a destructor. Behind a pointer it can also be of a
  // derived class: what that class needs was asked where the object was
  // converted.
  struct NamedObject {
    HirClassInstanceId id = 0;
    std::vector<Region> regions;

    friend bool operator==(const NamedObject &, const NamedObject &) = default;
  };
  // With slot numbers, counted from 1, for regions.
  [[nodiscard]] const std::vector<NamedObject> &
  namedObjects(const SemanticType &type);
  // What the destructors of the objects that a value of this type is or owns
  // take for granted about their lifetimes: the first outlives the second. Slot
  // numbers, counted from 1. Whoever ends such a value shows this, and a
  // destructor may count on nothing else, so the two cannot differ. What is
  // only behind a reference or a pointer that no destructor owns is not the
  // value's to end: whoever ends that has it as a value of its own or replaces
  // it through the reference, and shows it there.
  [[nodiscard]] const std::vector<std::pair<Region, Region>> &
  ownedBounds(const SemanticType &type) {
    return ownedObjects(type).bounds;
  }
  // Judge this one of them, or no one, as if its object had the lifetimes
  // that it was made with.
  void setAsCreated(std::optional<BodyKey> body) {
    asCreated = std::move(body);
  }
  // The class of a method or of a destructor.
  [[nodiscard]] std::optional<HirClassInstanceId>
  ownerOf(const BodyKey &method) const;
  // Whether a call through a base can run this body.
  [[nodiscard]] bool dispatches(MirBodyKind kind, std::size_t instance) const;
  // How many callables were found to fix no lifetime because no class of the
  // program that derives from an interface does. One more class can.
  [[nodiscard]] std::size_t answeredByDerived() const { return belowAnswers; }

  // That of a closure's call, with the closure as its receiver.
  [[nodiscard]] const SignatureShape *
  signature(const MirLambdaInstance &closure);

  [[nodiscard]] const IntrinsicShape &
  intrinsic(IntrinsicKind kind, const std::vector<SemanticType> &parameters,
            const SemanticType &result);

  // LC-7, LC-9: one call through a value of the callable type `signature`, as
  // if nothing were written in it. Each lifetime has a number of its own, and
  // `declared` is what the signature says about them.
  [[nodiscard]] const SignatureShape *callable(const SemanticType &signature);
  // The same where nothing but the written signature says what is called, as
  // for a C function: an unwritten result then depends on the arguments.
  [[nodiscard]] const SignatureShape *
  writtenCallable(const SemanticType &signature);

  // LC-3: a type written in a body with this signature, for its instance. Its
  // own lifetimes have numbers beyond the signature's. `local` is the type of
  // the variable that it is written for.
  [[nodiscard]] std::optional<Typed>
  written(const SignatureShape &body, const RegionType &type,
          const SemanticType *local = nullptr);
  // What written bounds ask of that instance: one lifetime outlives another.
  [[nodiscard]] std::vector<std::pair<Region, Region>>
  writtenBounds(const SignatureShape &body,
                const std::vector<SchemeOutlives> &bounds);

  [[nodiscard]] Typed argument(const Typed &value, std::size_t index);
  [[nodiscard]] Typed referent(const Typed &reference) {
    return argument(reference, 0);
  }
  [[nodiscard]] Typed field(const Typed &object, SymbolId symbol);
  [[nodiscard]] Typed payload(const Typed &object, std::size_t variant,
                              std::size_t element);
  // The payload element a pattern or projection symbol names.
  [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>>
  payloadOf(SymbolId symbol) const;
  [[nodiscard]] Typed base(const Typed &object, std::size_t position);
  [[nodiscard]] std::vector<std::pair<SchemeMember, Typed>>
  members(const Typed &object);

  // What a closure keeps for capture `index`: the value, or a reference.
  [[nodiscard]] std::size_t captures(const SemanticType &closure) const;
  [[nodiscard]] Typed capture(const Typed &closure, std::size_t index);

  // Whether two closures hold the same variables in the same way.
  [[nodiscard]] bool sameCaptures(const SemanticType &one,
                                  const SemanticType &other) const;
  // Whether it is `std::task<T>`.
  [[nodiscard]] bool isTask(const SemanticType &type) const;
  // The slots a value's destruction may observe (LC-8).
  [[nodiscard]] const std::vector<bool> &observed(const SemanticType &type);
  // The parts of a value whose own destructor may write through references
  // the part holds, as paths from the value.
  [[nodiscard]] const std::vector<std::vector<Projection>> &
  writingParts(const SemanticType &type);
  [[nodiscard]] bool destroys(const SemanticType &type) {
    return !writingParts(type).empty();
  }
  // Reports a value whose cleanup in MIR runs a destructor of the program's
  // that `destroys` does not know of. MIR has it from the classes as they are
  // built, not from the lifetimes that a declaration states.
  void checkDestruction(const MirDropType &dropped);

private:
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  template <class Value>
  using ByType = std::unordered_map<SemanticType, Value, TypeHash>;

  using Members = std::vector<std::pair<SchemeMember, Typed>>;

  const MirProgram &program;
  RegionSchemeProvider &schemes;
  const bool trackClasses;
  Report report;
  std::map<SymbolId, std::optional<RegionStorageDeclaration>> globalStorages;
  std::map<SymbolId, std::optional<std::string>> globalMembers;
  std::optional<PersistentInstanceIdentities> storageInstances;

  ByType<TypeLayout> layouts;
  // Members with slot numbers, counted from 1, for regions.
  ByType<Members> memberShapes;
  // Slots in signatures that one region stands for there.
  ByType<std::vector<std::pair<std::size_t, std::size_t>>> joinedSlots;
  // A member as this object has it.
  [[nodiscard]] Typed memberOf(const Typed &object, const Typed &shape);
  // Classes that take a signature as their argument, from 1.
  std::vector<SemanticType> carriers;
  // Whether an object of such a class keeps what its signature names where
  // another holder of it could change it.
  [[nodiscard]] bool fixes(std::size_t carrier);
  // The normal answer stays a bool. Store the supporting observations
  // only when requested and only for carriers with something to report.
  struct Lookup {
    bool incomplete = false;
    // Classes that derive from another were looked for.
    bool below = false;
    RegionClassQueries::Instances queries;
  };
  std::size_t belowAnswers = 0;
  std::map<std::size_t, Lookup> lookups;
  std::optional<BodyKey> consumer;
  std::map<BodyKey, std::set<std::size_t>> consulted;
  std::map<std::size_t, bool> fixing;
  void findFixed(const Typed &value, bool base, std::vector<Typed> &met,
                 Lookup &result, const std::function<void(Region)> &mark);
  void findFixedBelow(const Typed &value, std::vector<Typed> &met,
                      Lookup &result, const std::function<void(Region)> &mark);
  ByType<std::vector<NamedObject>> named;
  ByType<std::set<std::string>> namedFailures;
  std::optional<std::set<HirClassInstanceId>> demanding;
  // Whether a body of the class can run that no call names.
  [[nodiscard]] bool demands(HirClassInstanceId id);
  struct NamedSearch {
    std::vector<NamedObject> found;
    ByType<std::set<std::vector<Region>>> seen;
    ByType<std::set<std::vector<Region>>> seenDestroyed;
    std::size_t objects = 0;
    // The declarations of the classes around the part that is looked at.
    std::map<std::size_t, std::size_t> around;
  };
  void findNamed(const Typed &value, NamedSearch &search);
  struct OwnedObjects {
    std::vector<std::pair<Region, Region>> bounds;
    std::set<HirClassInstanceId> classes;
  };
  const OwnedObjects &ownedObjects(const SemanticType &type);
  // That every destructor the cleanup runs is one that `ownedBounds` counted.
  void checkOwned(const MirDropType &dropped);
  ByType<OwnedObjects> owned;
  ByType<std::set<std::string>> ownedFailures;
  // `destroyed` is whether a destructor can end what a pointer leads to.
  void findOwned(const Typed &value, NamedSearch &search, bool destroyed);
  ByType<std::vector<bool>> observations;
  ByType<std::vector<std::vector<Projection>>> writers;
  std::map<std::pair<std::vector<HirDestructorInstanceId>, bool>, bool>
      cleanups;
  std::unordered_map<SymbolId, std::pair<std::size_t, std::size_t>> payloads;
  std::set<BodyKey> binding;
  // Also by whether the body is in `binding`.
  std::map<std::pair<BodyKey, bool>, std::optional<SignatureShape>> signatures;
  std::map<HirClassInstanceId, std::map<BodyKey, CreationNeeds>> creationNeeds;
  std::optional<BodyKey> asCreated;
  std::set<BodyKey> forAny;
  ByType<std::optional<SignatureShape>> callables;
  ByType<std::set<std::string>> callableFailures;
  ByType<std::optional<SignatureShape>> writtenCallables;
  ByType<std::set<std::string>> writtenCallableFailures;
  // Why a cached signature or member list is not supported.
  std::map<std::pair<BodyKey, bool>, std::set<std::string>> signatureFailures;
  [[nodiscard]] std::optional<SignatureShape>
  makeCallable(const SemanticType &signature, bool written);
  // By the parameters' types, then the result's, as one pack.
  std::map<IntrinsicKind, ByType<IntrinsicShape>> intrinsics;
  ByType<std::set<std::string>> typeFailures;
  ByType<std::set<std::string>> layoutFailures;
  ByType<std::set<std::string>> observationFailures;
  ByType<std::set<std::string>> writerFailures;

  // The table's answer for a type, made once. What could not be told about
  // the type is reported to every body that asks.
  template <class Value, class Make>
  const Value &remember(ByType<Value> &known,
                        ByType<std::set<std::string>> &failures,
                        const SemanticType &type, const Make &make) {
    if (!known.contains(type)) {
      std::set<std::string> reasons;
      const Report outer = std::exchange(report, [&](std::string reason) {
        reasons.insert(std::move(reason));
      });
      Value made = make();
      report = outer;
      known.try_emplace(type, std::move(made));
      if (!reasons.empty())
        failures.emplace(type, std::move(reasons));
    }
    if (const auto found = failures.find(type); found != failures.end())
      for (const std::string &reason : found->second)
        fail(reason);
    return known.at(type);
  }

  void fail(std::string reason) {
    if (report)
      report(std::move(reason));
  }
  [[nodiscard]] const SignatureShape *
  signature(const BodyKey &body,
            const std::function<std::optional<SignatureShape>()> &make);
  [[nodiscard]] TypeLayout makeLayout(const SemanticType &type);
  [[nodiscard]] const RegionScheme *declaration(const SemanticType &type);
  [[nodiscard]] const Members &memberShape(const SemanticType &type);
  [[nodiscard]] Members makeMembers(const SemanticType &type);
  [[nodiscard]] std::optional<SignatureShape>
  makeSignature(const RegionScheme &scheme, const SemanticType *object,
                const std::vector<SemanticType> &typeArguments,
                const std::vector<SemanticType> &parameters,
                const SemanticType *result, bool binds = false,
                bool dispatched = false);
  [[nodiscard]] IntrinsicShape
  makeIntrinsic(IntrinsicKind kind, const std::vector<SemanticType> &parameters,
                const SemanticType &result);
  [[nodiscard]] std::optional<SignatureShape>
  declarationShape(const RegionScheme &declared, const IntrinsicUse &use);
  // The regions of `type` in slot order. `numbered` keeps those that a
  // signature binds.
  void flatten(const RegionType &type, std::vector<Region> &regions,
               bool numbered = false);
  [[nodiscard]] std::optional<Typed>
  concrete(const RegionType &type, const SemanticType &actual,
           const std::unordered_set<Region> &fresh);
  // Marks what destroying one value observes. A type can own another value of
  // itself; what that one observes is in the marks already if it was met with
  // the same lifetimes, so the marks end as the least set that covers all.
  struct Observation {
    std::function<void(Region)> mark;
    std::vector<std::tuple<SemanticType, std::vector<Region>, bool>> met;
    // How often each declaration is around the part that is looked at.
    std::map<std::size_t, std::size_t> around;
    bool tooDeep = false;
  };
  [[nodiscard]] bool open(const SemanticType &type) const;
  // Whether the object is of exactly its type is unknown behind an owner.
  void observe(const Typed &value, bool exact, Observation &into);
  // Whether destroying the value runs a destructor of the program's.
  bool runsDestructor(const Typed &value, std::vector<SemanticType> &met,
                      std::size_t depth);
  // For a destructor written `[[unsafe_drop_unobserved]]`: what it may destroy
  // beside the members, and whether that runs a destructor of the program's.
  struct Unseen {
    Typed object;
    // It is of exactly this type, not of a class derived from it.
    bool exact = false;
  };
  std::vector<Unseen> destroyedUnseen(const Typed &value);
  bool destroysUnseen(const Typed &value, std::vector<SemanticType> &met,
                      std::size_t depth);
  void findWriters(const Typed &value, std::vector<Projection> &path,
                   std::vector<std::size_t> &classes,
                   std::vector<std::vector<Projection>> &found);
  [[nodiscard]] bool cleanupRuns(const MirDropType &dropped);
};

// All of a signature that relations between its positions depend on, as text.
[[nodiscard]] std::string numbering(const SignatureShape &signature);

[[nodiscard]] bool sameShape(const SemanticType &a, const SemanticType &b);
[[nodiscard]] Typed renamed(const Typed &shape,
                            const std::vector<Region> &regions);

} // namespace lang::regions
