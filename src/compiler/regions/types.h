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
  ContravariantCallable
};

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
  // Where each argument's slots start; for a closure, each capture's own.
  std::vector<std::size_t> offsets;
};

// Relations that a body needs of its callers: the longer and the shorter
// lifetime, by position in its signature.
using InferredRelations = std::vector<std::pair<std::size_t, std::size_t>>;

// A declaration's signature with a number for each lifetime, for one instance.
// Number 0 is `static`; number n is position n - 1.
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

  // Eligible callable input occurrences, before their generic identities are
  // collapsed to boundRegion. Input 0 is the receiver; parameters start at 1.
  struct RankInput {
    std::size_t input = 0;
    std::size_t slot = 0;
    Region identity = 0;
    friend bool operator==(const RankInput &, const RankInput &) = default;
  };
  std::vector<RankInput> rankInputs;
  std::vector<RankInput> invocationInputs;

  // Comparison only. Raw identities of receiver slots quantified entirely
  // within the implementation, before numbering loses binder identity.
  std::vector<RankInput> privateReceiverBinders;
  // Independent flattening of the fresh object, excluding its receiver borrow.
  std::vector<Region> privateReceiverObject;

  // Observation only: an interface's class type arguments, not the method's
  // own generics. Identities precede numbering and callable-rank collapse.
  // This is not an LC-7 permission or an override assumption. A concrete
  // override needs a separate projection for each interface/base path.
  // A pack can contain lanes without any lifetime slots. Keep the widths
  // rather than deriving the lane number from the next borrowed argument.
  struct InterfaceArgument {
    std::size_t ordinal = 0;
    bool pack = false;
    bool held = false;
    bool signature = false;
    std::vector<std::size_t> widths;
    friend bool operator==(const InterfaceArgument &,
                           const InterfaceArgument &) = default;
  };
  struct InterfaceArgumentSlot {
    GenericParameterId parameter = 0;
    std::size_t argument = 0; // ordinal in the interface scheme's parameters
    std::size_t slot = 0;     // flattened slot, including concrete pack lanes
    Region identity = 0;
    bool locallyBound = false;
    bool written = false;
    friend bool operator==(const InterfaceArgumentSlot &,
                           const InterfaceArgumentSlot &) = default;
  };
  struct InterfaceOccurrence {
    enum class Place { Receiver, Parameter, Result };
    Place place = Place::Receiver;
    std::size_t parameter = 0; // zero-based; meaningful for Parameter only
    std::size_t slot = 0;
    std::size_t origin = 0; // index into interfaceArguments; aliases stay rows
    Region position = 0;    // final occurrence position, possibly boundRegion
    friend bool operator==(const InterfaceOccurrence &,
                           const InterfaceOccurrence &) = default;
  };
  std::optional<ClassId> interfaceDeclaration;
  // False means absent or incomplete metadata, never "there are no origins".
  // Static/sentinel identities cannot establish occurrence identity by number.
  bool interfaceOriginsComplete = false;
  std::vector<InterfaceArgument> interfaceLanes;
  std::vector<InterfaceArgumentSlot> interfaceArguments;
  std::vector<InterfaceOccurrence> interfaceOccurrences;
  // Construction identities to final signature positions. Contexts use this
  // map to retain ordinary obligations even when they introduce more slots.
  std::vector<Region> sourcePositions;

  // LC-7: the lifetimes that an input brings, rather than only the result.
  std::vector<bool> input;

  // LC-3: what the program can write for this signature, with numbers as
  // above. The slots of the type arguments a call can write, in order; a pack
  // takes all that are left. Then the lifetimes it can write, and the slots of
  // the class before the `::` of a static member.
  struct Argument {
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

// A contextual shape is not an admitted call contract. Its body and dependency
// graph must be proved for this exact pattern before any caller may use it.
struct RankSignature {
  MirBodyAddress address;
  bool ordinaryBindsCallables = false;
  std::vector<bool> pattern;
  SignatureShape shape;
  // Ordinary position n + 1 maps to ordinaryPositions[n] in this shape.
  std::vector<Region> ordinaryPositions;
  bool independentReceiver = false;
  std::set<HirFunctionInstanceId> independentTargets;
};

// What one compiler operation does with the borrows of its inputs, for one set
// of concrete types (LC-3). Number n is the n-th slot of the parameters, in
// order, and then of the result; 0 is `static`.
struct IntrinsicShape {
  std::vector<Typed> parameters;
  Typed result;
  // Of the declaration, where the operation has one that says something.
  std::optional<SignatureShape> signature;
  std::vector<std::pair<Region, Region>> relations;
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

  TypeTable(const MirProgram &program, RegionSchemeProvider &schemes,
            bool invocationContexts = false);

  [[nodiscard]] bool belongsTo(const MirProgram &candidate) const {
    return &candidate == &program;
  }

  Report setReport(Report value) {
    return std::exchange(report, std::move(value));
  }

  [[nodiscard]] const RegionScheme *scheme(SchemeOwner::Kind kind,
                                           std::size_t id);
  [[nodiscard]] const TypeLayout &layout(const SemanticType &type);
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
  // Two slots in callables' signatures. Lifetimes from outside have to be the
  // same. False if the callable is needed for any lifetime and has one.
  template <class Relate>
  [[nodiscard]] static bool joinCallables(Region from, Region to, SlotKind kind,
                                          const Relate &relate) {
    if (from == to)
      return true;
    if (to == boundRegion)
      return false;
    if (from == boundRegion)
      return kind != SlotKind::FixedCallable;
    if (kind != SlotKind::ContravariantCallable)
      relate(from, to);
    if (kind != SlotKind::CovariantCallable)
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
                     ? SlotKind::Callable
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

  // Comparison only. No value means the ordinary interface projection is
  // unavailable. An empty relation set means a successful, empty projection.
  [[nodiscard]] std::optional<InferredRelations>
  interfaceRelations(std::size_t instance);

  // Construct an isolated proof context. Each bit names one rankInputs
  // occurrence: true binds it, false keeps it outside. Named/static and local
  // quantified binders cannot be selected. No production caller uses this
  // shape without a separate body proof.
  [[nodiscard]] std::optional<RankSignature>
  signatureInContext(SchemeOwner owner, MirBodyKind kind, std::size_t instance,
                     const SemanticType *object,
                     const std::vector<SemanticType> &typeArguments,
                     const std::vector<SemanticType> &parameters,
                     const SemanticType *result,
                     const std::vector<bool> &pattern);

  // From now on the signatures inside type arguments of this body are for any
  // lifetime: it calls one with what its caller can't name.
  void bindCallables(MirBodyKind kind, std::size_t instance);
  [[nodiscard]] bool bindsCallables(MirBodyKind kind,
                                    std::size_t instance) const;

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

  // Closed binder projection from a producer-checked declaration, for shape
  // comparison only. This keeps the plain convention for unlent results;
  // the shape alone cannot authorize inference or a body call.
  // Never key this by erased type:
  // equal parameter types can bind different sets of lifetimes.
  [[nodiscard]] std::optional<SignatureShape>
  boundCallable(const RegionType &signature);

  // LC-3: a type written in a body with this signature, for its instance. Its
  // own lifetimes have numbers beyond the signature's.
  [[nodiscard]] std::optional<Typed> written(const SignatureShape &body,
                                             const RegionType &type);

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

  // The slots a value's destruction may observe (LC-8).
  [[nodiscard]] const std::vector<bool> &observed(const SemanticType &type);
  // The parts of a value whose own destructor may write through references
  // the part holds, as paths from the value.
  [[nodiscard]] const std::vector<std::vector<Projection>> &
  writingParts(const SemanticType &type);
  [[nodiscard]] bool destroys(const SemanticType &type) {
    return !writingParts(type).empty();
  }

private:
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  template <class Value>
  using ByType = std::unordered_map<SemanticType, Value, TypeHash>;

  using Members = std::vector<std::pair<SchemeMember, Typed>>;

  const MirProgram &program;
  RegionSchemeProvider &schemes;
  const bool invocationContexts;
  Report report;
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
  std::map<std::size_t, bool> fixing;
  void findFixed(const Typed &value, bool base, std::vector<Typed> &met,
                 const std::function<void(Region)> &mark);
  void findFixedBelow(const Typed &value, std::vector<Typed> &met,
                      const std::function<void(Region)> &mark);
  ByType<std::vector<bool>> observations;
  ByType<std::vector<std::vector<Projection>>> writers;
  std::unordered_map<SymbolId, std::pair<std::size_t, std::size_t>> payloads;
  using BodyKey = std::pair<MirBodyKind, std::size_t>;
  std::set<BodyKey> binding;
  // Also by whether the body is in `binding`.
  std::map<std::pair<BodyKey, bool>, std::optional<SignatureShape>> signatures;
  ByType<std::optional<SignatureShape>> callables;
  ByType<std::set<std::string>> callableFailures;
  // Why a cached signature or member list is not supported.
  std::map<std::pair<BodyKey, bool>, std::set<std::string>> signatureFailures;
  [[nodiscard]] std::optional<SignatureShape>
  makeCallable(const SemanticType &signature);
  [[nodiscard]] std::optional<SignatureShape>
  projectCallable(const RegionType &source);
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
                const std::vector<bool> *pattern = nullptr);
  [[nodiscard]] IntrinsicShape
  makeIntrinsic(IntrinsicKind kind, const std::vector<SemanticType> &parameters,
                const SemanticType &result);
  [[nodiscard]] std::optional<SignatureShape>
  declarationShape(const RegionScheme &declared, const IntrinsicUse &use);
  // The regions of `type` in slot order. `numbered` keeps those that a
  // signature binds.
  void flatten(const RegionType &type, std::vector<Region> &regions,
               bool numbered = false) const;
  [[nodiscard]] std::optional<Typed>
  concrete(const RegionType &type, const SemanticType &actual,
           const std::unordered_set<Region> &fresh);
  // Marks what destroying one value observes. A type can own another value of
  // itself; what that one observes is in the marks already if it was met with
  // the same lifetimes, so the marks end as the least set that covers all.
  struct Observation {
    std::function<void(Region)> mark;
    std::vector<std::tuple<SemanticType, std::vector<Region>, bool>> met;
    std::size_t depth = 0;
    bool tooDeep = false;
  };
  [[nodiscard]] bool open(const SemanticType &type) const;
  // Whether the object is of exactly its type is unknown behind an owner.
  void observe(const Typed &value, bool exact, Observation &into);
  // Whether destroying the value runs a destructor of the program's.
  bool runsDestructor(const Typed &value, std::vector<SemanticType> &met,
                      std::size_t depth);
  void findWriters(const Typed &value, std::vector<Projection> &path,
                   std::vector<std::size_t> &classes,
                   std::vector<std::vector<Projection>> &found);
};

// All of a signature that relations between its positions depend on, as text.
[[nodiscard]] std::string numbering(const SignatureShape &signature);

[[nodiscard]] bool sameShape(const SemanticType &a, const SemanticType &b);
[[nodiscard]] Typed renamed(const Typed &shape,
                            const std::vector<Region> &regions);

} // namespace lang::regions
