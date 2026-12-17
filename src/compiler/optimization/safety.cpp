#include "gti/optimization/safety.h"
#include "evidence_set.h"
#include "gti/optimization/coverage.h"
#include "gti/support.h"

#include "../mir_carrier_flow.h"
#include "../mir_verification_queries.h"
#include "gti/checked_integer.h"
#include "gti/mir_dominance.h"
#include "gti/mir_effects.h"
#include "gti/optimization/alias.h"
#include "gti/optimization/dataflow.h"
#include "gti/optimization/loops.h"

#include <algorithm>
#include <compare>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace lang {
namespace {

// A program has hundreds of classes, and the analysis asks for them by type
// throughout. Set for the program being analyzed, on each thread analyzing it.
struct SafetyClasses {
  explicit SafetyClasses(const MirProgram &program) : program(&program) {
    for (const MirClassInstance &instance : program.classInstances())
      byDeclaration[instance.type.classId].push_back(&instance);
  }

  const MirProgram *program;
  std::unordered_map<ClassId, std::vector<const MirClassInstance *>>
      byDeclaration;
};

thread_local const SafetyClasses *activeClasses = nullptr;

struct SafetyClassesScope {
  explicit SafetyClassesScope(const SafetyClasses &classes)
      : previous(std::exchange(activeClasses, &classes)) {}
  ~SafetyClassesScope() { activeClasses = previous; }
  SafetyClassesScope(const SafetyClassesScope &) = delete;
  SafetyClassesScope &operator=(const SafetyClassesScope &) = delete;

  const SafetyClasses *previous;
};

[[nodiscard]] const MirClassInstance *
findClass(const MirProgram &program, const SemanticType &type,
          MirClassTypeMatch match = MirClassTypeMatch::First) {
  if (!activeClasses || activeClasses->program != &program)
    return findMirClassByType(program, type, match);
  const auto found = activeClasses->byDeclaration.find(type.classId);
  if (found == activeClasses->byDeclaration.end())
    return nullptr;
  const MirClassInstance *result = nullptr;
  for (const MirClassInstance *instance : found->second)
    if (instance->type == type) {
      if (match == MirClassTypeMatch::First)
        return instance;
      if (result)
        return nullptr;
      result = instance;
    }
  return result;
}

// Verified target-layout queries inspect a type, not any live object, and the
// execution-context query inspects neither. Reuse the effect owner's exact
// inert-query contract in both body and call profiles.
[[nodiscard]] bool independentLayoutQuery(const MirInstruction &instruction,
                                          const MirEffectTraits &effect) {
  return (instruction.intrinsic == IntrinsicKind::ObjectSize ||
          instruction.intrinsic == IntrinsicKind::ObjectAlignment ||
          instruction.intrinsic == IntrinsicKind::ConstantEvaluation) &&
         instruction.result && instruction.operands.empty() &&
         !instruction.receiver && !instruction.destination &&
         effect.speculatable && effect.removableWhenUnused &&
         effect.reorderable;
}

struct EvidenceIds {
  std::vector<MirBlockId> blocks;
  std::vector<MirInstructionId> instructions;
  std::vector<MirValueId> values;
  std::vector<MirPlaceId> places;

  friend bool operator==(const EvidenceIds &, const EvidenceIds &) = default;
};

// Facts copied between control-flow paths usually carry unchanged evidence.
// Share those sorted IDs until a path actually contributes another witness.
class Evidence {
public:
  template <typename T> void insert(std::vector<T> EvidenceIds::*field, T id) {
    if (id == 0)
      return;
    if (ids_ && ids_.use_count() != 1) {
      const auto &values = (*ids_).*field;
      if (std::binary_search(values.begin(), values.end(), id))
        return;
    }
    optimization_detail::insertEvidenceId(writable().*field, id);
  }

  void merge(const Evidence &other) {
    if (!other.ids_ || ids_ == other.ids_)
      return;
    if (!ids_) {
      ids_ = other.ids_;
      return;
    }

    const auto &src = *other.ids_;
    if (ids_.use_count() != 1) {
      const auto includes = [](const auto &all, const auto &part) {
        return std::includes(all.begin(), all.end(), part.begin(), part.end());
      };
      if (includes(ids_->blocks, src.blocks) &&
          includes(ids_->instructions, src.instructions) &&
          includes(ids_->values, src.values) &&
          includes(ids_->places, src.places))
        return;
    }
    auto &dst = writable();
    optimization_detail::mergeEvidenceIds(dst.blocks, src.blocks);
    optimization_detail::mergeEvidenceIds(dst.instructions, src.instructions);
    optimization_detail::mergeEvidenceIds(dst.values, src.values);
    optimization_detail::mergeEvidenceIds(dst.places, src.places);
  }

  EvidenceIds release() && {
    if (!ids_)
      return {};
    auto ids = std::move(ids_);
    if (ids.use_count() == 1)
      return std::move(*ids);
    return *ids;
  }

  friend bool operator==(const Evidence &left, const Evidence &right) {
    return left.ids_ == right.ids_ ||
           (left.ids_ && right.ids_ && *left.ids_ == *right.ids_);
  }

private:
  EvidenceIds &writable() {
    if (!ids_)
      ids_ = std::make_shared<EvidenceIds>();
    else if (ids_.use_count() != 1)
      ids_ = std::make_shared<EvidenceIds>(*ids_);
    return *ids_;
  }
  std::shared_ptr<EvidenceIds> ids_;
};

struct IntegerFact {
  CheckedIntegerDomain domain;
  CheckedIntegerValue lower;
  CheckedIntegerValue upper;
  // A result-domain bound that remains valid when loop joins widen the
  // observed interval. Only operations whose semantics impose the bound
  // independently of a changing operand may provide this envelope.
  std::optional<std::pair<CheckedIntegerValue, CheckedIntegerValue>>
      wideningEnvelope;
  Evidence evidence;

  friend bool operator==(const IntegerFact &, const IntegerFact &) = default;
};

using FieldPath = std::vector<SymbolId>;
using IntegerFieldFacts = std::map<FieldPath, IntegerFact>;

struct FieldOrigin {
  MirPlaceId root = 0;
  FieldPath path;
  friend bool operator==(const FieldOrigin &, const FieldOrigin &) = default;
  friend auto operator<=>(const FieldOrigin &, const FieldOrigin &) = default;
};

enum class AddressOriginKind { ExistingPlace, EntryPointer, EntryPointerField };

// One symbolic element displacement, equal to an owned receiver field at
// entry or a readonly integer formal plus a bounded checked offset. This names
// one slot, not every element in the input's calling-context interval.
struct EntryIndex {
  FieldPath field;
  CheckedIntegerDomain domain;
  CheckedIntegerValue offset;
  std::optional<std::size_t> parameter;
  friend bool operator==(const EntryIndex &, const EntryIndex &) = default;
  friend auto operator<=>(const EntryIndex &left, const EntryIndex &right) {
    return std::tie(left.parameter, left.field, left.domain.width,
                    left.domain.signedValue, left.offset.negative,
                    left.offset.magnitude) <=>
           std::tie(right.parameter, right.field, right.domain.width,
                    right.domain.signedValue, right.offset.negative,
                    right.offset.magnitude);
  }
};

// Actual address identity, distinct from a loan's lifetime witness. An
// ExistingPlace denotes live scalar storage; EntryPointer denotes only the
// address passed into a raw pointer formal, not that formal's own storage.
// EntryPointerField similarly names the initial value of one ordinary owned
// pointer field, not the field's storage. Neither establishes a pointee,
// allocation, extent, disjointness or initialization fact.
struct ScalarAddress {
  AddressOriginKind kind = AddressOriginKind::ExistingPlace;
  MirPlaceId place = 0;
  // Field addresses are relative to an ordinary object root, which may be the
  // implicit This root zero. Repeated indirect place IDs for the same owned
  // field path do not become different pointer values.
  FieldPath field;
  SemanticType fieldPointee;
  std::uint64_t elementOffset = 0;
  std::optional<EntryIndex> index;
  // Zero denotes an entry identity. Nonzero names a body-local observation of
  // a current field value, never a fresh allocation or an exportable formal.
  MirInstructionId observation = 0;
  FieldPath subobject;
  SemanticType subobjectType;
  Evidence evidence;
  friend bool operator==(const ScalarAddress &,
                         const ScalarAddress &) = default;
};

// One exact typed address, never an allocation extent or a whole initialized
// region. Different bases are not a disjointness proof. Successful construction
// or an exact checked scalar store establishes a pointee fact; unsupported
// writes/destruction invalidate it.
struct ScalarAddressKey {
  AddressOriginKind kind;
  MirPlaceId place;
  FieldPath field;
  std::uint64_t elementOffset;
  std::optional<EntryIndex> index;
  MirInstructionId observation = 0;
  FieldPath subobject;
  friend auto operator<=>(const ScalarAddressKey &,
                          const ScalarAddressKey &) = default;
};

[[nodiscard]] ScalarAddressKey addressKey(const ScalarAddress &address) {
  return {address.kind,          address.place, address.field,
          address.elementOffset, address.index, address.observation,
          address.subobject};
}

// One element at an unknown displacement within `offsets` of an exact base,
// such as a caller-local loop index. It answers initialized-prefix queries
// over that whole interval and never names one exact cell: it is never a
// constructed-scalar, field-address or loan-retained address identity.
struct AddressRegion {
  ScalarAddress base;
  IntegerFact offsets;
  friend bool operator==(const AddressRegion &,
                         const AddressRegion &) = default;
};

// Regions keep a zero base displacement and unsigned 64-bit offsets, so one
// loan's regions from different paths compare by their exact base alone. An
// index-free exact address is the region of its single displacement.
[[nodiscard]] std::optional<AddressRegion>
normalizedRegion(ScalarAddress base, IntegerFact offsets) {
  const auto shift = base.elementOffset;
  if (base.index || offsets.lower.negative || offsets.upper.negative ||
      offsets.upper.magnitude >
          std::numeric_limits<std::uint64_t>::max() - shift)
    return std::nullopt;
  if (shift != 0)
    offsets.wideningEnvelope.reset();
  offsets.lower.magnitude += shift;
  offsets.upper.magnitude += shift;
  offsets.domain = {.width = 64, .signedValue = false};
  base.elementOffset = 0;
  return AddressRegion{std::move(base), std::move(offsets)};
}

[[nodiscard]] std::optional<AddressRegion>
exactRegion(const ScalarAddress &address) {
  return normalizedRegion(
      address, IntegerFact{.domain = {.width = 64, .signedValue = false},
                           .lower = {},
                           .upper = {},
                           .evidence = address.evidence});
}

struct ConstructedScalar {
  IntegerFact value;
  // Exact equality to a read-only by-value formal or its owned scalar field,
  // not matching interval endpoints. Summary substitution uses a formal
  // ordinal and optional field path, never another body's local identities.
  std::optional<std::size_t> valueParameter;
  // Exact non-byte owned fields already known live when this vacant object
  // was constructed. Their storage cannot overlap the new object. This is a
  // lifetime relation captured then, not inferred from later scalar facts.
  std::vector<FieldOrigin> disjointFields;
  FieldPath valueField;
  friend bool operator==(const ConstructedScalar &,
                         const ConstructedScalar &) = default;
};
using ConstructedScalars = std::map<ScalarAddressKey, ConstructedScalar>;

struct InputAddress {
  // A missing ordinal denotes the receiver. An empty path denotes a raw
  // pointer formal; otherwise the address is that input object's entry field
  // value. No callee-local place identity crosses the call boundary.
  std::optional<std::size_t> parameter;
  FieldPath field;
  std::uint64_t elementOffset;
  std::optional<EntryIndex> index;
  FieldPath subobject;
  friend auto operator<=>(const InputAddress &, const InputAddress &) = default;
};

// Equality with one owned receiver field at entry, not an interval inferred
// from matching endpoints. Offsets are bounded checked signed-64 values;
// arithmetic in the actual field still obeys its own checked integer domain.
struct EntryRelativeField {
  FieldPath field;
  CheckedIntegerDomain domain;
  CheckedIntegerValue offset;
  Evidence evidence;
  friend bool operator==(const EntryRelativeField &,
                         const EntryRelativeField &) = default;
};
using EntryRelativeFields = std::map<FieldPath, EntryRelativeField>;

[[nodiscard]] std::optional<FieldPath> fieldPath(const MirBody &body,
                                                 MirPlaceId rootId,
                                                 MirPlaceId placeId,
                                                 bool includeRoot);
[[nodiscard]] MirPlaceId thisRoot(const MirBody &body);
[[nodiscard]] MirPlaceId rootForBinding(const MirBody &body,
                                        HirBindingId binding);
[[nodiscard]] bool liveScalarPath(const MirProgram *program,
                                  MirBodyAddress address, const MirBody &body,
                                  MirPlaceId root, const FieldPath &suffix);
[[nodiscard]] const SemanticType *liveOwnedPathType(const MirProgram *program,
                                                    MirBodyAddress address,
                                                    const MirBody &body,
                                                    MirPlaceId root,
                                                    const FieldPath &suffix);
struct AbstractState;
void publishFieldFact(const MirBody &body, AbstractState &state,
                      const FieldOrigin &origin, const IntegerFact &fact);
[[nodiscard]] std::optional<FieldOrigin>
ownedRootPath(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
              MirPlaceId id);
[[nodiscard]] const MirPayloadEnum *carrierPayload(const MirProgram *program,
                                                   MirBodyAddress address,
                                                   const MirBody &body,
                                                   const FieldOrigin &carrier);

struct PointeeField {
  FieldPath pointer;
  FieldPath subobject;
  friend auto operator<=>(const PointeeField &, const PointeeField &) = default;
};

// Every element in [0, the current end field) at the current pointer field
// has this scalar/subobject envelope. This is a coverage relation, not an
// allocation extent or a promise about uninitialized capacity.
struct PrefixField {
  FieldPath pointer;
  FieldPath end;
  FieldPath subobject;
  friend auto operator<=>(const PrefixField &, const PrefixField &) = default;
};
using PrefixFacts = std::map<PrefixField, IntegerFact>;

struct ObjectFact {
  std::map<FieldPath, IntegerFact> integers;
  // Mutable contents at exact ordinary owned pointer-field values. Only
  // successful scalar construction/checked stores supply these facts; they
  // imply neither allocation extent nor disjointness from other pointer fields.
  std::map<PointeeField, IntegerFact> scalarPointees;
  PrefixFacts prefixes;
  std::optional<IntegerFact> elements;
  IntegerFieldFacts elementIntegers;

  friend bool operator==(const ObjectFact &, const ObjectFact &) = default;
};

struct InputField {
  std::optional<std::size_t> parameter;
  FieldPath field;
  friend auto operator<=>(const InputField &, const InputField &) = default;
};

// Facts conditional on the alternative one payload-enum carrier holds. The
// carrier is an immutable value or a root place; `path` leads from it to the
// payload enum (empty when the carrier is the enum itself). Keys are the
// variant indexes still possible: a missing key is impossible, while a
// carrier without an entry is wholly unknown. The facts describe
// still-current owned integer fields, as fieldOrigins do; they are retired by
// the same writes. Nothing here names a library type.
struct TagAlternatives {
  FieldPath path;
  std::map<std::size_t, std::map<FieldOrigin, IntegerFact>> facts;
  friend bool operator==(const TagAlternatives &,
                         const TagAlternatives &) = default;
};

// A boolean computed from the alternative one carrier held when the value was
// produced. A missing key leaves that alternative's result unknown. The
// predicate is retired with any write to its carrier.
struct TagPredicate {
  FieldOrigin carrier;
  std::map<std::size_t, bool> results;
  Evidence evidence;
  friend bool operator==(const TagPredicate &, const TagPredicate &) = default;
};

// Summary forms of the two relations, relative to the callee's receiver
// (no parameter) or a checked reference parameter.
struct InputAlternatives {
  FieldPath path;
  std::map<std::size_t, std::map<InputField, IntegerFact>> facts;
  friend bool operator==(const InputAlternatives &,
                         const InputAlternatives &) = default;
};

struct InputTagPredicate {
  InputField carrier;
  std::map<std::size_t, bool> results;
  friend bool operator==(const InputTagPredicate &,
                         const InputTagPredicate &) = default;
};

// Bounds on retained tag state. Dropping an entry is always conservative.
constexpr std::size_t maxTagCarriers = 64;
constexpr std::size_t maxTagFacts = 64;

// These are transfer-rule barriers, not replacement MIR effects. A vacant
// structural construction remains opaque, but has a narrower supported transfer
// than an unhandled operation which might write an already live object.
enum class LiveMemoryBarrier {
  None,
  FreshStorage,
  VacantStructuralConstruction,
  ProcessStorage,
  ProcessStorageWithStatus32,
  Unknown
};

[[nodiscard]] bool processStorageBarrier(LiveMemoryBarrier barrier) {
  return barrier == LiveMemoryBarrier::FreshStorage ||
         barrier == LiveMemoryBarrier::ProcessStorage ||
         barrier == LiveMemoryBarrier::ProcessStorageWithStatus32;
}

[[nodiscard]] bool mergeObject(ObjectFact &target, const ObjectFact &incoming,
                               bool widen);

// An order between two immutable MIR values of one integer domain, keyed
// (lesser, greater): `lesser < greater` when strict, otherwise
// `lesser <= greater`. A dominating comparison establishes it. Values never
// change, so no write retires an order; redefining either value does.
struct OrderFact {
  // The compared domain. Matching scalars across loads must not reinterpret
  // an order under another domain's ordering.
  CheckedIntegerDomain domain;
  bool strict = false;
  Evidence evidence;

  friend bool operator==(const OrderFact &, const OrderFact &) = default;
};

using ValueOrders = std::map<std::pair<MirValueId, MirValueId>, OrderFact>;

// Orders retained per abstract state. Dropping one is always conservative;
// the bound keeps long bodies with many comparisons cheap to copy and join.
constexpr std::size_t maxValueOrders = 64;

struct AbstractState {
  bool reachable = false;
  // Unknown effects on a failure-only path must not poison a successful
  // result summary, but an opaque effect on any successful path must survive
  // joins even when all scalar result facts later become constant.
  bool hasOpaqueEffects = false;
  bool mayWriteGlobals = false;
  LiveMemoryBarrier liveMemoryBarrier = LiveMemoryBarrier::None;
  std::map<MirValueId, IntegerFact> integers;
  std::map<MirPlaceId, IntegerFact> integerPlaces;
  std::map<MirValueId, IntegerFact> arrayValues;
  std::map<MirPlaceId, IntegerFact> arrayElements;
  std::map<MirValueId, MirPlaceId> loadedOrigins;
  // Correlation with still-current owned storage, not an immutable value fact.
  // An implicit receiver root is analysis-only and never a MIR identity.
  std::map<MirValueId, FieldOrigin> fieldOrigins;
  std::map<MirValueId, ScalarAddress> scalarAddressValues;
  std::map<MirPlaceId, ScalarAddress> scalarAddressPlaces;
  // Current values of ordinary owned pointer fields, including fields not
  // materialized as a place in this body. Keys name storage; values name the
  // address stored there. Neither alone establishes a live pointee.
  std::map<FieldOrigin, ScalarAddress> fieldAddresses;
  // Exact addresses supplied to checked reference formation. The loan's
  // witness is lifetime authority, never an alternative address source.
  std::map<MirLoanId, ScalarAddress> borrowedAddresses;
  // Checked references to some element of an exact region. They share the
  // invalidation of borrowedAddresses but never substitute for one.
  std::map<MirLoanId, AddressRegion> borrowedRegions;
  ConstructedScalars constructedScalars;
  EntryRelativeFields entryRelativeFields;
  // Equalities to this body's entry receiver only. These never enter
  // ObjectFact or a call context, where their field identity would change.
  std::map<FieldOrigin, EntryRelativeField> storedRelativeMetadata;
  std::map<MirValueId, EntryRelativeFields> stagedRelativeMetadata;
  std::map<MirValueId, EntryRelativeField> entryRelativeValues;
  std::map<MirPlaceId, IntegerFact> aggregateElements;
  std::map<MirPlaceId, IntegerFieldFacts> aggregateElementIntegers;
  // Key zero is an analysis-only implicit This root. It carries ordinary
  // receiver fields when MIR needs projected fields but no whole-object place;
  // it is never published as a proof's place identity.
  std::map<MirPlaceId, ObjectFact> objects;
  std::map<MirValueId, MirPlaceId> aggregateOrigins;
  std::map<MirValueId, ObjectFact> objectValues;
  // Unexposed generated move values, containing only scalar field snapshots.
  // Unlike memory observations these survive unrelated cleanup effects.
  std::map<MirValueId, ObjectFact> stagedMetadata;
  ValueOrders orders;
  // Payload-enum alternatives of immutable values and of root places (key
  // zero is the analysis-only implicit receiver), and boolean tag tests.
  std::map<MirValueId, TagAlternatives> valueAlternatives;
  std::map<MirPlaceId, TagAlternatives> placeAlternatives;
  std::map<MirValueId, TagPredicate> tagPredicates;

  friend bool operator==(const AbstractState &,
                         const AbstractState &) = default;
};

void eraseOrders(AbstractState &state, MirValueId value) {
  std::erase_if(state.orders, [&](const auto &entry) {
    return entry.first.first == value || entry.first.second == value;
  });
}

void publishConstructedScalar(AbstractState &state, ScalarAddressKey address,
                              ConstructedScalar value) {
  // Source call trees can compose exponentially many constant offsets.
  // Bounded retention loses precision, never assumes unrecorded coverage.
  constexpr std::size_t maximumAddresses = 1024;
  if (state.constructedScalars.contains(address) ||
      state.constructedScalars.size() < maximumAddresses)
    state.constructedScalars.insert_or_assign(address, std::move(value));
}

template <typename T> struct ObservedFact {
  bool observed = false;
  std::optional<T> fact;

  friend bool operator==(const ObservedFact &, const ObservedFact &) = default;
};

struct ClosedCallContext {
  bool reached = false;
  ObservedFact<ObjectFact> receiver;
  std::vector<ObservedFact<IntegerFact>> arguments;
  std::vector<ObservedFact<ObjectFact>> argumentObjects;

  friend bool operator==(const ClosedCallContext &,
                         const ClosedCallContext &) = default;
};

// Exact successful typed-region transfer. Missing destinationEnd means only
// the raw range was transferred; no initialized-prefix fact may be published.
struct RelocatedPrefixSummary {
  InputAddress source;
  InputAddress destination;
  InputField count;
  std::optional<InputField> destinationEnd;
  CheckedIntegerDomain domain;
  friend bool operator==(const RelocatedPrefixSummary &,
                         const RelocatedPrefixSummary &) = default;
};

// An input field or a path of allocation/call sites inside this invocation.
// Rebased call paths retain aliases between returned fields without equating
// tokens from separate calls. Empty origin sets denote a known null pointer.
struct FreshPointerOrigin {
  std::optional<InputField> input;
  std::vector<MirInstructionId> calls;
  friend auto operator<=>(const FreshPointerOrigin &,
                          const FreshPointerOrigin &) = default;
};
using FreshPointerOrigins = std::set<FreshPointerOrigin>;
struct FreshStorageProfile {
  bool supported = false;
  std::map<FieldPath, FreshPointerOrigins> pointerResults;
  // Exact own-field writes; returned/released inputs always denote entry state.
  std::set<FieldPath> receiverWrites;
  std::map<FieldPath, FreshPointerOrigins> receiverPointerResults;
  std::set<InputField> parameterWrites;
  std::map<InputField, FreshPointerOrigins> parameterPointerResults;
  std::set<InputField> releasedParameters;
  friend bool operator==(const FreshStorageProfile &,
                         const FreshStorageProfile &) = default;
};

struct ClosedCallSummary {
  FreshStorageProfile freshStorage;
  bool complete = false;
  std::optional<RelocatedPrefixSummary> relocatedPrefix;
  // Result/postcondition completeness is independent of effect closure.
  // A known scalar result may survive an opaque cleanup or runtime operation,
  // but callers must invalidate memory and cannot use that call as a closed
  // recurrence edge.
  bool hasOpaqueEffects = false;
  bool mayWriteGlobals = false;
  LiveMemoryBarrier liveMemoryBarrier = LiveMemoryBarrier::None;
  ObservedFact<IntegerFact> result;
  ObservedFact<FieldPath> receiverResultField;
  std::optional<InputAddress> returnedPointer;
  std::optional<InputAddress> returnedBorrow;
  bool localPointerWritesOnly = false;
  std::map<InputField, InputAddress> pointerFieldValues;
  // A bounded typed-MIR mutation profile, not a replacement effect summary.
  // All writes to existing nonlocal objects are checked non-byte integers of
  // one width or checked floating scalars. Vacant structural construction is
  // independent. A separate declaration-bound process-memory profile keeps
  // its opaque effects and excludes all raw-storage/prefix snapshots. Other
  // pointer, aggregate, byte, raw/native and destructive writes reject it.
  bool scalarStoresOnly = false;
  std::optional<unsigned> scalarStoreWidth;
  bool floatingScalarStores = false;
  bool processMemoryEffects = false;
  bool receiverLocalWritesOnly = false;
  std::map<InputAddress, ConstructedScalar> constructedParameters;
  ObservedFact<ObjectFact> receiver;
  EntryRelativeFields receiverUpdates;
  std::vector<ObservedFact<ObjectFact>> argumentObjects;
  ObservedFact<ObjectFact> constructed;
  // Postconditions per alternative of the returned (or constructed) payload
  // carrier, and a boolean result computed from an input's alternative.
  std::optional<InputAlternatives> resultAlternatives;
  std::optional<InputTagPredicate> resultPredicate;

  friend bool operator==(const ClosedCallSummary &,
                         const ClosedCallSummary &) = default;
};

struct MirBodyAddressLess {
  bool operator()(MirBodyAddress left, MirBodyAddress right) const {
    return std::tuple{static_cast<std::size_t>(left.kind), left.owner} <
           std::tuple{static_cast<std::size_t>(right.kind), right.owner};
  }
};

struct ClosedCallRound {
  const MirProgram &program;
  const std::map<MirBodyAddress, ClosedCallSummary, MirBodyAddressLess>
      &summaries;
  const std::set<MirBodyAddress, MirBodyAddressLess> &rejected;
  std::vector<std::pair<MirBodyAddress, ClosedCallContext>> discovered;
  std::set<MirBodyAddress, MirBodyAddressLess> incompleteBodies;
  const MirProgramCaptureSummaries *captures = nullptr;
  // Each round analyzes one immutable body. Build its predecessor table only
  // if a cleanup needs to follow an invoke edge. Replay owns a separate round.
  std::optional<MirInvokeContinuations> invokeContinuations;
  const MirInvokeContinuations &continuationsFor(const MirBody &body) {
    if (!invokeContinuations)
      invokeContinuations = mirInvokeContinuations(body);
    return *invokeContinuations;
  }
  // Capture facts of the body this round analyzes.
  const MirLocalCaptureAnalysis *localCaptures = nullptr;
};

using PlaceThresholds = std::map<MirPlaceId, IntegerFact>;

struct BlockTransfer {
  AbstractState output;
  std::optional<AbstractState> beforeInvoke;
};

[[nodiscard]] int compare(CheckedIntegerValue left, CheckedIntegerValue right) {
  left = normalizeCheckedInteger(left);
  right = normalizeCheckedInteger(right);
  if (left.negative != right.negative) {
    return left.negative ? -1 : 1;
  }
  if (left.magnitude == right.magnitude) {
    return 0;
  }
  if (left.negative) {
    return left.magnitude > right.magnitude ? -1 : 1;
  }
  return left.magnitude < right.magnitude ? -1 : 1;
}

[[nodiscard]] CheckedIntegerValue minimumValue(CheckedIntegerDomain domain) {
  return domain.signedValue
             ? CheckedIntegerValue{.negative = true,
                                   .magnitude = std::uint64_t{1}
                                                << (domain.width - 1)}
             : CheckedIntegerValue{};
}

[[nodiscard]] CheckedIntegerValue maximumValue(CheckedIntegerDomain domain) {
  if (!domain.signedValue) {
    return {.magnitude = checkedIntegerMask(domain)};
  }
  return {.magnitude =
              (std::uint64_t{1} << (domain.width - 1)) - std::uint64_t{1}};
}

template <typename T>
void appendUnique(std::vector<T> &target, const std::vector<T> &source) {
  target.insert(target.end(), source.begin(), source.end());
  std::sort(target.begin(), target.end());
  target.erase(std::unique(target.begin(), target.end()), target.end());
}

void add(Evidence &evidence, MirBlockId block) {
  evidence.insert(&EvidenceIds::blocks, block);
}

void addInstruction(Evidence &evidence, MirInstructionId instruction) {
  evidence.insert(&EvidenceIds::instructions, instruction);
}

void addValue(Evidence &evidence, MirValueId value) {
  evidence.insert(&EvidenceIds::values, value);
}

void addPlace(Evidence &evidence, MirPlaceId place) {
  evidence.insert(&EvidenceIds::places, place);
}

[[nodiscard]] Evidence merged(Evidence left, const Evidence &right) {
  left.merge(right);
  return left;
}

[[nodiscard]] IntegerFact fullIntegerFact(CheckedIntegerDomain domain,
                                          Evidence evidence = {}) {
  return {.domain = domain,
          .lower = minimumValue(domain),
          .upper = maximumValue(domain),
          .evidence = std::move(evidence)};
}

[[nodiscard]] std::optional<IntegerFact>
literalIntegerFact(const Literal &literal, const SemanticType &type,
                   Evidence evidence = {}) {
  const std::optional<CheckedIntegerDomain> domain =
      constantIntegerDomain(type);
  if (!domain) {
    return std::nullopt;
  }
  const ConstantEvaluation evaluated = evaluateConstantLiteral(literal, domain);
  const ConstantInteger *integer =
      evaluated.value ? std::get_if<ConstantInteger>(&*evaluated.value)
                      : nullptr;
  if (integer == nullptr || integer->domain != *domain) {
    return std::nullopt;
  }
  const CheckedIntegerValue value = checkedIntegerValue(*integer);
  return IntegerFact{.domain = *domain,
                     .lower = value,
                     .upper = value,
                     .evidence = std::move(evidence)};
}

[[nodiscard]] std::optional<CheckedIntegerValue>
evaluatedValue(const std::optional<CheckedIntegerOutcome> &outcome) {
  if (!outcome) {
    return std::nullopt;
  }
  const CheckedIntegerValue *value =
      std::get_if<CheckedIntegerValue>(&*outcome);
  return value == nullptr ? std::nullopt
                          : std::optional<CheckedIntegerValue>{*value};
}

[[nodiscard]] CheckedIntegerValue lesser(CheckedIntegerValue left,
                                         CheckedIntegerValue right) {
  return compare(left, right) <= 0 ? left : right;
}

[[nodiscard]] std::optional<IntegerFact>
remainderFact(const IntegerFact &left, const IntegerFact &right) {
  if (left.domain != right.domain || right.lower != right.upper) {
    return std::nullopt;
  }
  const CheckedIntegerValue divisor = normalizeCheckedInteger(right.lower);
  if (divisor.magnitude == 0) {
    return std::nullopt;
  }

  const CheckedIntegerValue zero;
  const CheckedIntegerValue positiveLimit{.magnitude = divisor.magnitude -
                                                       std::uint64_t{1}};
  const CheckedIntegerValue negativeLimit = normalizeCheckedInteger(
      {.negative = true, .magnitude = positiveLimit.magnitude});
  IntegerFact result{
      .domain = left.domain,
      .lower = zero,
      .upper = positiveLimit,
      .wideningEnvelope =
          std::pair{left.domain.signedValue ? negativeLimit : zero,
                    positiveLimit},
      .evidence = merged(left.evidence, right.evidence)};

  if (!left.domain.signedValue || compare(left.lower, zero) >= 0) {
    if (compare(left.upper,
                CheckedIntegerValue{.magnitude = divisor.magnitude}) < 0) {
      result.lower = left.lower;
      result.upper = left.upper;
    } else {
      result.upper = lesser(left.upper, positiveLimit);
    }
    return result;
  }

  if (compare(left.upper, zero) <= 0) {
    if (left.lower.magnitude < divisor.magnitude) {
      result.lower = left.lower;
      result.upper = left.upper;
    } else {
      result.lower = normalizeCheckedInteger(
          {.negative = true,
           .magnitude =
               std::min(left.lower.magnitude, positiveLimit.magnitude)});
      result.upper = zero;
    }
    return result;
  }

  result.lower = normalizeCheckedInteger(
      {.negative = true,
       .magnitude = std::min(left.lower.magnitude, positiveLimit.magnitude)});
  result.upper = lesser(left.upper, positiveLimit);
  return result;
}

[[nodiscard]] std::optional<IntegerFact>
bitwiseAndFact(const IntegerFact &left, const IntegerFact &right) {
  if (left.domain != right.domain) {
    return std::nullopt;
  }
  const IntegerFact *mask = nullptr;
  if (left.lower == left.upper &&
      !normalizeCheckedInteger(left.lower).negative) {
    mask = &left;
  } else if (right.lower == right.upper &&
             !normalizeCheckedInteger(right.lower).negative) {
    mask = &right;
  }
  if (mask == nullptr) {
    return std::nullopt;
  }
  const CheckedIntegerValue zero;
  const CheckedIntegerValue upper = normalizeCheckedInteger(mask->lower);
  return IntegerFact{.domain = left.domain,
                     .lower = zero,
                     .upper = upper,
                     .wideningEnvelope = std::pair{zero, upper},
                     .evidence = merged(left.evidence, right.evidence)};
}

[[nodiscard]] std::optional<IntegerFact>
binaryFact(CheckedIntegerOperation operation, const IntegerFact &left,
           const IntegerFact &right) {
  if (left.domain != right.domain) {
    return std::nullopt;
  }
  std::vector<CheckedIntegerValue> results;
  const auto evaluate = [&](CheckedIntegerValue lhs, CheckedIntegerValue rhs) {
    const std::optional<CheckedIntegerValue> value = evaluatedValue(
        evaluateCheckedIntegerBinary(operation, lhs, rhs, left.domain));
    if (value) {
      results.push_back(*value);
    }
    return value.has_value();
  };
  bool safe = true;
  switch (operation) {
  case CheckedIntegerOperation::Remainder:
    return remainderFact(left, right);
  case CheckedIntegerOperation::BitwiseAnd:
    return bitwiseAndFact(left, right);
  case CheckedIntegerOperation::Divide:
    // Division by one exact nonzero value is monotone (possibly reversed),
    // including GTI's truncation toward zero. Evaluate both endpoints with
    // the canonical fixed-width rules; signed-minimum / -1 fails closed.
    if (right.lower != right.upper || right.lower.magnitude == 0)
      return std::nullopt;
    safe =
        evaluate(left.lower, right.lower) && evaluate(left.upper, right.lower);
    break;
  case CheckedIntegerOperation::Add:
    safe =
        evaluate(left.lower, right.lower) && evaluate(left.upper, right.upper);
    break;
  case CheckedIntegerOperation::Subtract:
    safe =
        evaluate(left.lower, right.upper) && evaluate(left.upper, right.lower);
    break;
  case CheckedIntegerOperation::Multiply:
    safe = evaluate(left.lower, right.lower) &&
           evaluate(left.lower, right.upper) &&
           evaluate(left.upper, right.lower) &&
           evaluate(left.upper, right.upper);
    break;
  default:
    return std::nullopt;
  }
  if (!safe || results.empty()) {
    return std::nullopt;
  }
  const auto less = [](CheckedIntegerValue lhs, CheckedIntegerValue rhs) {
    return compare(lhs, rhs) < 0;
  };
  IntegerFact result{
      .domain = left.domain,
      .lower = *std::min_element(results.begin(), results.end(), less),
      .upper = *std::max_element(results.begin(), results.end(), less),
      .evidence = merged(left.evidence, right.evidence)};
  const auto stableBounds = [](const IntegerFact &fact) {
    if (fact.wideningEnvelope) {
      return fact.wideningEnvelope;
    }
    return fact.lower == fact.upper
               ? std::optional<std::pair<CheckedIntegerValue,
                                         CheckedIntegerValue>>{std::pair{
                     fact.lower, fact.upper}}
               : std::nullopt;
  };
  const auto leftBounds = stableBounds(left);
  const auto rightBounds = stableBounds(right);
  if (!leftBounds || !rightBounds) {
    return result;
  }
  std::vector<CheckedIntegerValue> envelopeValues;
  const auto evaluateEnvelope = [&](CheckedIntegerValue lhs,
                                    CheckedIntegerValue rhs) {
    const std::optional<CheckedIntegerValue> value = evaluatedValue(
        evaluateCheckedIntegerBinary(operation, lhs, rhs, left.domain));
    if (value) {
      envelopeValues.push_back(*value);
    }
    return value.has_value();
  };
  bool stable = true;
  switch (operation) {
  case CheckedIntegerOperation::Add:
    stable = evaluateEnvelope(leftBounds->first, rightBounds->first) &&
             evaluateEnvelope(leftBounds->second, rightBounds->second);
    break;
  case CheckedIntegerOperation::Subtract:
    stable = evaluateEnvelope(leftBounds->first, rightBounds->second) &&
             evaluateEnvelope(leftBounds->second, rightBounds->first);
    break;
  case CheckedIntegerOperation::Divide:
    stable = rightBounds->first == rightBounds->second &&
             rightBounds->first.magnitude != 0 &&
             evaluateEnvelope(leftBounds->first, rightBounds->first) &&
             evaluateEnvelope(leftBounds->second, rightBounds->first);
    break;
  case CheckedIntegerOperation::Multiply:
    stable = evaluateEnvelope(leftBounds->first, rightBounds->first) &&
             evaluateEnvelope(leftBounds->first, rightBounds->second) &&
             evaluateEnvelope(leftBounds->second, rightBounds->first) &&
             evaluateEnvelope(leftBounds->second, rightBounds->second);
    break;
  default:
    stable = false;
    break;
  }
  if (stable && !envelopeValues.empty()) {
    result.wideningEnvelope = std::pair{
        *std::min_element(envelopeValues.begin(), envelopeValues.end(), less),
        *std::max_element(envelopeValues.begin(), envelopeValues.end(), less)};
  }
  return result;
}

[[nodiscard]] std::optional<IntegerFact>
negatedFact(const IntegerFact &operand) {
  const std::optional<CheckedIntegerValue> lower =
      evaluatedValue(evaluateCheckedIntegerUnary(
          CheckedIntegerOperation::Negate, operand.upper, operand.domain));
  const std::optional<CheckedIntegerValue> upper =
      evaluatedValue(evaluateCheckedIntegerUnary(
          CheckedIntegerOperation::Negate, operand.lower, operand.domain));
  if (!lower || !upper) {
    return std::nullopt;
  }
  return IntegerFact{.domain = operand.domain,
                     .lower = *lower,
                     .upper = *upper,
                     .evidence = operand.evidence};
}

[[nodiscard]] std::optional<IntegerFact>
convertedIntegerFact(const IntegerFact &source, CheckedIntegerDomain target) {
  if (!checkedIntegerFits(source.lower, target) ||
      !checkedIntegerFits(source.upper, target)) {
    return std::nullopt;
  }
  std::optional<std::pair<CheckedIntegerValue, CheckedIntegerValue>> envelope;
  if (source.wideningEnvelope &&
      checkedIntegerFits(source.wideningEnvelope->first, target) &&
      checkedIntegerFits(source.wideningEnvelope->second, target)) {
    envelope = source.wideningEnvelope;
  }
  return IntegerFact{.domain = target,
                     .lower = source.lower,
                     .upper = source.upper,
                     .wideningEnvelope = std::move(envelope),
                     .evidence = source.evidence};
}

// A checked conversion's normal continuation contains only values shared by
// the source and target domains. In particular, converting an unknown signed
// narrow integer to a wider unsigned integer preserves its small upper bound.
// This is a postcondition, never evidence that the conversion cannot fail.
[[nodiscard]] std::optional<IntegerFact>
successfulConvertedIntegerFact(const IntegerFact &source,
                               CheckedIntegerDomain target) {
  const auto lower = compare(source.lower, minimumValue(target)) < 0
                         ? minimumValue(target)
                         : source.lower;
  const auto upper = lesser(source.upper, maximumValue(target));
  if (compare(lower, upper) > 0)
    return std::nullopt;
  const auto envelope = source.wideningEnvelope.value_or(
      std::pair{minimumValue(source.domain), maximumValue(source.domain)});
  const auto envelopeLower = compare(envelope.first, minimumValue(target)) < 0
                                 ? minimumValue(target)
                                 : envelope.first;
  const auto envelopeUpper = lesser(envelope.second, maximumValue(target));
  return IntegerFact{.domain = target,
                     .lower = lower,
                     .upper = upper,
                     .wideningEnvelope =
                         std::pair{envelopeLower, envelopeUpper},
                     .evidence = source.evidence};
}

[[nodiscard]] std::optional<IntegerFact>
integerForValue(const MirBody &body, const AbstractState &state,
                MirValueId value) {
  const auto known = state.integers.find(value);
  if (known != state.integers.end()) {
    return known->second;
  }
  const MirValue *mirValue = body.findValue(value);
  const std::optional<CheckedIntegerDomain> domain =
      mirValue == nullptr ? std::nullopt
                          : constantIntegerDomain(mirValue->info.type);
  if (!domain) {
    return std::nullopt;
  }
  Evidence evidence;
  addValue(evidence, value);
  return fullIntegerFact(*domain, std::move(evidence));
}

[[nodiscard]] std::optional<IntegerFact>
integerForPlace(const MirBody &body, const AbstractState &state,
                MirPlaceId place) {
  const auto known = state.integerPlaces.find(place);
  if (known != state.integerPlaces.end()) {
    return known->second;
  }
  const MirPlace *mirPlace = body.findPlace(place);
  const std::optional<CheckedIntegerDomain> domain =
      mirPlace == nullptr ? std::nullopt
                          : constantIntegerDomain(mirPlace->type);
  if (!domain) {
    return std::nullopt;
  }
  Evidence evidence;
  addPlace(evidence, place);
  return fullIntegerFact(*domain, std::move(evidence));
}

[[nodiscard]] bool immutableScalarBinding(const MirBody &body, MirPlaceId id) {
  const auto *place = body.findPlace(id);
  return place && place->root == MirPlaceRootKind::Binding &&
         place->binding != 0 && place->projections.empty() &&
         place->access == AccessMode::ReadOnly &&
         !place->traits.containsBorrowedState &&
         constantIntegerDomain(place->type).has_value();
}

[[nodiscard]] std::optional<IntegerFact>
integerForOperand(const MirBody &body, const AbstractState &state,
                  const MirOperand &operand) {
  if (operand.literal) {
    return literalIntegerFact(*operand.literal, operand.type);
  }
  if (operand.kind == MirOperandKind::Value && operand.value != 0) {
    return integerForValue(body, state, operand.value);
  }
  if (operand.place != 0) {
    return integerForPlace(body, state, operand.place);
  }
  return std::nullopt;
}

[[nodiscard]] bool singleton(const IntegerFact &fact) {
  return fact.lower == fact.upper;
}

[[nodiscard]] const SemanticType *
addressPointeeType(const MirBody &body, const ScalarAddress &address) {
  if (!address.subobject.empty())
    return &address.subobjectType;
  if (address.kind == AddressOriginKind::EntryPointerField)
    return &address.fieldPointee;
  const auto *place = body.findPlace(address.place);
  if (!place)
    return nullptr;
  if (address.kind == AddressOriginKind::ExistingPlace)
    return &place->type;
  return place->type.kind == SemanticType::RawPointer &&
                 place->type.arguments.size() == 1
             ? &place->type.arguments.front()
             : nullptr;
}

[[nodiscard]] const SemanticType *
ownedPointeeFieldType(const MirProgram *program, const SemanticType &root,
                      const FieldPath &path) {
  const SemanticType *type = &root;
  if (!program || path.size() > 32)
    return path.empty() ? type : nullptr;
  for (const auto field : path) {
    if (type->kind != SemanticType::Class)
      return nullptr;
    const MirClassInstance *owner = findClass(*program, *type);
    if (!owner || owner->kind == ClassKind::Union || owner->unionLayout ||
        owner->compilerCapability != CompilerCapabilityTypeKind::None ||
        !owner->bases.empty() || !owner->structuralBases.empty())
      return nullptr;
    const auto member = std::find_if(
        owner->declaredFields.begin(), owner->declaredFields.end(),
        [&](const auto &candidate) { return candidate.symbol == field; });
    if (member == owner->declaredFields.end())
      return nullptr;
    type = &member->type;
  }
  return type;
}

[[nodiscard]] std::optional<ScalarAddress>
projectPointee(const MirProgram *program, const MirBody &body,
               ScalarAddress pointer, const FieldPath &path) {
  if (path.empty())
    return pointer;
  const auto *root = addressPointeeType(body, pointer);
  const auto *type =
      root ? ownedPointeeFieldType(program, *root, path) : nullptr;
  if (!type || path.size() + pointer.subobject.size() > 32)
    return std::nullopt;
  pointer.subobject.insert(pointer.subobject.end(), path.begin(), path.end());
  pointer.subobjectType = *type;
  return pointer;
}

[[nodiscard]] std::optional<ScalarAddress>
scalarAddressForOperand(const MirBody &body, const AbstractState &state,
                        const MirOperand &operand) {
  if (operand.type.kind != SemanticType::RawPointer ||
      operand.type.arguments.size() != 1)
    return std::nullopt;
  const auto found = state.scalarAddressValues.find(operand.value);
  if (operand.kind != MirOperandKind::Value ||
      found == state.scalarAddressValues.end())
    return std::nullopt;
  const auto *pointee = addressPointeeType(body, found->second);
  return pointee && *pointee == operand.type.arguments.front()
             ? std::optional{found->second}
             : std::nullopt;
}

[[nodiscard]] std::optional<ScalarAddress>
borrowedAddressForPlace(const MirProgram *program, const MirBody &body,
                        const AbstractState &state, MirPlaceId id) {
  const auto *place = body.findPlace(id);
  if (!place)
    return std::nullopt;
  std::optional<ScalarAddress> result;
  std::size_t firstField = 0;
  if (place->root == MirPlaceRootKind::Loan) {
    const auto found = state.borrowedAddresses.find(place->loan);
    if (found != state.borrowedAddresses.end())
      result = found->second;
  } else {
    if (place->root != MirPlaceRootKind::Binding ||
        place->projections.empty() ||
        place->projections.front().kind != MirProjectionKind::Dereference)
      return std::nullopt;
    firstField = 1;
    for (const auto &[id, pointer] : state.borrowedAddresses) {
      const auto *loan = body.findLoan(id);
      if (!loan || std::find(loan->carriers.begin(), loan->carriers.end(),
                             place->binding) == loan->carriers.end())
        continue;
      if (result && addressKey(*result) != addressKey(pointer))
        return std::nullopt;
      result = pointer;
    }
  }
  FieldPath path;
  for (std::size_t index = firstField; index < place->projections.size();
       ++index) {
    const auto &projection = place->projections[index];
    if (projection.kind != MirProjectionKind::Field || !projection.field)
      return std::nullopt;
    path.push_back(projection.field);
  }
  if (result)
    result = projectPointee(program, body, *result, path);
  if (result && (!addressPointeeType(body, *result) ||
                 *addressPointeeType(body, *result) != place->type))
    return std::nullopt;
  return result;
}

[[nodiscard]] bool sameRegion(const AddressRegion &left,
                              const AddressRegion &right) {
  return addressKey(left.base) == addressKey(right.base) &&
         left.base.subobjectType == right.base.subobjectType &&
         left.offsets.domain == right.offsets.domain &&
         left.offsets.lower == right.offsets.lower &&
         left.offsets.upper == right.offsets.upper;
}

// The region counterpart of borrowedAddressForPlace. Callers consult exact
// addresses first; a region never stands in for one exact cell.
[[nodiscard]] std::optional<AddressRegion>
borrowedRegionForPlace(const MirProgram *program, const MirBody &body,
                       const AbstractState &state, MirPlaceId id) {
  const auto *place = body.findPlace(id);
  if (!place)
    return std::nullopt;
  std::optional<AddressRegion> result;
  std::size_t firstField = 0;
  if (place->root == MirPlaceRootKind::Loan) {
    const auto found = state.borrowedRegions.find(place->loan);
    if (found != state.borrowedRegions.end())
      result = found->second;
  } else {
    if (place->root != MirPlaceRootKind::Binding ||
        place->projections.empty() ||
        place->projections.front().kind != MirProjectionKind::Dereference)
      return std::nullopt;
    firstField = 1;
    for (const auto &[id, region] : state.borrowedRegions) {
      const auto *loan = body.findLoan(id);
      if (!loan || std::find(loan->carriers.begin(), loan->carriers.end(),
                             place->binding) == loan->carriers.end())
        continue;
      if (result && !sameRegion(*result, region))
        return std::nullopt;
      result = region;
    }
  }
  if (!result)
    return std::nullopt;
  FieldPath path;
  for (std::size_t index = firstField; index < place->projections.size();
       ++index) {
    const auto &projection = place->projections[index];
    if (projection.kind != MirProjectionKind::Field || !projection.field)
      return std::nullopt;
    path.push_back(projection.field);
  }
  auto base = projectPointee(program, body, result->base, path);
  if (!base || !addressPointeeType(body, *base) ||
      *addressPointeeType(body, *base) != place->type)
    return std::nullopt;
  result->base = std::move(*base);
  return result;
}

[[nodiscard]] std::optional<IntegerFact>
integerInRegion(const MirBody &body, const AbstractState &state,
                const AddressRegion &region, const SemanticType &type);

[[nodiscard]] std::optional<IntegerFact>
integerInPrefix(const MirProgram *program, MirBodyAddress address,
                const MirBody &body, const AbstractState &state,
                const ScalarAddress &pointer, const SemanticType &type);

[[nodiscard]] std::optional<IntegerFact>
integerAtAddress(const MirBody &body, const AbstractState &state,
                 const ScalarAddress &pointer, const SemanticType &type,
                 const MirProgram *program = nullptr,
                 MirBodyAddress address = {}) {
  const auto *pointee = addressPointeeType(body, pointer);
  if (!pointee || *pointee != type)
    return std::nullopt;
  const auto initialized = state.constructedScalars.find(addressKey(pointer));
  if (initialized != state.constructedScalars.end() &&
      constantIntegerDomain(type) == initialized->second.value.domain)
    return initialized->second.value;
  if (pointer.kind == AddressOriginKind::ExistingPlace &&
      pointer.elementOffset == 0 && !pointer.index)
    return integerForPlace(body, state, pointer.place);
  return integerInPrefix(program, address, body, state, pointer, type);
}

template <typename Key>
void joinScalarAddresses(std::map<Key, ScalarAddress> &target,
                         const std::map<Key, ScalarAddress> &incoming) {
  for (auto entry = target.begin(); entry != target.end();) {
    const auto found = incoming.find(entry->first);
    if (found == incoming.end() || entry->second.place != found->second.place ||
        entry->second.kind != found->second.kind ||
        entry->second.field != found->second.field ||
        entry->second.fieldPointee != found->second.fieldPointee ||
        entry->second.observation != found->second.observation ||
        entry->second.subobject != found->second.subobject ||
        entry->second.subobjectType != found->second.subobjectType ||
        entry->second.index != found->second.index ||
        entry->second.elementOffset != found->second.elementOffset)
      entry = target.erase(entry);
    else {
      entry->second.evidence =
          merged(entry->second.evidence, found->second.evidence);
      ++entry;
    }
  }
}

[[nodiscard]] std::optional<ScalarAddress>
offsetAddress(ScalarAddress address, std::uint64_t offset, bool subtract) {
  if (offset && !address.subobject.empty())
    return std::nullopt;
  if (subtract) {
    if (offset > address.elementOffset)
      return std::nullopt;
    address.elementOffset -= offset;
  } else {
    if (offset >
        std::numeric_limits<std::uint64_t>::max() - address.elementOffset)
      return std::nullopt;
    address.elementOffset += offset;
  }
  return address;
}

// A pointer's SSA address value is independent of the pointee's mutable
// memory. Read-only by-value bindings likewise retain that value. This does
// not preserve liveness, initialized contents or any dereference permission.
void preserveEntryPointerIdentities(const MirBody &body, AbstractState &state,
                                    bool vacantConstruction = false) {
  if (!vacantConstruction) {
    state.fieldAddresses.clear();
    state.borrowedAddresses.clear();
    state.borrowedRegions.clear();
  }
  std::erase_if(state.scalarAddressValues, [&](const auto &entry) {
    return entry.second.kind != AddressOriginKind::EntryPointer &&
           !(vacantConstruction &&
             entry.second.kind == AddressOriginKind::EntryPointerField);
  });
  std::erase_if(state.scalarAddressPlaces, [&](const auto &entry) {
    // Constructing an object in vacant storage cannot overwrite a live owned
    // pointer field. Unknown memory writes still retire this relation.
    if (vacantConstruction &&
        entry.second.kind == AddressOriginKind::EntryPointerField)
      return false;
    const auto *place = body.findPlace(entry.first);
    return entry.second.kind != AddressOriginKind::EntryPointer || !place ||
           place->root != MirPlaceRootKind::Binding || !place->binding ||
           !place->projections.empty() ||
           place->access != AccessMode::ReadOnly ||
           place->type.kind != SemanticType::RawPointer ||
           place->traits.containsBorrowedState;
  });
}

[[nodiscard]] std::optional<EntryRelativeField>
shiftEntryRelative(EntryRelativeField value, CheckedIntegerValue offset) {
  const auto result =
      evaluateCheckedIntegerBinary(CheckedIntegerOperation::Add, value.offset,
                                   offset, {.width = 64, .signedValue = true});
  if (!result || !std::holds_alternative<CheckedIntegerValue>(*result))
    return std::nullopt;
  value.offset = std::get<CheckedIntegerValue>(*result);
  return value;
}

[[nodiscard]] std::optional<IntegerFact>
applyEntryRelative(const IntegerFact &value, const EntryRelativeField &update) {
  if (value.domain != update.domain)
    return std::nullopt;
  auto offset = normalizeCheckedInteger(update.offset);
  auto operation = CheckedIntegerOperation::Add;
  if (!checkedIntegerFits(offset, value.domain)) {
    if (!offset.negative)
      return std::nullopt;
    offset.negative = false;
    if (!checkedIntegerFits(offset, value.domain))
      return std::nullopt;
    operation = CheckedIntegerOperation::Subtract;
  }
  return binaryFact(operation, value,
                    {.domain = value.domain, .lower = offset, .upper = offset});
}

[[nodiscard]] std::optional<EntryRelativeField>
entryRelativeValue(const AbstractState &state, const MirOperand &operand) {
  if (operand.kind != MirOperandKind::Value)
    return std::nullopt;
  const auto found = state.entryRelativeValues.find(operand.value);
  return found != state.entryRelativeValues.end() &&
                 constantIntegerDomain(operand.type) == found->second.domain
             ? std::optional{found->second}
             : std::nullopt;
}

template <typename Key>
void joinEntryRelative(std::map<Key, EntryRelativeField> &target,
                       const std::map<Key, EntryRelativeField> &incoming) {
  for (auto entry = target.begin(); entry != target.end();) {
    const auto found = incoming.find(entry->first);
    if (found == incoming.end() || entry->second.field != found->second.field ||
        entry->second.domain != found->second.domain ||
        entry->second.offset != found->second.offset) {
      entry = target.erase(entry);
    } else {
      entry->second.evidence =
          merged(entry->second.evidence, found->second.evidence);
      ++entry;
    }
  }
}

[[nodiscard]] std::optional<EntryRelativeField>
computeEntryRelative(const MirBody &body, const AbstractState &state,
                     const MirInstruction &instruction,
                     MirOperation operation) {
  if (!instruction.result)
    return std::nullopt;
  const auto domain = constantIntegerDomain(instruction.info.type);
  if (operation == MirOperation::Identity && instruction.operands.size() == 1) {
    auto value = entryRelativeValue(state, instruction.operands.front());
    return value && domain == value->domain ? value : std::nullopt;
  }
  if ((operation != MirOperation::Add && operation != MirOperation::Subtract) ||
      instruction.operands.size() != 2)
    return std::nullopt;
  auto value = entryRelativeValue(state, instruction.operands[0]);
  auto constant = integerForOperand(body, state, instruction.operands[1]);
  if (!value && operation == MirOperation::Add) {
    value = entryRelativeValue(state, instruction.operands[1]);
    constant = integerForOperand(body, state, instruction.operands[0]);
  }
  if (!value || !constant || !singleton(*constant) || domain != value->domain ||
      constant->domain != value->domain)
    return std::nullopt;
  auto offset = constant->lower;
  if (operation == MirOperation::Subtract)
    offset.negative = !offset.negative;
  if (!checkedIntegerFits(normalizeCheckedInteger(offset),
                          {.width = 64, .signedValue = true}))
    return std::nullopt;
  value->evidence = merged(value->evidence, constant->evidence);
  return shiftEntryRelative(*value, offset);
}

void stabilize(IntegerFact &fact) {
  fact.wideningEnvelope = std::pair{fact.lower, fact.upper};
}

void stabilize(ObjectFact &object) {
  for (auto &[path, fact] : object.integers) {
    (void)path;
    stabilize(fact);
  }
  if (object.elements) {
    stabilize(*object.elements);
  }
  for (auto &[path, fact] : object.elementIntegers) {
    (void)path;
    stabilize(fact);
  }
  for (auto &[path, fact] : object.scalarPointees) {
    (void)path;
    stabilize(fact);
  }
  for (auto &[path, fact] : object.prefixes) {
    (void)path;
    stabilize(fact);
  }
}

[[nodiscard]] IntegerFact joinedInteger(const IntegerFact &left,
                                        const IntegerFact &right, bool widen);

[[nodiscard]] IntegerFact joinedElementFact(const IntegerFact &existing,
                                            const IntegerFact &incoming) {
  IntegerFact result = joinedInteger(existing, incoming, false);
  const std::optional<std::pair<CheckedIntegerValue, CheckedIntegerValue>>
      incomingEnvelope =
          incoming.wideningEnvelope
              ? incoming.wideningEnvelope
              : (singleton(incoming)
                     ? std::optional<std::pair<CheckedIntegerValue,
                                               CheckedIntegerValue>>{std::pair{
                           incoming.lower, incoming.upper}}
                     : std::nullopt);
  if (!incomingEnvelope || existing.domain != incoming.domain) {
    return result;
  }
  const auto existingEnvelope = existing.wideningEnvelope.value_or(
      std::pair{existing.lower, existing.upper});
  result.wideningEnvelope =
      std::pair{compare(existingEnvelope.first, incomingEnvelope->first) <= 0
                    ? existingEnvelope.first
                    : incomingEnvelope->first,
                compare(existingEnvelope.second, incomingEnvelope->second) >= 0
                    ? existingEnvelope.second
                    : incomingEnvelope->second};
  return result;
}

[[nodiscard]] std::optional<CheckedIntegerValue>
adjust(CheckedIntegerValue value, int delta, CheckedIntegerDomain domain) {
  const CheckedIntegerValue one{.magnitude = 1};
  return evaluatedValue(
      evaluateCheckedIntegerBinary(delta < 0 ? CheckedIntegerOperation::Subtract
                                             : CheckedIntegerOperation::Add,
                                   value, one, domain));
}

[[nodiscard]] bool intersect(IntegerFact &fact,
                             std::optional<CheckedIntegerValue> lower,
                             std::optional<CheckedIntegerValue> upper,
                             Evidence evidence) {
  if (lower && compare(*lower, fact.lower) > 0) {
    fact.lower = *lower;
  }
  if (upper && compare(*upper, fact.upper) < 0) {
    fact.upper = *upper;
  }
  if (compare(fact.lower, fact.upper) > 0) {
    return false;
  }
  fact.evidence = merged(std::move(fact.evidence), evidence);
  return true;
}

[[nodiscard]] const MirInstruction *definingInstruction(const MirBody &body,
                                                        MirValueId value) {
  const MirValue *definition = body.findValue(value);
  const MirBlock *block = definition == nullptr
                              ? nullptr
                              : body.findBlock(definition->definitionBlock);
  if (block == nullptr) {
    return nullptr;
  }
  const auto found =
      std::find_if(block->instructions.begin(), block->instructions.end(),
                   [&](const MirInstruction &instruction) {
                     return instruction.id == definition->definition &&
                            instruction.result == value;
                   });
  return found == block->instructions.end() ? nullptr : &*found;
}

[[nodiscard]] std::vector<HirBindingId>
parameterBindings(const MirProgram &program, MirBodyAddress address);
[[nodiscard]] std::vector<SemanticType>
parameterTypes(const MirProgram &program, MirBodyAddress address);

[[nodiscard]] std::optional<std::size_t>
parameterOrdinal(const std::vector<HirBindingId> &bindings,
                 const std::vector<SemanticType> &types,
                 const MirPlace &place) {
  if (place.root != MirPlaceRootKind::Binding || !place.binding ||
      bindings.size() != types.size())
    return std::nullopt;
  std::size_t occurrence = 0;
  if (!place.projections.empty()) {
    if (place.projections.size() != 1 ||
        place.projections.front().kind != MirProjectionKind::PackElement ||
        !place.projections.front().constantIndex)
      return std::nullopt;
    occurrence = *place.projections.front().constantIndex;
  } else if (std::count(bindings.begin(), bindings.end(), place.binding) != 1) {
    return std::nullopt;
  }
  for (std::size_t index = 0; index < bindings.size(); ++index)
    if (bindings[index] == place.binding) {
      if (occurrence == 0)
        return types[index] == place.type ? std::optional{index} : std::nullopt;
      --occurrence;
    }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::size_t>
parameterOrdinal(const MirProgram &program, MirBodyAddress address,
                 const MirPlace &place) {
  return parameterOrdinal(parameterBindings(program, address),
                          parameterTypes(program, address), place);
}

[[nodiscard]] std::vector<MirPlaceId> parameterPlaces(const MirProgram &program,
                                                      MirBodyAddress address,
                                                      const MirBody &body) {
  const auto bindings = parameterBindings(program, address);
  const auto types = parameterTypes(program, address);
  std::vector<MirPlaceId> roots(types.size());
  if (roots.empty())
    return roots;
  for (const auto &place : body.places)
    if (const auto index = parameterOrdinal(bindings, types, place))
      if (!roots[*index])
        roots[*index] = place.id;
  return roots;
}

[[nodiscard]] std::optional<IntegerFact>
prefixEnvelopeAt(const AbstractState &state, const ScalarAddress &pointer,
                 const IntegerFact &offset, const SemanticType &type) {
  // Every displacement in `offset` must lie inside one current initialized
  // prefix at this exact base; the index of `pointer` itself is ignored.
  if (offset.lower.negative)
    return std::nullopt;
  for (const auto &[field, base] : state.fieldAddresses) {
    if (base.index || !base.subobject.empty() ||
        pointer.elementOffset < base.elementOffset)
      continue;
    auto identity = addressKey(pointer);
    identity.index.reset();
    identity.elementOffset = base.elementOffset;
    identity.subobject.clear();
    if (identity != addressKey(base))
      continue;
    const auto object = state.objects.find(field.root);
    if (object == state.objects.end())
      continue;
    const auto displacement = pointer.elementOffset - base.elementOffset;
    if (offset.upper.magnitude >
        std::numeric_limits<std::uint64_t>::max() - displacement)
      continue;
    const auto last = offset.upper.magnitude + displacement;
    for (const auto &[path, envelope] : object->second.prefixes) {
      if (path.pointer != field.path || path.subobject != pointer.subobject ||
          constantIntegerDomain(type) != envelope.domain)
        continue;
      const auto end = object->second.integers.find(path.end);
      if (end == object->second.integers.end() || end->second.lower.negative ||
          last >= end->second.lower.magnitude)
        continue;
      auto result = envelope;
      result.evidence = merged(result.evidence, offset.evidence);
      result.evidence = merged(result.evidence, end->second.evidence);
      result.evidence = merged(result.evidence, pointer.evidence);
      return result;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<IntegerFact>
integerInPrefix(const MirProgram *program, MirBodyAddress address,
                const MirBody &body, const AbstractState &state,
                const ScalarAddress &pointer, const SemanticType &type) {
  if (!program)
    return std::nullopt;
  std::optional<IntegerFact> offset;
  if (pointer.index) {
    const auto &index = *pointer.index;
    if (index.parameter) {
      const auto roots = parameterPlaces(*program, address, body);
      if (*index.parameter < roots.size())
        offset = integerForPlace(body, state, roots[*index.parameter]);
    } else if (const auto receiver = state.objects.find(thisRoot(body));
               receiver != state.objects.end()) {
      const auto current = receiver->second.integers.find(index.field);
      if (current != receiver->second.integers.end())
        offset = current->second;
    }
    if (offset && offset->domain == index.domain)
      offset = applyEntryRelative(
          *offset, EntryRelativeField{index.field, index.domain, index.offset});
    else
      offset.reset();
  } else {
    offset = IntegerFact{.domain = {.width = 64, .signedValue = false},
                         .lower = {},
                         .upper = {}};
  }
  return offset ? prefixEnvelopeAt(state, pointer, *offset, type)
                : std::nullopt;
}

[[nodiscard]] std::optional<IntegerFact>
integerInRegion(const MirBody &body, const AbstractState &state,
                const AddressRegion &region, const SemanticType &type) {
  const auto *pointee = addressPointeeType(body, region.base);
  return pointee && *pointee == type
             ? prefixEnvelopeAt(state, region.base, region.offsets, type)
             : std::nullopt;
}

[[nodiscard]] std::optional<std::size_t>
readonlyIntegerParameter(const MirProgram *program, MirBodyAddress address,
                         const MirBody &body, MirOperand operand) {
  if (!program || !constantIntegerDomain(operand.type))
    return std::nullopt;
  std::set<MirValueId> seen;
  while (operand.kind == MirOperandKind::Value && operand.value &&
         seen.insert(operand.value).second) {
    const auto *instruction = definingInstruction(body, operand.value);
    if (!instruction || instruction->operands.size() != 1 ||
        instruction->info.type != operand.type ||
        instruction->operands.front().type != operand.type ||
        instruction->rawMemoryAccess || !instruction->lifecycle.empty() ||
        instruction->unsafeOperation != UnsafeOperationKind::None ||
        instruction->intrinsic != IntrinsicKind::None ||
        instruction->receiver || instruction->destination)
      return std::nullopt;
    const auto effect = effects(*instruction);
    if (effect.writesUnknownMemory || effect.invokesUserCode ||
        effect.invokesRuntime || effect.maySynchronize)
      return std::nullopt;
    const bool transport =
        instruction->kind == MirInstructionKind::Load ||
        instruction->kind == MirInstructionKind::Move ||
        (instruction->kind == MirInstructionKind::CallInput &&
         instruction->operation == MirOperation::None) ||
        (instruction->kind == MirInstructionKind::Compute &&
         instruction->operation == MirOperation::Identity);
    if (!transport)
      return std::nullopt;
    operand = instruction->operands.front();
  }
  const auto *place = body.findPlace(operand.place);
  if (!place || place->root != MirPlaceRootKind::Binding || !place->binding ||
      place->access != AccessMode::ReadOnly ||
      place->traits.containsBorrowedState || place->type != operand.type)
    return std::nullopt;
  // Concrete pack formals repeat their one binding in call-argument order.
  // The verified PackElement identity selects an occurrence, not a scalar
  // field inferred from a library name or a coincidentally matching type.
  return parameterOrdinal(*program, address, *place);
}

[[nodiscard]] std::optional<std::size_t>
readonlyRecordParameter(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body, MirOperand operand) {
  if (!program || operand.type.kind != SemanticType::Class)
    return std::nullopt;
  std::set<MirValueId> seen;
  while (operand.kind == MirOperandKind::Value && operand.value &&
         seen.insert(operand.value).second) {
    const auto *instruction = definingInstruction(body, operand.value);
    if (!instruction || instruction->operands.size() != 1 ||
        instruction->info.type != operand.type ||
        instruction->operands.front().type != operand.type)
      return std::nullopt;
    if (!isMirStructuralValueTransfer(*program, *instruction) &&
        !(instruction->kind == MirInstructionKind::Load &&
          instruction->lifecycle.empty() && !instruction->rawMemoryAccess &&
          instruction->unsafeOperation == UnsafeOperationKind::None))
      return std::nullopt;
    operand = instruction->operands.front();
  }
  const auto *place = body.findPlace(operand.place);
  if (!place || place->access != AccessMode::ReadOnly ||
      place->traits.containsBorrowedState || place->type != operand.type)
    return std::nullopt;
  return parameterOrdinal(*program, address, *place);
}

[[nodiscard]] MirOperation invertedComparison(MirOperation operation) {
  switch (operation) {
  case MirOperation::Less:
    return MirOperation::Greater;
  case MirOperation::LessEqual:
    return MirOperation::GreaterEqual;
  case MirOperation::Greater:
    return MirOperation::Less;
  case MirOperation::GreaterEqual:
    return MirOperation::LessEqual;
  default:
    return operation;
  }
}

// The value an inert stage forwards: a call input staged by value, or an
// identity. Such a stage neither reads memory nor changes the scalar, so it
// shares its source's orders. The walk is bounded like condition staging.
[[nodiscard]] MirValueId orderSource(const MirBody &body, MirValueId value,
                                     Evidence *evidence = nullptr) {
  for (std::size_t depth = 0; value != 0 && depth < 32; ++depth) {
    const MirInstruction *stage = definingInstruction(body, value);
    if (stage == nullptr || stage->operands.size() != 1 ||
        stage->operands.front().kind != MirOperandKind::Value ||
        stage->operands.front().value == 0 || stage->operands.front().literal ||
        stage->operands.front().type != stage->info.type)
      break;
    const bool staged = stage->kind == MirInstructionKind::CallInput &&
                        stage->callInputKind == HirCallInputKind::Value;
    const bool identity = stage->kind == MirInstructionKind::Compute &&
                          stage->operation == MirOperation::Identity;
    if (!staged && !identity)
      break;
    const auto effect = effects(*stage);
    if (stage->rawMemoryAccess ||
        stage->unsafeOperation != UnsafeOperationKind::None ||
        effect.writesPlace || effect.writesUnknownMemory ||
        effect.invokesUserCode || effect.maySynchronize)
      break;
    if (evidence != nullptr) {
      addInstruction(*evidence, stage->id);
      addValue(*evidence, value);
    }
    value = stage->operands.front().value;
  }
  return value;
}

// Whether two values denote one current scalar: the same value, or loads of
// one place or owned field that no possibly aliasing write has retired since.
[[nodiscard]] bool sameCurrentScalar(const AbstractState &state,
                                     MirValueId left, MirValueId right,
                                     Evidence &evidence) {
  if (left == right) {
    return true;
  }
  const auto leftLoad = state.loadedOrigins.find(left);
  const auto rightLoad = state.loadedOrigins.find(right);
  if (leftLoad != state.loadedOrigins.end() &&
      rightLoad != state.loadedOrigins.end() &&
      leftLoad->second == rightLoad->second) {
    addPlace(evidence, leftLoad->second);
    addValue(evidence, left);
    addValue(evidence, right);
    return true;
  }
  const auto leftField = state.fieldOrigins.find(left);
  const auto rightField = state.fieldOrigins.find(right);
  if (leftField != state.fieldOrigins.end() &&
      rightField != state.fieldOrigins.end() &&
      leftField->second == rightField->second) {
    addValue(evidence, left);
    addValue(evidence, right);
    return true;
  }
  return false;
}

// Records the order a comparison of two values of one integer domain
// establishes on the edge taken. A comparison with a literal side refines
// intervals instead.
void recordOrder(const MirBody &body, AbstractState &state, MirBlockId block,
                 const MirInstruction &comparison, MirOperation operation,
                 bool branchTaken, const Evidence &conditionEvidence,
                 MirValueId condition) {
  if (comparison.operands.size() != 2) {
    return;
  }
  const MirOperand &left = comparison.operands[0];
  const MirOperand &right = comparison.operands[1];
  if (left.kind != MirOperandKind::Value ||
      right.kind != MirOperandKind::Value || left.value == 0 ||
      right.value == 0 || left.literal || right.literal ||
      left.type != right.type) {
    return;
  }
  const std::optional<CheckedIntegerDomain> domain =
      constantIntegerDomain(left.type);
  if (!domain) {
    return;
  }
  bool leftLesser = true;
  bool strict = false;
  switch (operation) {
  case MirOperation::Less:
    leftLesser = branchTaken;
    strict = branchTaken;
    break;
  case MirOperation::LessEqual:
    leftLesser = branchTaken;
    strict = !branchTaken;
    break;
  case MirOperation::Greater:
    leftLesser = !branchTaken;
    strict = branchTaken;
    break;
  case MirOperation::GreaterEqual:
    leftLesser = !branchTaken;
    strict = !branchTaken;
    break;
  default:
    return;
  }
  Evidence evidence = conditionEvidence;
  add(evidence, block);
  addInstruction(evidence, comparison.id);
  addValue(evidence, condition);
  const MirValueId lesser =
      orderSource(body, leftLesser ? left.value : right.value, &evidence);
  const MirValueId greater =
      orderSource(body, leftLesser ? right.value : left.value, &evidence);
  if (lesser == greater) {
    // `x < x` holds on no execution; `x <= x` says nothing new.
    if (strict) {
      state.reachable = false;
    }
    return;
  }
  addValue(evidence, lesser);
  addValue(evidence, greater);
  const auto existing = state.orders.find({lesser, greater});
  if (existing != state.orders.end()) {
    existing->second.strict = existing->second.strict || strict;
    existing->second.evidence =
        merged(std::move(existing->second.evidence), evidence);
    return;
  }
  if (state.orders.size() < maxValueOrders) {
    state.orders.emplace(
        std::pair{lesser, greater},
        OrderFact{.domain = *domain, .strict = strict, .evidence = evidence});
  }
}

// Evidence that `lesser < greater` holds for these operands, from an order
// between values denoting the same current scalars. The greater operand may
// add a proved nonnegative amount to the ordered value: its checked addition
// either produced that exact larger value or failed before this point.
[[nodiscard]] std::optional<Evidence>
strictlyOrdered(const MirBody &body, const AbstractState &state,
                const MirOperand &lesserOperand,
                const MirOperand &greaterOperand) {
  if (lesserOperand.kind != MirOperandKind::Value ||
      greaterOperand.kind != MirOperandKind::Value ||
      lesserOperand.value == 0 || greaterOperand.value == 0 ||
      lesserOperand.type != greaterOperand.type) {
    return std::nullopt;
  }
  const std::optional<CheckedIntegerDomain> domain =
      constantIntegerDomain(lesserOperand.type);
  if (!domain) {
    return std::nullopt;
  }
  Evidence staging;
  const MirValueId lesser = orderSource(body, lesserOperand.value, &staging);
  MirValueId greater = orderSource(body, greaterOperand.value, &staging);
  std::vector<std::pair<MirValueId, Evidence>> candidates{{greater, staging}};
  if (const MirInstruction *sum = definingInstruction(body, greater);
      sum != nullptr && sum->kind == MirInstructionKind::Compute &&
      sum->operation == MirOperation::Add && sum->operands.size() == 2 &&
      sum->info.type == greaterOperand.type) {
    for (std::size_t index = 0; index < 2; ++index) {
      const MirOperand &addend = sum->operands[index];
      const MirOperand &base = sum->operands[1 - index];
      const auto increment = integerForOperand(body, state, addend);
      if (!increment || base.kind != MirOperandKind::Value || base.value == 0 ||
          base.type != sum->info.type || increment->lower.negative) {
        continue;
      }
      Evidence evidence = merged(staging, increment->evidence);
      addInstruction(evidence, sum->id);
      addValue(evidence, greater);
      candidates.emplace_back(orderSource(body, base.value, &evidence),
                              std::move(evidence));
    }
  }
  // Search the retained order graph, distinguishing a non-strict path from
  // one containing a strict edge. In particular, a <= b <= c is not a < c.
  // At most two states per retained endpoint are visited; no transitive
  // closure is materialized or added to the dataflow lattice.
  struct Path {
    MirValueId value;
    bool strict;
    Evidence evidence;
  };
  std::vector<Path> paths{{lesser, false, staging}};
  std::set<std::pair<MirValueId, bool>> visited{{lesser, false}};
  for (std::size_t next = 0; next < paths.size(); ++next) {
    const Path path = paths[next];
    for (const auto &[key, fact] : state.orders) {
      if (fact.domain != *domain)
        continue;
      Evidence evidence = merged(path.evidence, fact.evidence);
      if (!sameCurrentScalar(state, path.value, key.first, evidence))
        continue;
      const bool strict = path.strict || fact.strict;
      if (strict) {
        for (const auto &[candidate, candidateEvidence] : candidates) {
          Evidence proof = merged(evidence, candidateEvidence);
          if (sameCurrentScalar(state, key.second, candidate, proof))
            return proof;
        }
      }
      if (visited.emplace(key.second, strict).second)
        paths.push_back({key.second, strict, std::move(evidence)});
    }
  }
  return std::nullopt;
}

void refineTagPredicate(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body, AbstractState &state,
                        const TagPredicate &predicate, bool value,
                        Evidence evidence);

// Refine a successfully observed scalar and any still-current origin. Bounds
// are independent facts at this program point; the failure continuation keeps
// the pre-instruction state and cannot observe these postconditions.
void applyIntegerBounds(const MirBody &body, AbstractState &state,
                        MirValueId value, IntegerFact fact,
                        std::optional<CheckedIntegerValue> lower,
                        std::optional<CheckedIntegerValue> upper,
                        const Evidence &evidence) {
  if (!intersect(fact, lower, upper, evidence)) {
    state.reachable = false;
    return;
  }
  // This edge's predicate is an independent threshold. An earlier contextual
  // singleton is not an invariant of repeated executions of the guard: keeping
  // it here would make an affine loop expand its threshold one step at a time.
  auto branchEnvelope =
      std::pair{minimumValue(fact.domain), maximumValue(fact.domain)};
  if (lower && compare(*lower, branchEnvelope.first) > 0) {
    branchEnvelope.first = *lower;
  }
  if (upper && compare(*upper, branchEnvelope.second) < 0) {
    branchEnvelope.second = *upper;
  }
  if (compare(branchEnvelope.first, branchEnvelope.second) <= 0) {
    fact.wideningEnvelope = branchEnvelope;
  }
  state.integers[value] = fact;
  const auto loadedOrigin = state.loadedOrigins.find(value);
  if (loadedOrigin != state.loadedOrigins.end()) {
    const MirPlaceId place = loadedOrigin->second;
    IntegerFact placeFact = integerForPlace(body, state, place).value_or(fact);
    if (!intersect(placeFact, lower, upper, evidence)) {
      state.reachable = false;
      return;
    }
    placeFact.wideningEnvelope = fact.wideningEnvelope;
    state.integerPlaces[place] = std::move(placeFact);
  }
  if (const auto origin = state.fieldOrigins.find(value);
      origin != state.fieldOrigins.end()) {
    auto &fields = state.objects[origin->second.root].integers;
    auto field = fields.find(origin->second.path);
    IntegerFact current = field == fields.end() ? fact : field->second;
    if (!intersect(current, lower, upper, evidence)) {
      state.reachable = false;
      return;
    }
    current.wideningEnvelope = fact.wideningEnvelope;
    publishFieldFact(body, state, origin->second, current);
  }
}

void refineCondition(const MirBody &body, MirBlockId block,
                     const MirOperand &condition, AbstractState &state,
                     bool branchTaken, Evidence conditionEvidence = {},
                     const MirProgram *program = nullptr,
                     MirBodyAddress address = {}) {
  if (!state.reachable || condition.kind != MirOperandKind::Value) {
    return;
  }
  // A boolean computed from a payload carrier's alternative (directly or
  // through the same inert staging and negation followed below) selects the
  // alternatives that produce the taken edge's value.
  const auto refineTag = [&](MirValueId value, bool taken) {
    const auto predicate = state.tagPredicates.find(value);
    if (predicate == state.tagPredicates.end())
      return;
    Evidence evidence = conditionEvidence;
    add(evidence, block);
    addValue(evidence, value);
    const TagPredicate selected = predicate->second;
    refineTagPredicate(program, address, body, state, selected, taken,
                       std::move(evidence));
  };
  refineTag(condition.value, branchTaken);
  if (!state.reachable)
    return;
  const MirInstruction *comparison = definingInstruction(body, condition.value);
  // A detector consumes an exactly staged boolean value. Follow only inert
  // value staging/boolean negation, with a hard bound; arbitrary source calls
  // and loaded booleans do not supply a hidden predicate contract.
  for (std::size_t depth = 0; comparison && depth < 32; ++depth) {
    if (comparison->operands.size() != 1 ||
        comparison->operands.front().kind != MirOperandKind::Value ||
        comparison->info.type != SemanticType::Bool)
      break;
    const bool staged = comparison->kind == MirInstructionKind::CallInput &&
                        comparison->callInputKind == HirCallInputKind::Value;
    const bool negated = comparison->kind == MirInstructionKind::Compute &&
                         comparison->operation == MirOperation::LogicalNot;
    const bool identity = comparison->kind == MirInstructionKind::Compute &&
                          comparison->operation == MirOperation::Identity;
    if (!staged && !negated && !identity)
      break;
    const auto effect = effects(*comparison);
    if (comparison->rawMemoryAccess ||
        comparison->unsafeOperation != UnsafeOperationKind::None ||
        effect.writesPlace || effect.writesUnknownMemory ||
        effect.invokesUserCode || effect.maySynchronize)
      return;
    addInstruction(conditionEvidence, comparison->id);
    addValue(conditionEvidence, *comparison->result);
    if (negated)
      branchTaken = !branchTaken;
    const MirValueId input = comparison->operands.front().value;
    if (!state.tagPredicates.contains(*comparison->result)) {
      refineTag(input, branchTaken);
      if (!state.reachable)
        return;
    }
    comparison = definingInstruction(body, input);
  }
  if (comparison == nullptr ||
      comparison->kind != MirInstructionKind::Compute ||
      comparison->operands.size() != 2) {
    return;
  }
  MirOperation operation = comparison->operation;
  if (operation != MirOperation::Less && operation != MirOperation::LessEqual &&
      operation != MirOperation::Greater &&
      operation != MirOperation::GreaterEqual &&
      operation != MirOperation::Equal && operation != MirOperation::NotEqual) {
    return;
  }
  recordOrder(body, state, block, *comparison, operation, branchTaken,
              conditionEvidence, condition.value);
  if (!state.reachable) {
    return;
  }
  const MirOperand *variable = &comparison->operands[0];
  const MirOperand *constant = &comparison->operands[1];
  std::optional<IntegerFact> variableFact =
      integerForOperand(body, state, *variable);
  std::optional<IntegerFact> constantFact =
      integerForOperand(body, state, *constant);
  if (!variableFact || !constantFact || !singleton(*constantFact)) {
    variable = &comparison->operands[1];
    constant = &comparison->operands[0];
    variableFact = integerForOperand(body, state, *variable);
    constantFact = integerForOperand(body, state, *constant);
    operation = invertedComparison(operation);
  }
  if (!variableFact || !constantFact || !singleton(*constantFact) ||
      variableFact->domain != constantFact->domain || variable->value == 0) {
    return;
  }
  if (singleton(*variableFact)) {
    const int order = compare(variableFact->lower, constantFact->lower);
    const bool taken = operation == MirOperation::Less           ? order < 0
                       : operation == MirOperation::LessEqual    ? order <= 0
                       : operation == MirOperation::Greater      ? order > 0
                       : operation == MirOperation::GreaterEqual ? order >= 0
                       : operation == MirOperation::Equal        ? order == 0
                                                                 : order != 0;
    if (taken != branchTaken) {
      state.reachable = false;
      return;
    }
  }

  std::optional<CheckedIntegerValue> lower;
  std::optional<CheckedIntegerValue> upper;
  const CheckedIntegerValue boundary = constantFact->lower;
  switch (operation) {
  case MirOperation::Less:
    if (branchTaken) {
      upper = adjust(boundary, -1, variableFact->domain);
    } else {
      lower = boundary;
    }
    break;
  case MirOperation::LessEqual:
    if (branchTaken) {
      upper = boundary;
    } else {
      lower = adjust(boundary, 1, variableFact->domain);
    }
    break;
  case MirOperation::Greater:
    if (branchTaken) {
      lower = adjust(boundary, 1, variableFact->domain);
    } else {
      upper = boundary;
    }
    break;
  case MirOperation::GreaterEqual:
    if (branchTaken) {
      lower = boundary;
    } else {
      upper = adjust(boundary, -1, variableFact->domain);
    }
    break;
  case MirOperation::Equal:
    if (branchTaken) {
      lower = boundary;
      upper = boundary;
    }
    break;
  case MirOperation::NotEqual:
    if (!branchTaken) {
      lower = boundary;
      upper = boundary;
    }
    break;
  default:
    return;
  }
  // An adjustment beyond the integer domain denotes an unreachable edge. It
  // is intentionally left unrefined here; no proof is emitted from that edge.
  if ((operation == MirOperation::Less && branchTaken && !upper) ||
      (operation == MirOperation::LessEqual && !branchTaken && !lower) ||
      (operation == MirOperation::Greater && branchTaken && !lower) ||
      (operation == MirOperation::GreaterEqual && !branchTaken && !upper)) {
    return;
  }
  Evidence evidence = merged(variableFact->evidence, constantFact->evidence);
  evidence = merged(std::move(evidence), conditionEvidence);
  add(evidence, block);
  addInstruction(evidence, comparison->id);
  addValue(evidence, condition.value);
  applyIntegerBounds(body, state, variable->value, *variableFact, lower, upper,
                     evidence);
}

void refineBranch(const MirBody &body, const MirBlock &block,
                  AbstractState &state, bool branchTaken,
                  const MirProgram *program = nullptr,
                  MirBodyAddress address = {}) {
  if (block.terminator.kind == MirTerminatorKind::Branch &&
      block.terminator.value)
    refineCondition(body, block.id, *block.terminator.value, state, branchTaken,
                    {}, program, address);
}

// For positive k, a + (b - a) / k lies between a and b, including signed
// truncation toward zero. The subtraction/division already completed before
// this addition; their own failure checks are not justified by this identity.
// Retain exact scalar identity rather than equating overlapping intervals.
[[nodiscard]] std::optional<IntegerFact>
interpolatedIntegerFact(const MirBody &body, const AbstractState &state,
                        const MirInstruction &instruction) {
  if (instruction.operation != MirOperation::Add ||
      instruction.operands.size() != 2)
    return std::nullopt;
  for (std::size_t side = 0; side < 2; ++side) {
    const auto &base = instruction.operands[side];
    const auto &quotient = instruction.operands[1 - side];
    if (base.kind != MirOperandKind::Value ||
        quotient.kind != MirOperandKind::Value || !base.value ||
        !quotient.value || base.type != instruction.info.type ||
        quotient.type != instruction.info.type)
      continue;
    Evidence evidence;
    const auto *division =
        definingInstruction(body, orderSource(body, quotient.value, &evidence));
    if (!division || division->kind != MirInstructionKind::Compute ||
        division->operation != MirOperation::Divide ||
        division->info.type != instruction.info.type ||
        division->operands.size() != 2)
      continue;
    const auto divisor = integerForOperand(body, state, division->operands[1]);
    if (!divisor || divisor->lower.negative || !divisor->lower.magnitude)
      continue;
    const auto &delta = division->operands[0];
    if (delta.kind != MirOperandKind::Value || !delta.value)
      continue;
    const auto *difference =
        definingInstruction(body, orderSource(body, delta.value, &evidence));
    if (!difference || difference->kind != MirInstructionKind::Compute ||
        difference->operation != MirOperation::Subtract ||
        difference->info.type != instruction.info.type ||
        difference->operands.size() != 2)
      continue;
    const auto &end = difference->operands[0];
    const auto &subtracted = difference->operands[1];
    if (subtracted.kind != MirOperandKind::Value || !subtracted.value ||
        subtracted.type != base.type || end.type != base.type ||
        !sameCurrentScalar(state, orderSource(body, base.value, &evidence),
                           orderSource(body, subtracted.value, &evidence),
                           evidence))
      continue;
    const auto first = integerForOperand(body, state, base);
    const auto last = integerForOperand(body, state, end);
    if (!first || !last || first->domain != last->domain ||
        first->domain != divisor->domain)
      continue;
    evidence = merged(std::move(evidence), first->evidence);
    evidence = merged(std::move(evidence), last->evidence);
    evidence = merged(std::move(evidence), divisor->evidence);
    addInstruction(evidence, division->id);
    addInstruction(evidence, difference->id);
    addValue(evidence, quotient.value);
    addValue(evidence, delta.value);
    // With a < b and k >= 2, integer division cannot reach b. A dominating
    // relation or disjoint endpoint intervals proves this stricter bound.
    bool strict = false;
    bool ordered = false;
    if (divisor->lower.magnitude >= 2) {
      strict = compare(first->upper, last->lower) < 0;
      if (!strict)
        if (const auto order = strictlyOrdered(body, state, base, end)) {
          strict = true;
          ordered = true;
          evidence = merged(std::move(evidence), *order);
        }
    }
    const auto bounds = [&](CheckedIntegerValue firstLow,
                            CheckedIntegerValue firstHigh,
                            CheckedIntegerValue lastLow,
                            CheckedIntegerValue lastHigh, bool narrow) {
      auto low = lesser(firstLow, lastLow);
      auto high = compare(firstHigh, lastHigh) > 0 ? firstHigh : lastHigh;
      if (narrow) {
        const auto previous = evaluatedValue(evaluateCheckedIntegerBinary(
            CheckedIntegerOperation::Subtract, lastHigh,
            CheckedIntegerValue{.magnitude = 1}, first->domain));
        if (previous) {
          low = firstLow;
          high = *previous;
        }
      }
      return std::pair{low, high};
    };
    const auto range =
        bounds(first->lower, first->upper, last->lower, last->upper, strict);
    if (compare(range.first, range.second) > 0)
      continue;
    IntegerFact result{.domain = first->domain,
                       .lower = range.first,
                       .upper = range.second,
                       .evidence = std::move(evidence)};
    if (first->wideningEnvelope && last->wideningEnvelope) {
      const auto envelope = bounds(
          first->wideningEnvelope->first, first->wideningEnvelope->second,
          last->wideningEnvelope->first, last->wideningEnvelope->second,
          strict && (ordered || compare(first->wideningEnvelope->second,
                                        last->wideningEnvelope->first) < 0));
      if (compare(envelope.first, envelope.second) <= 0)
        result.wideningEnvelope = envelope;
    }
    return result;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<IntegerFact>
computeIntegerFact(const MirBody &body, const AbstractState &state,
                   const MirInstruction &instruction) {
  if (!instruction.result ||
      !constantIntegerDomain(instruction.info.type).has_value()) {
    return std::nullopt;
  }
  Evidence evidence;
  addInstruction(evidence, instruction.id);
  addValue(evidence, *instruction.result);
  if (instruction.operation == MirOperation::Literal && instruction.literal) {
    return literalIntegerFact(*instruction.literal, instruction.info.type,
                              std::move(evidence));
  }
  if (instruction.operands.empty()) {
    return std::nullopt;
  }
  const std::optional<IntegerFact> left =
      integerForOperand(body, state, instruction.operands[0]);
  if (!left) {
    return std::nullopt;
  }
  std::optional<IntegerFact> result;
  switch (instruction.operation) {
  case MirOperation::Identity:
  case MirOperation::Positive:
    result = left;
    break;
  case MirOperation::Convert: {
    const CheckedIntegerDomain target =
        *constantIntegerDomain(instruction.info.type);
    result = convertedIntegerFact(*left, target);
    break;
  }
  case MirOperation::Negate:
    result = negatedFact(*left);
    break;
  case MirOperation::Add:
  case MirOperation::Subtract:
  case MirOperation::Multiply:
  case MirOperation::Divide:
  case MirOperation::Remainder:
  case MirOperation::BitwiseAnd: {
    if (instruction.operands.size() != 2) {
      break;
    }
    const std::optional<IntegerFact> right =
        integerForOperand(body, state, instruction.operands[1]);
    if (!right) {
      break;
    }
    CheckedIntegerOperation operation = CheckedIntegerOperation::BitwiseAnd;
    switch (instruction.operation) {
    case MirOperation::Add:
      operation = CheckedIntegerOperation::Add;
      break;
    case MirOperation::Subtract:
      operation = CheckedIntegerOperation::Subtract;
      break;
    case MirOperation::Multiply:
      operation = CheckedIntegerOperation::Multiply;
      break;
    case MirOperation::Divide:
      operation = CheckedIntegerOperation::Divide;
      break;
    case MirOperation::Remainder:
      operation = CheckedIntegerOperation::Remainder;
      break;
    case MirOperation::BitwiseAnd:
      break;
    default:
      break;
    }
    result = binaryFact(operation, *left, *right);
    if (auto interpolation =
            interpolatedIntegerFact(body, state, instruction)) {
      if (result) {
        if (!intersect(*interpolation, result->lower, result->upper,
                       result->evidence))
          break;
        if (!interpolation->wideningEnvelope)
          interpolation->wideningEnvelope = result->wideningEnvelope;
      }
      result = std::move(interpolation);
    }
    break;
  }
  default:
    break;
  }
  if (result) {
    result->evidence = merged(std::move(result->evidence), evidence);
  }
  return result;
}

[[nodiscard]] bool samePlacePrefix(const MirPlace &candidate,
                                   const MirPlace &projected) {
  if (candidate.root != projected.root ||
      candidate.hostedStartupOperation != projected.hostedStartupOperation ||
      candidate.binding != projected.binding ||
      candidate.symbol != projected.symbol ||
      candidate.capture != projected.capture ||
      candidate.temporary != projected.temporary ||
      candidate.value != projected.value || candidate.loan != projected.loan ||
      candidate.projections.size() + 1 != projected.projections.size()) {
    return false;
  }
  return std::equal(candidate.projections.begin(), candidate.projections.end(),
                    projected.projections.begin());
}

struct FixedArrayProjection {
  MirPlaceId arrayPlace = 0;
  MirPlaceId elementPlace = 0;
  std::uint64_t length = 0;
  MirPlaceProjection projection;
};

[[nodiscard]] IntegerFact joinedInteger(const IntegerFact &left,
                                        const IntegerFact &right, bool widen);

// The sibling array place one Index projection above `projected`, whatever
// its element type. A nonterminal dimension of a chained element access has
// an array element type, so it stays outside fixedArrayProjection()'s
// scalar-element shape while still owning a concrete bound.
[[nodiscard]] const MirPlace *fixedArrayParentPlace(const MirBody &body,
                                                    const MirPlace &projected) {
  const auto parent = std::find_if(
      body.places.begin(), body.places.end(), [&](const MirPlace &candidate) {
        return candidate.type.kind == SemanticType::Array &&
               candidate.type.arrayLength != 0 &&
               candidate.type.arguments.size() == 1 &&
               samePlacePrefix(candidate, projected);
      });
  return parent == body.places.end() ? nullptr : &*parent;
}

[[nodiscard]] FixedArrayProjection
fixedArrayProjection(const MirBody &body, MirPlaceId projectedId) {
  const MirPlace *projected = body.findPlace(projectedId);
  if (projected == nullptr || projected->projections.empty()) {
    return {};
  }
  const MirPlaceProjection &projection = projected->projections.back();
  if (projection.kind != MirProjectionKind::Index) {
    return {};
  }
  const auto parent = std::find_if(
      body.places.begin(), body.places.end(), [&](const MirPlace &candidate) {
        return candidate.type.kind == SemanticType::Array &&
               candidate.type.arrayLength != 0 &&
               candidate.type.arguments.size() == 1 &&
               constantIntegerDomain(candidate.type.arguments.front()) &&
               samePlacePrefix(candidate, *projected);
      });
  if (parent == body.places.end()) {
    return {};
  }
  return {.arrayPlace = parent->id,
          .elementPlace = projectedId,
          .length = parent->type.arrayLength,
          .projection = projection};
}

[[nodiscard]] bool samePlaceRoot(const MirPlace &left, const MirPlace &right) {
  return left.hostedStartupOperation == right.hostedStartupOperation &&
         left.root == right.root && left.binding == right.binding &&
         left.symbol == right.symbol && left.capture == right.capture &&
         left.temporary == right.temporary && left.value == right.value &&
         left.loan == right.loan;
}

[[nodiscard]] bool transparentRootProjection(MirProjectionKind kind) {
  return kind == MirProjectionKind::Dereference ||
         kind == MirProjectionKind::RawDereference;
}

[[nodiscard]] MirPlaceId
aggregateRoot(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
              MirPlaceId placeId) {
  placeId = aliases.canonicalPlace(placeId);
  const MirPlace *place = body.findPlace(placeId);
  if (place == nullptr) {
    return 0;
  }
  const MirPlace *best = nullptr;
  for (const MirPlace &candidate : body.places) {
    if (!samePlaceRoot(candidate, *place) ||
        candidate.projections.size() > place->projections.size() ||
        !std::equal(candidate.projections.begin(), candidate.projections.end(),
                    place->projections.begin())) {
      continue;
    }
    const SemanticType *type = &candidate.type;
    if (type->kind == SemanticType::Reference && type->arguments.size() == 1) {
      type = &type->arguments.front();
    }
    if (type->kind != SemanticType::Class) {
      continue;
    }
    if (best == nullptr ||
        candidate.projections.size() > best->projections.size()) {
      best = &candidate;
    }
  }
  return best == nullptr ? 0 : aliases.canonicalPlace(best->id);
}

[[nodiscard]] std::optional<FieldPath> fieldPath(const MirPlace &root,
                                                 const MirPlace &place,
                                                 bool includeRoot = false) {
  if (!samePlaceRoot(root, place) ||
      root.projections.size() > place.projections.size() ||
      !std::equal(root.projections.begin(), root.projections.end(),
                  place.projections.begin())) {
    return std::nullopt;
  }
  FieldPath result;
  for (auto iterator = place.projections.begin() + root.projections.size();
       iterator != place.projections.end(); ++iterator) {
    const MirPlaceProjection &projection = *iterator;
    if (transparentRootProjection(projection.kind)) {
      continue;
    }
    if (projection.kind != MirProjectionKind::Field || projection.field == 0) {
      return std::nullopt;
    }
    result.push_back(projection.field);
  }
  return result.empty() && !includeRoot
             ? std::nullopt
             : std::optional<FieldPath>{std::move(result)};
}

[[nodiscard]] std::optional<FieldPath> fieldPath(const MirBody &body,
                                                 MirPlaceId rootId,
                                                 MirPlaceId placeId,
                                                 bool includeRoot = false) {
  if (rootId == 0) {
    const MirPlace receiver{.root = MirPlaceRootKind::This};
    const MirPlace *place = body.findPlace(placeId);
    return place == nullptr ? std::nullopt
                            : fieldPath(receiver, *place, includeRoot);
  }
  const MirPlace *root = body.findPlace(rootId);
  const MirPlace *place = body.findPlace(placeId);
  return root == nullptr || place == nullptr
             ? std::nullopt
             : fieldPath(*root, *place, includeRoot);
}

struct IndexedAggregateAccess {
  MirPlaceId root = 0;
  FieldPath field;
};

void publishFieldFact(const MirBody &body, AbstractState &state,
                      const FieldOrigin &origin, const IntegerFact &fact) {
  // The same owned field may be represented relative to both an enclosing
  // object and a selected nested receiver. A branch refines its current value,
  // not just one of those representations. Keep existing subobject summaries
  // coherent so extracting the outer object cannot overwrite the refinement
  // with an older, wider inner summary. Only exact owned paths participate;
  // this is not alias propagation through stored references or raw pointers.
  for (auto &[root, object] : state.objects) {
    if (const auto prefix = fieldPath(body, origin.root, root, true);
        prefix && prefix->size() < origin.path.size() &&
        std::equal(prefix->begin(), prefix->end(), origin.path.begin())) {
      const FieldPath suffix(origin.path.begin() + prefix->size(),
                             origin.path.end());
      object.integers.insert_or_assign(suffix, fact);
    } else if (const auto prefix = fieldPath(body, root, origin.root, true)) {
      auto path = *prefix;
      path.insert(path.end(), origin.path.begin(), origin.path.end());
      object.integers.insert_or_assign(std::move(path), fact);
    }
  }
  state.objects[origin.root].integers.insert_or_assign(origin.path, fact);
  // Root zero itself is never added to proof evidence or the place table.
  for (const auto &place : body.places)
    if (const auto path = fieldPath(body, origin.root, place.id);
        path && *path == origin.path &&
        constantIntegerDomain(place.type) == fact.domain)
      state.integerPlaces[place.id] = fact;
}

// The root and owned path of a place, normalized as owned scalar fields are:
// the receiver (zero when only implicit) or a binding root, through at most
// the outer checked reference. Other roots denote themselves.
[[nodiscard]] std::optional<FieldOrigin>
ownedRootPath(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
              MirPlaceId id) {
  const auto *place = body.findPlace(id);
  if (!place)
    return std::nullopt;
  if (place->root != MirPlaceRootKind::This &&
      place->root != MirPlaceRootKind::Binding)
    return FieldOrigin{.root = aliases.canonicalPlace(id)};
  const auto root =
      aliases.canonicalPlace(place->root == MirPlaceRootKind::This
                                 ? thisRoot(body)
                                 : rootForBinding(body, place->binding));
  if (root == 0 && place->root != MirPlaceRootKind::This)
    return std::nullopt;
  const auto path = fieldPath(body, root, id, true);
  if (!path)
    return std::nullopt;
  return FieldOrigin{.root = root, .path = *path};
}

// The closed payload enum stored at an owned carrier path, if any.
[[nodiscard]] const MirPayloadEnum *carrierPayload(const MirProgram *program,
                                                   MirBodyAddress address,
                                                   const MirBody &body,
                                                   const FieldOrigin &carrier) {
  const auto *type =
      liveOwnedPathType(program, address, body, carrier.root, carrier.path);
  return program && type && type->kind == SemanticType::Enum
             ? program->findPayloadEnum(*type)
             : nullptr;
}

[[nodiscard]] const MirPayloadEnum *payloadAtPath(const MirProgram *program,
                                                  const SemanticType &type,
                                                  const FieldPath &path);

// The alternatives of the object an operand denotes: an immutable value's own,
// or its place's current carrier re-rooted at that place.
[[nodiscard]] std::optional<TagAlternatives>
operandAlternatives(const MirBody &body,
                    const MirPlaceAliasEscapeAnalysis &aliases,
                    const AbstractState &state, const MirOperand &operand) {
  if (operand.kind == MirOperandKind::Value) {
    const auto found = state.valueAlternatives.find(operand.value);
    if (found == state.valueAlternatives.end())
      return std::nullopt;
    return found->second;
  }
  if (operand.place == 0 || (operand.kind != MirOperandKind::Copy &&
                             operand.kind != MirOperandKind::Move))
    return std::nullopt;
  const auto origin = ownedRootPath(body, aliases, operand.place);
  if (!origin)
    return std::nullopt;
  const auto found = state.placeAlternatives.find(origin->root);
  if (found == state.placeAlternatives.end() ||
      found->second.path.size() < origin->path.size() ||
      !std::equal(origin->path.begin(), origin->path.end(),
                  found->second.path.begin()))
    return std::nullopt;
  TagAlternatives result = found->second;
  result.path.erase(result.path.begin(),
                    result.path.begin() +
                        static_cast<std::ptrdiff_t>(origin->path.size()));
  return result;
}

// Records that `destination` now holds an object with these alternatives. The
// caller has already retired whatever the write invalidated.
void storeAlternatives(const MirProgram *program, MirBodyAddress address,
                       const MirBody &body,
                       const MirPlaceAliasEscapeAnalysis &aliases,
                       AbstractState &state, MirPlaceId destination,
                       TagAlternatives alternatives) {
  const auto origin = ownedRootPath(body, aliases, destination);
  if (!origin)
    return;
  FieldOrigin carrier = *origin;
  carrier.path.insert(carrier.path.end(), alternatives.path.begin(),
                      alternatives.path.end());
  if (!carrierPayload(program, address, body, carrier) ||
      (state.placeAlternatives.size() >= maxTagCarriers &&
       !state.placeAlternatives.contains(carrier.root)))
    return;
  // A predicate over the carrier's previous contents no longer applies.
  std::erase_if(state.tagPredicates, [&](const auto &entry) {
    return entry.second.carrier.root == carrier.root;
  });
  alternatives.path = std::move(carrier.path);
  state.placeAlternatives.insert_or_assign(carrier.root,
                                           std::move(alternatives));
}

// The surviving alternatives' joint facts become current field facts. A fact
// survives only when every remaining alternative carries it.
void publishAlternatives(
    const MirBody &body, AbstractState &state,
    const std::map<std::size_t, std::map<FieldOrigin, IntegerFact>> &facts,
    const Evidence &evidence) {
  if (facts.empty())
    return;
  auto joined = facts.begin()->second;
  for (auto entry = std::next(facts.begin()); entry != facts.end(); ++entry)
    for (auto field = joined.begin(); field != joined.end();) {
      const auto other = entry->second.find(field->first);
      if (other == entry->second.end() ||
          other->second.domain != field->second.domain) {
        field = joined.erase(field);
        continue;
      }
      field->second = joinedInteger(field->second, other->second, false);
      ++field;
    }
  for (auto &[origin, fact] : joined) {
    fact.evidence = merged(fact.evidence, evidence);
    publishFieldFact(body, state, origin, fact);
  }
}

// Restricts a carrier to `selected` alternatives and publishes what they
// share. No surviving alternative makes the edge unreachable.
void selectAlternatives(const MirBody &body, AbstractState &state,
                        TagAlternatives &alternatives,
                        const std::set<std::size_t> &selected,
                        const Evidence &evidence) {
  std::erase_if(alternatives.facts, [&](const auto &entry) {
    return !selected.contains(entry.first);
  });
  if (alternatives.facts.empty()) {
    state.reachable = false;
    return;
  }
  const auto facts = alternatives.facts;
  publishAlternatives(body, state, facts, evidence);
}

// A branch on a boolean computed from a carrier's alternative excludes the
// alternatives whose result differs from the taken edge's value. An unknown
// carrier becomes known when the predicate decides every alternative.
void refineTagPredicate(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body, AbstractState &state,
                        const TagPredicate &predicate, bool value,
                        Evidence evidence) {
  evidence = merged(evidence, predicate.evidence);
  const auto carrier = state.placeAlternatives.find(predicate.carrier.root);
  if (carrier != state.placeAlternatives.end() &&
      carrier->second.path == predicate.carrier.path) {
    std::set<std::size_t> selected;
    for (const auto &[variant, facts] : carrier->second.facts) {
      (void)facts;
      const auto result = predicate.results.find(variant);
      if (result == predicate.results.end() || result->second == value)
        selected.insert(variant);
    }
    selectAlternatives(body, state, carrier->second, selected, evidence);
    return;
  }
  if (carrier != state.placeAlternatives.end())
    return;
  const auto *sum = carrierPayload(program, address, body, predicate.carrier);
  if (!sum || state.placeAlternatives.size() >= maxTagCarriers)
    return;
  TagAlternatives known{.path = predicate.carrier.path};
  for (const auto &variant : sum->variants) {
    const auto result = predicate.results.find(variant.variantIndex);
    if (result == predicate.results.end() || result->second == value)
      known.facts[variant.variantIndex];
  }
  if (known.facts.empty()) {
    state.reachable = false;
    return;
  }
  state.placeAlternatives.emplace(predicate.carrier.root, std::move(known));
}

// A payload-enum switch case selects one alternative of its subject; the
// default edge excludes every listed case. An unknown place subject becomes
// known on each edge. A moved subject's storage gains no new knowledge.
void refineSwitchEdge(const MirProgram *program, MirBodyAddress address,
                      const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      const MirBlock &block,
                      std::optional<std::size_t> caseIndex,
                      AbstractState &state) {
  const MirTerminator &terminator = block.terminator;
  if (!program || !terminator.value || !state.reachable ||
      terminator.value->type.kind != SemanticType::Enum)
    return;
  const auto *sum = program->findPayloadEnum(terminator.value->type);
  if (!sum)
    return;
  std::set<std::size_t> selected;
  if (caseIndex) {
    const auto &label = terminator.switchTargets[*caseIndex].value;
    if (!label || label->kind != SwitchCaseKind::Enumerator ||
        label->value.negative)
      return;
    selected.insert(static_cast<std::size_t>(label->value.magnitude));
  } else {
    for (const auto &variant : sum->variants)
      if (std::none_of(terminator.switchTargets.begin(),
                       terminator.switchTargets.end(), [&](const auto &target) {
                         return target.value &&
                                target.value->kind ==
                                    SwitchCaseKind::Enumerator &&
                                !target.value->value.negative &&
                                target.value->value.magnitude ==
                                    variant.variantIndex;
                       }))
        selected.insert(variant.variantIndex);
  }
  Evidence evidence;
  add(evidence, block.id);
  const MirOperand &subject = *terminator.value;
  if (subject.kind == MirOperandKind::Value) {
    addValue(evidence, subject.value);
    if (const auto found = state.valueAlternatives.find(subject.value);
        found != state.valueAlternatives.end() && found->second.path.empty())
      selectAlternatives(body, state, found->second, selected, evidence);
    return;
  }
  if (subject.place == 0)
    return;
  addPlace(evidence, subject.place);
  const auto carrier = ownedRootPath(body, aliases, subject.place);
  if (!carrier || carrierPayload(program, address, body, *carrier) != sum)
    return;
  const auto found = state.placeAlternatives.find(carrier->root);
  if (found != state.placeAlternatives.end()) {
    if (found->second.path == carrier->path)
      selectAlternatives(body, state, found->second, selected, evidence);
    return;
  }
  if (subject.kind == MirOperandKind::Move ||
      state.placeAlternatives.size() >= maxTagCarriers)
    return;
  TagAlternatives known{.path = carrier->path};
  for (const auto variant : selected)
    known.facts[variant];
  if (known.facts.empty()) {
    state.reachable = false;
    return;
  }
  state.placeAlternatives.emplace(carrier->root, std::move(known));
}

// Tag state carried by non-call instructions: payload construction, inert
// value staging, loads, boolean negation, and whole-object stores. Calls and
// constructions apply their callee summaries in applyClosedCall.
void transferTagState(const MirProgram *program, MirBodyAddress address,
                      const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      const MirInstruction &instruction, AbstractState &state) {
  if (!program || !state.reachable || instruction.tombstone ||
      instruction.kind == MirInstructionKind::Call ||
      instruction.kind == MirInstructionKind::Construct)
    return;
  const auto boundedValue = [&](MirValueId value,
                                TagAlternatives alternatives) {
    if (state.valueAlternatives.size() < maxTagCarriers ||
        state.valueAlternatives.contains(value))
      state.valueAlternatives.insert_or_assign(value, std::move(alternatives));
  };
  if (instruction.kind == MirInstructionKind::Compute &&
      instruction.operation == MirOperation::PayloadConstruct &&
      instruction.enumVariant &&
      instruction.info.type.kind == SemanticType::Enum &&
      program->findPayloadEnum(instruction.info.type)) {
    TagAlternatives constructed;
    constructed.facts[*instruction.enumVariant];
    if (instruction.result)
      boundedValue(*instruction.result, constructed);
    if (instruction.destination)
      storeAlternatives(program, address, body, aliases, state,
                        *instruction.destination, std::move(constructed));
    return;
  }
  if (instruction.operands.size() != 1)
    return;
  const MirOperand &source = instruction.operands.front();
  if (instruction.kind == MirInstructionKind::Compute &&
      instruction.operation == MirOperation::LogicalNot && instruction.result &&
      source.kind == MirOperandKind::Value) {
    if (const auto found = state.tagPredicates.find(source.value);
        found != state.tagPredicates.end()) {
      TagPredicate negated = found->second;
      for (auto &[variant, result] : negated.results) {
        (void)variant;
        result = !result;
      }
      addInstruction(negated.evidence, instruction.id);
      state.tagPredicates.insert_or_assign(*instruction.result,
                                           std::move(negated));
    }
    return;
  }
  const bool staging =
      (instruction.kind == MirInstructionKind::Compute &&
       instruction.operation == MirOperation::Identity) ||
      instruction.kind == MirInstructionKind::Load ||
      instruction.kind == MirInstructionKind::Move ||
      (instruction.kind == MirInstructionKind::CallInput &&
       (instruction.callInputKind == HirCallInputKind::Value ||
        instruction.callInputKind == HirCallInputKind::CopyValue ||
        instruction.callInputKind == HirCallInputKind::MoveValue));
  if (staging && instruction.result && source.type == instruction.info.type) {
    if (source.kind == MirOperandKind::Value)
      if (const auto found = state.tagPredicates.find(source.value);
          found != state.tagPredicates.end())
        state.tagPredicates.insert_or_assign(*instruction.result,
                                             found->second);
    if (auto alternatives = operandAlternatives(body, aliases, state, source))
      boundedValue(*instruction.result, std::move(*alternatives));
  }
  const bool store =
      (instruction.kind == MirInstructionKind::Initialize ||
       (instruction.kind == MirInstructionKind::Assign &&
        (instruction.operation == MirOperation::Assign ||
         instruction.operation == MirOperation::None)) ||
       (instruction.kind == MirInstructionKind::CallInput && staging)) &&
      instruction.destination && source.type == instruction.info.type;
  if (store)
    if (auto alternatives = operandAlternatives(body, aliases, state, source))
      storeAlternatives(program, address, body, aliases, state,
                        *instruction.destination, std::move(*alternatives));
}

[[nodiscard]] std::optional<IndexedAggregateAccess>
indexedAggregateAccess(const MirProgram *program, const MirBody &body,
                       const MirPlaceAliasEscapeAnalysis &aliases,
                       MirPlaceId placeId);

[[nodiscard]] IntegerFact rebased(IntegerFact fact, MirBlockId block = 0,
                                  MirInstructionId instruction = 0,
                                  MirValueId value = 0, MirPlaceId place = 0) {
  fact.evidence = {};
  add(fact.evidence, block);
  addInstruction(fact.evidence, instruction);
  addValue(fact.evidence, value);
  addPlace(fact.evidence, place);
  return fact;
}

void seedObjectFact(const MirBody &body,
                    const MirPlaceAliasEscapeAnalysis &aliases, MirPlaceId root,
                    const ObjectFact &object, AbstractState &state) {
  root = aliases.canonicalPlace(root);
  state.objects.insert_or_assign(root, object);
  for (const MirPlace &place : body.places) {
    const std::optional<FieldPath> path = fieldPath(body, root, place.id);
    if (!path) {
      continue;
    }
    const MirPlaceId destination = aliases.canonicalPlace(place.id);
    if (const auto integer = object.integers.find(*path);
        integer != object.integers.end()) {
      state.integerPlaces[destination] =
          rebased(integer->second, 0, 0, 0, destination);
    }
  }
  if (object.elements) {
    state.aggregateElements[root] = rebased(*object.elements, 0, 0, 0, root);
  } else {
    state.aggregateElements.erase(root);
  }
  if (!object.elementIntegers.empty()) {
    IntegerFieldFacts fields = object.elementIntegers;
    for (auto &[path, fact] : fields) {
      (void)path;
      fact = rebased(std::move(fact), 0, 0, 0, root);
    }
    state.aggregateElementIntegers.insert_or_assign(root, std::move(fields));
  } else {
    state.aggregateElementIntegers.erase(root);
  }
}

[[nodiscard]] std::optional<ObjectFact>
extractObjectFact(const MirBody &body,
                  const MirPlaceAliasEscapeAnalysis &aliases, MirPlaceId root,
                  const AbstractState &state) {
  root = aliases.canonicalPlace(root);
  ObjectFact result;
  if (const auto object = state.objects.find(root);
      object != state.objects.end()) {
    result = object->second;
  }
  // Whole-object summaries use paths relative to that object's exact place.
  // Project a retained ancestor's fields when an ordinary call selects a
  // class subobject for which MIR has no descendant scalar places yet.
  for (const auto &[parent, object] : state.objects) {
    if (parent == root)
      continue;
    const auto prefix = fieldPath(body, parent, root, true);
    if (!prefix)
      continue;
    for (const auto &[path, fact] : object.integers) {
      if (path.size() <= prefix->size() ||
          !std::equal(prefix->begin(), prefix->end(), path.begin()))
        continue;
      FieldPath suffix(path.begin() + prefix->size(), path.end());
      result.integers.insert_or_assign(std::move(suffix), fact);
    }
    for (const auto &[path, fact] : object.scalarPointees) {
      if (path.pointer.size() <= prefix->size() ||
          !std::equal(prefix->begin(), prefix->end(), path.pointer.begin()))
        continue;
      FieldPath suffix(path.pointer.begin() + prefix->size(),
                       path.pointer.end());
      result.scalarPointees.insert_or_assign(
          PointeeField{std::move(suffix), path.subobject}, fact);
    }
    for (const auto &[path, fact] : object.prefixes) {
      if (path.pointer.size() <= prefix->size() ||
          path.end.size() <= prefix->size() ||
          !std::equal(prefix->begin(), prefix->end(), path.pointer.begin()) ||
          !std::equal(prefix->begin(), prefix->end(), path.end.begin()))
        continue;
      result.prefixes.insert_or_assign(
          PrefixField{
              FieldPath(path.pointer.begin() + prefix->size(),
                        path.pointer.end()),
              FieldPath(path.end.begin() + prefix->size(), path.end.end()),
              path.subobject},
          fact);
    }
  }
  bool observedElements = false;
  std::optional<IntegerFact> derivedElements;
  bool observedElementIntegers = false;
  IntegerFieldFacts derivedElementIntegers;
  const auto mergeElementIntegers = [&](const IntegerFieldFacts &incoming) {
    if (!observedElementIntegers) {
      derivedElementIntegers = incoming;
      observedElementIntegers = true;
      return;
    }
    for (auto iterator = derivedElementIntegers.begin();
         iterator != derivedElementIntegers.end();) {
      const auto found = incoming.find(iterator->first);
      if (found == incoming.end()) {
        iterator = derivedElementIntegers.erase(iterator);
        continue;
      }
      iterator->second = joinedElementFact(iterator->second, found->second);
      ++iterator;
    }
  };
  for (const MirPlace &place : body.places) {
    const std::optional<FieldPath> path = fieldPath(body, root, place.id);
    if (!path) {
      continue;
    }
    const MirPlaceId source = aliases.canonicalPlace(place.id);
    if (const auto integer = state.integerPlaces.find(source);
        integer != state.integerPlaces.end()) {
      result.integers.insert_or_assign(*path, integer->second);
    }
    if (const auto nested = state.objects.find(source);
        source != root && nested != state.objects.end()) {
      for (const auto &[suffix, fact] : nested->second.integers) {
        FieldPath combined = *path;
        combined.insert(combined.end(), suffix.begin(), suffix.end());
        result.integers.insert_or_assign(std::move(combined), fact);
      }
      for (const auto &[suffix, fact] : nested->second.scalarPointees) {
        FieldPath combined = *path;
        combined.insert(combined.end(), suffix.pointer.begin(),
                        suffix.pointer.end());
        result.scalarPointees.insert_or_assign(
            PointeeField{std::move(combined), suffix.subobject}, fact);
      }
      for (const auto &[suffix, fact] : nested->second.prefixes) {
        auto pointer = *path;
        pointer.insert(pointer.end(), suffix.pointer.begin(),
                       suffix.pointer.end());
        auto end = *path;
        end.insert(end.end(), suffix.end.begin(), suffix.end.end());
        result.prefixes.insert_or_assign(
            PrefixField{std::move(pointer), std::move(end), suffix.subobject},
            fact);
      }
    }
  }
  for (const auto &[field, pointer] : state.fieldAddresses) {
    const auto prefix = root == field.root
                            ? std::optional<FieldPath>{FieldPath{}}
                            : fieldPath(body, root, field.root, true);
    if (!prefix)
      continue;
    auto path = *prefix;
    path.insert(path.end(), field.path.begin(), field.path.end());
    std::erase_if(result.scalarPointees, [&](const auto &entry) {
      return entry.first.pointer == path;
    });
    const auto base = addressKey(pointer);
    for (auto current = state.constructedScalars.lower_bound(base);
         current != state.constructedScalars.end(); ++current) {
      const auto &[cell, fact] = *current;
      auto compared = cell;
      compared.subobject = base.subobject;
      if (compared != base || cell.subobject.size() < base.subobject.size() ||
          !std::equal(base.subobject.begin(), base.subobject.end(),
                      cell.subobject.begin()))
        break;
      FieldPath suffix(cell.subobject.begin() + base.subobject.size(),
                       cell.subobject.end());
      if (result.scalarPointees.size() < 64)
        result.scalarPointees.insert_or_assign(
            PointeeField{path, std::move(suffix)}, fact.value);
    }
  }
  if (const auto aggregateElements = state.aggregateElements.find(root);
      aggregateElements != state.aggregateElements.end()) {
    observedElements = true;
    derivedElements =
        derivedElements ? std::optional<IntegerFact>{joinedElementFact(
                              *derivedElements, aggregateElements->second)}
                        : std::optional<IntegerFact>{aggregateElements->second};
  }
  if (const auto aggregateFields = state.aggregateElementIntegers.find(root);
      aggregateFields != state.aggregateElementIntegers.end()) {
    observedElements = true;
    mergeElementIntegers(aggregateFields->second);
  }
  if (observedElements) {
    result.elements = std::move(derivedElements);
    result.elementIntegers = std::move(derivedElementIntegers);
  }
  while (result.scalarPointees.size() > 64)
    result.scalarPointees.erase(std::prev(result.scalarPointees.end()));
  while (result.prefixes.size() > 64)
    result.prefixes.erase(std::prev(result.prefixes.end()));
  if (result.integers.empty() && result.scalarPointees.empty() &&
      result.prefixes.empty() && !result.elements &&
      result.elementIntegers.empty()) {
    return std::nullopt;
  }
  return result;
}

[[nodiscard]] MirPlaceId
objectOriginForOperand(const MirBody &body,
                       const MirPlaceAliasEscapeAnalysis &aliases,
                       const AbstractState &state, const MirOperand &operand) {
  if (operand.place != 0) {
    return aggregateRoot(body, aliases, operand.place);
  }
  const auto origin = state.aggregateOrigins.find(operand.value);
  return origin == state.aggregateOrigins.end() ? 0 : origin->second;
}

[[nodiscard]] std::optional<ObjectFact>
objectForOperand(const MirBody &body,
                 const MirPlaceAliasEscapeAnalysis &aliases,
                 const AbstractState &state, const MirOperand &operand) {
  if (const auto value = state.objectValues.find(operand.value);
      value != state.objectValues.end()) {
    return value->second;
  }
  if (const auto staged = state.stagedMetadata.find(operand.value);
      staged != state.stagedMetadata.end())
    return staged->second;
  const MirPlaceId origin =
      objectOriginForOperand(body, aliases, state, operand);
  return origin == 0 ? std::nullopt
                     : extractObjectFact(body, aliases, origin, state);
}

void applyObjectToOperand(const MirBody &body,
                          const MirPlaceAliasEscapeAnalysis &aliases,
                          const MirOperand &operand, const ObjectFact &object,
                          AbstractState &state) {
  const MirPlaceId origin =
      objectOriginForOperand(body, aliases, state, operand);
  if (origin != 0) {
    seedObjectFact(body, aliases, origin, object, state);
  } else if (operand.value != 0) {
    state.objectValues.insert_or_assign(operand.value, object);
  }
}

[[nodiscard]] std::optional<CheckedIntegerOperation>
compoundCheckedOperation(MirOperation operation) {
  switch (operation) {
  case MirOperation::AddAssign:
    return CheckedIntegerOperation::Add;
  case MirOperation::SubtractAssign:
    return CheckedIntegerOperation::Subtract;
  case MirOperation::MultiplyAssign:
    return CheckedIntegerOperation::Multiply;
  case MirOperation::DivideAssign:
    return CheckedIntegerOperation::Divide;
  case MirOperation::RemainderAssign:
    return CheckedIntegerOperation::Remainder;
  case MirOperation::BitwiseAndAssign:
    return CheckedIntegerOperation::BitwiseAnd;
  default:
    return std::nullopt;
  }
}

[[nodiscard]] std::optional<IntegerFact> compoundIntegerFact(
    const MirBody &body, const MirProgram *program, MirBodyAddress address,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state,
    const MirInstruction &instruction) {
  if (!instruction.destination || instruction.operands.size() != 1) {
    return std::nullopt;
  }
  const std::optional<CheckedIntegerOperation> operation =
      compoundCheckedOperation(instruction.operation);
  const std::optional<IntegerFact> right =
      integerForOperand(body, state, instruction.operands.front());
  if (!operation || !right) {
    return std::nullopt;
  }
  std::optional<IntegerFact> left;
  if (const auto pointer = borrowedAddressForPlace(program, body, state,
                                                   *instruction.destination)) {
    if (const auto *place = body.findPlace(*instruction.destination))
      left = integerAtAddress(body, state, *pointer, place->type, program,
                              address);
  } else if (const auto region = borrowedRegionForPlace(
                 program, body, state, *instruction.destination)) {
    if (const auto *place = body.findPlace(*instruction.destination))
      left = integerInRegion(body, state, *region, place->type);
  }
  if (const std::optional<IndexedAggregateAccess> indexed =
          indexedAggregateAccess(program, body, aliases,
                                 *instruction.destination)) {
    if (indexed->field.empty()) {
      if (const auto elements = state.aggregateElements.find(indexed->root);
          elements != state.aggregateElements.end()) {
        left = elements->second;
      }
    } else if (const auto fields =
                   state.aggregateElementIntegers.find(indexed->root);
               fields != state.aggregateElementIntegers.end()) {
      if (const auto fact = fields->second.find(indexed->field);
          fact != fields->second.end()) {
        left = fact->second;
      }
    }
  }
  if (!left) {
    const FixedArrayProjection projected =
        fixedArrayProjection(body, *instruction.destination);
    const auto elements =
        state.arrayElements.find(aliases.canonicalPlace(projected.arrayPlace));
    if (projected.arrayPlace != 0 && elements != state.arrayElements.end()) {
      left = elements->second;
    }
  }
  if (!left) {
    left = integerForPlace(body, state,
                           aliases.canonicalPlace(*instruction.destination));
  }
  return left ? binaryFact(*operation, *left, *right) : std::nullopt;
}

[[nodiscard]] bool
trackableArrayRoot(const MirPlaceAliasEscapeAnalysis &aliases,
                   MirPlaceId place) {
  const MirPlaceEscapeFact *escape = aliases.escape(place);
  return escape == nullptr || !escape->escapesBody();
}

[[nodiscard]] std::optional<IntegerFact>
arrayForOperand(const AbstractState &state,
                const MirPlaceAliasEscapeAnalysis &aliases,
                const MirOperand &operand) {
  if (operand.value != 0) {
    const auto value = state.arrayValues.find(operand.value);
    if (value != state.arrayValues.end()) {
      return value->second;
    }
  }
  if (operand.place != 0) {
    const auto elements =
        state.arrayElements.find(aliases.canonicalPlace(operand.place));
    if (elements != state.arrayElements.end()) {
      return elements->second;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<IntegerFact>
aggregateArrayFact(const MirBody &body, const AbstractState &state,
                   const MirInstruction &instruction) {
  if (!instruction.result || instruction.kind != MirInstructionKind::Compute ||
      instruction.operation != MirOperation::Aggregate ||
      instruction.info.type.kind != SemanticType::Array ||
      instruction.info.type.arrayLength == 0 ||
      instruction.info.type.arguments.size() != 1) {
    return std::nullopt;
  }
  const std::optional<CheckedIntegerDomain> domain =
      constantIntegerDomain(instruction.info.type.arguments.front());
  if (!domain) {
    return std::nullopt;
  }
  Evidence evidence;
  addInstruction(evidence, instruction.id);
  addValue(evidence, *instruction.result);
  IntegerFact elements{.domain = *domain,
                       .lower = {},
                       .upper = {},
                       .evidence = std::move(evidence)};
  bool initialized = false;
  for (const MirOperand &operand : instruction.operands) {
    const std::optional<IntegerFact> fact =
        integerForOperand(body, state, operand);
    if (!fact || fact->domain != *domain) {
      return std::nullopt;
    }
    elements = initialized ? joinedInteger(elements, *fact, false) : *fact;
    initialized = true;
  }
  if (!initialized ||
      instruction.operands.size() < instruction.info.type.arrayLength) {
    IntegerFact zero{.domain = *domain, .lower = {}, .upper = {}};
    elements = initialized ? joinedInteger(elements, zero, false) : zero;
  }
  addInstruction(elements.evidence, instruction.id);
  addValue(elements.evidence, *instruction.result);
  return elements;
}

void retireScalarPointeeSnapshots(AbstractState &state) {
  for (auto &[root, object] : state.objects) {
    (void)root;
    object.scalarPointees.clear();
    object.prefixes.clear();
  }
  for (auto &[value, object] : state.objectValues) {
    (void)value;
    object.scalarPointees.clear();
    object.prefixes.clear();
  }
}

// Unknown or global writes may reach any carrier or conditional field. An
// immutable value's alternatives survive without their memory facts.
void retireAllTagMemory(AbstractState &state) {
  state.placeAlternatives.clear();
  state.tagPredicates.clear();
  for (auto &[value, alternatives] : state.valueAlternatives) {
    (void)value;
    for (auto &[variant, facts] : alternatives.facts) {
      (void)variant;
      facts.clear();
    }
  }
}

// Retires the tag state a write to `destination` may change: a carrier whose
// payload path the write overlaps, a predicate over such a carrier, and each
// conditional fact about an overlapping field. `overlaps` is the caller's root
// relation. Direct writes to by-value frame storage cannot reach the implicit
// receiver; a write through a dereference may.
template <typename Overlaps>
void retireTagState(const MirBody &body, AbstractState &state,
                    const MirPlace &written, MirPlaceId destination, bool fresh,
                    const Overlaps &overlaps) {
  bool indirect = false;
  bool fieldSeen = false;
  bool ownedPath = true;
  for (const auto &projection : written.projections) {
    if (projection.kind == MirProjectionKind::Field) {
      fieldSeen = true;
      continue;
    }
    indirect |= projection.kind == MirProjectionKind::Dereference ||
                projection.kind == MirProjectionKind::RawDereference;
    if (fieldSeen || !transparentRootProjection(projection.kind))
      ownedPath = false;
  }
  const bool frameStorage =
      !indirect &&
      (written.root == MirPlaceRootKind::Binding ||
       written.root == MirPlaceRootKind::Temporary) &&
      std::none_of(
          body.places.begin(), body.places.end(), [&](const MirPlace &base) {
            return samePlaceRoot(base, written) && base.projections.empty() &&
                   base.type.kind == SemanticType::Reference;
          });
  const auto touches = [&](MirPlaceId root, const FieldPath &path) {
    if (root == 0 ? fresh || frameStorage : !overlaps(root))
      return false;
    if (!ownedPath)
      return true;
    const auto writtenPath = fieldPath(body, root, destination, true);
    if (!writtenPath)
      return true;
    const auto prefix = std::min(writtenPath->size(), path.size());
    return std::equal(writtenPath->begin(), writtenPath->begin() + prefix,
                      path.begin());
  };
  const auto retireFacts = [&](TagAlternatives &alternatives) {
    for (auto &[variant, facts] : alternatives.facts) {
      (void)variant;
      std::erase_if(facts, [&](const auto &entry) {
        return touches(entry.first.root, entry.first.path);
      });
    }
  };
  std::erase_if(state.placeAlternatives, [&](const auto &entry) {
    return touches(entry.first, entry.second.path);
  });
  for (auto &[root, alternatives] : state.placeAlternatives) {
    (void)root;
    retireFacts(alternatives);
  }
  for (auto &[value, alternatives] : state.valueAlternatives) {
    (void)value;
    retireFacts(alternatives);
  }
  std::erase_if(state.tagPredicates, [&](const auto &entry) {
    return touches(entry.second.carrier.root, entry.second.carrier.path);
  });
}

void invalidatePlaceRoot(const MirBody &body,
                         const MirPlaceAliasEscapeAnalysis &aliases,
                         AbstractState &state, MirPlaceId destination,
                         bool initializesFreshTemporary = false) {
  const MirPlace *written = body.findPlace(destination);
  const bool fresh = initializesFreshTemporary && written &&
                     written->root == MirPlaceRootKind::Temporary &&
                     written->projections.empty() &&
                     !written->initiallyAvailable &&
                     !written->traits.containsBorrowedState;
  // This bounded address relay does not infer reference/write disjointness.
  // A shell copy does not freeze memory reached through its pointers. Without
  // an exact pointee write/disjointness proof, any storage change retires all
  // transported snapshots; newly proved postconditions may be published later.
  if (!fresh) {
    retireScalarPointeeSnapshots(state);
    state.borrowedAddresses.clear();
    state.borrowedRegions.clear();
  }
  if (written == nullptr) {
    retireAllTagMemory(state);
    state.constructedScalars.clear();
    std::erase_if(state.integerPlaces, [&](const auto &fact) {
      return !immutableScalarBinding(body, fact.first);
    });
    state.arrayElements.clear();
    state.aggregateElements.clear();
    state.aggregateElementIntegers.clear();
    state.objects.clear();
    state.loadedOrigins.clear();
    state.fieldOrigins.clear();
    state.entryRelativeFields.clear();
    state.storedRelativeMetadata.clear();
    state.entryRelativeValues.clear();
    state.scalarAddressValues.clear();
    state.scalarAddressPlaces.clear();
    state.fieldAddresses.clear();
    state.aggregateOrigins.clear();
    state.objectValues.clear();
    return;
  }
  const auto overlaps = [&](MirPlaceId place) {
    // Verified argument/result publication initializes a new temporary. Its
    // local shell cannot overwrite another live object, even when the general
    // escape analysis conservatively reports MayAlias. This says nothing
    // about memory later accessed through pointers copied into that shell.
    if (fresh) {
      const auto *other = body.findPlace(place);
      return other && samePlaceRoot(*written, *other);
    }
    return aliases.relation(destination, place) != MirAliasRelation::NoAlias;
  };
  std::erase_if(state.storedRelativeMetadata,
                [&](const auto &entry) { return overlaps(entry.first.root); });
  const auto pointerFieldOverlaps = [&](const ScalarAddress &pointer) {
    // Different owned fields are disjoint storage, but walking through a
    // stored reference or raw pointer loses that guarantee. A checked root
    // reference may have its one leading dereference before the owned path.
    bool fieldSeen = false;
    const bool owned = std::all_of(
        written->projections.begin(), written->projections.end(),
        [&](const auto &projection) {
          if (projection.kind == MirProjectionKind::Field) {
            fieldSeen = true;
            return true;
          }
          return !fieldSeen &&
                 projection.kind == MirProjectionKind::Dereference &&
                 written->root == MirPlaceRootKind::Binding &&
                 body.findPlace(pointer.place) &&
                 body.findPlace(pointer.place)->type.kind ==
                     SemanticType::Reference;
        });
    if (const auto path = fieldPath(body, pointer.place, destination, true);
        owned && path) {
      const auto prefix = std::min(path->size(), pointer.field.size());
      return std::equal(path->begin(), path->begin() + prefix,
                        pointer.field.begin());
    }
    return overlaps(pointer.place);
  };
  std::erase_if(state.fieldAddresses, [&](const auto &entry) {
    return pointerFieldOverlaps(
        ScalarAddress{.kind = AddressOriginKind::EntryPointerField,
                      .place = entry.first.root,
                      .field = entry.first.path});
  });
  std::erase_if(state.constructedScalars, [&](const auto &entry) {
    if (entry.first.kind == AddressOriginKind::ExistingPlace)
      return overlaps(entry.first.place);
    if (fresh)
      return false;
    for (const auto &field : entry.second.disjointFields) {
      if (const auto path = fieldPath(body, field.root, destination);
          path && *path == field.path &&
          std::none_of(written->projections.begin(), written->projections.end(),
                       [](const auto &projection) {
                         return projection.kind ==
                                MirProjectionKind::RawDereference;
                       })) {
        // A stored reference adds a dereference after an owned field. It is
        // not the exact storage named by this relation.
        bool fieldSeen = false;
        bool indirect = false;
        for (const auto &projection : written->projections) {
          indirect |= fieldSeen && projection.kind != MirProjectionKind::Field;
          fieldSeen |= projection.kind == MirProjectionKind::Field;
        }
        if (!indirect)
          return false;
      }
    }
    // An incoming address cannot denote this invocation's independent
    // scalar/pointer variable. Reference/loan/aggregate writes still may
    // touch that address, and never use this exception.
    return written->root != MirPlaceRootKind::Binding || !written->binding ||
           !written->projections.empty() ||
           written->traits.containsBorrowedState ||
           (!constantIntegerDomain(written->type) &&
            written->type.kind != SemanticType::RawPointer);
  });
  std::erase_if(state.scalarAddressValues, [&](const auto &entry) {
    if (entry.second.kind == AddressOriginKind::EntryPointerField)
      return pointerFieldOverlaps(entry.second);
    return entry.second.kind != AddressOriginKind::EntryPointer &&
           overlaps(entry.second.place);
  });
  std::erase_if(state.scalarAddressPlaces, [&](const auto &entry) {
    const auto *binding = body.findPlace(entry.first);
    const bool independentPointer =
        entry.second.kind == AddressOriginKind::EntryPointer && binding &&
        binding->root == MirPlaceRootKind::Binding && binding->binding &&
        binding->projections.empty() &&
        binding->access == AccessMode::ReadOnly &&
        binding->type.kind == SemanticType::RawPointer &&
        !binding->traits.containsBorrowedState;
    const auto storedField =
        entry.second.kind == AddressOriginKind::EntryPointerField
            ? fieldPath(body, entry.second.place, entry.first)
            : std::nullopt;
    const bool disjointOwnedField = storedField &&
                                    *storedField == entry.second.field &&
                                    !pointerFieldOverlaps(entry.second);
    // A checked referent write cannot change an independent readonly pointer
    // variable. Exact replacement of that variable still retires its value.
    return (overlaps(entry.first) && !disjointOwnedField &&
            (!independentPointer ||
             aliases.relation(destination, entry.first) ==
                 MirAliasRelation::MustAlias)) ||
           (entry.second.kind == AddressOriginKind::EntryPointerField
                ? pointerFieldOverlaps(entry.second)
                : (entry.second.kind != AddressOriginKind::EntryPointer &&
                   overlaps(entry.second.place)));
  });
  // The relation belongs to an owned This path. Without such an exact path,
  // an aliasing write may change any receiver field. Do not turn different
  // place IDs into a disjointness claim.
  const auto receiverPath = fieldPath(body, 0, destination, true);
  const bool knownOwnedPath =
      receiverPath &&
      std::all_of(written->projections.begin(), written->projections.end(),
                  [](const auto &projection) {
                    return projection.kind == MirProjectionKind::Field;
                  }) &&
      (receiverPath->empty() ||
       std::any_of(state.entryRelativeFields.begin(),
                   state.entryRelativeFields.end(), [&](const auto &entry) {
                     return receiverPath->size() <= entry.first.size() &&
                            std::equal(receiverPath->begin(),
                                       receiverPath->end(),
                                       entry.first.begin());
                   }));
  const auto overlapsEntry = [&](const auto &entry) {
    // This relation concerns the receiver's scalar storage. A proved-disjoint
    // destination (including a newly bound local owner) cannot overwrite it.
    // This grants no disjointness to pointers contained in either object.
    const auto receiver = thisRoot(body);
    if (fresh || (receiver && aliases.relation(destination, receiver) ==
                                  MirAliasRelation::NoAlias))
      return false;
    if (!knownOwnedPath)
      return true;
    const auto prefix =
        std::min(receiverPath->size(), entry.second.field.size());
    return std::equal(receiverPath->begin(), receiverPath->begin() + prefix,
                      entry.second.field.begin());
  };
  std::erase_if(state.entryRelativeFields, overlapsEntry);
  std::erase_if(state.entryRelativeValues, overlapsEntry);
  std::erase_if(state.fieldOrigins, [&](const auto &entry) {
    const auto &origin = entry.second;
    if ((origin.root != 0 || fresh) && !overlaps(origin.root))
      return false;
    if (const auto path = fieldPath(body, origin.root, destination)) {
      const auto prefix = std::min(path->size(), origin.path.size());
      return std::equal(path->begin(), path->begin() + prefix,
                        origin.path.begin());
    }
    return true;
  });
  std::erase_if(state.integerPlaces, [&](const auto &entry) {
    if (fresh)
      return overlaps(entry.first);
    const auto relation = aliases.relation(destination, entry.first);
    return relation != MirAliasRelation::NoAlias &&
           (relation == MirAliasRelation::MustAlias ||
            !immutableScalarBinding(body, entry.first));
  });
  std::erase_if(state.arrayElements,
                [&](const auto &entry) { return overlaps(entry.first); });
  std::erase_if(state.aggregateElements,
                [&](const auto &entry) { return overlaps(entry.first); });
  std::erase_if(state.aggregateElementIntegers,
                [&](const auto &entry) { return overlaps(entry.first); });
  for (auto iterator = state.objects.begin();
       iterator != state.objects.end();) {
    if ((iterator->first != 0 || fresh) && !overlaps(iterator->first)) {
      ++iterator;
      continue;
    }
    // Materialized and implicit receiver roots describe the same owned
    // storage. A direct field store invalidates its subtree, not its siblings.
    // No stored/raw reference projection receives this disjointness rule.
    const auto path = fieldPath(body, iterator->first, destination);
    if (written->root != MirPlaceRootKind::This || !path ||
        !std::all_of(written->projections.begin(), written->projections.end(),
                     [](const auto &projection) {
                       return projection.kind == MirProjectionKind::Field;
                     })) {
      iterator = state.objects.erase(iterator);
      continue;
    }
    std::erase_if(iterator->second.integers, [&](const auto &field) {
      const auto prefix = std::min(path->size(), field.first.size());
      return std::equal(path->begin(), path->begin() + prefix,
                        field.first.begin());
    });
    iterator->second.elements.reset();
    iterator->second.elementIntegers.clear();
    ++iterator;
  }
  std::erase_if(state.aggregateOrigins,
                [&](const auto &entry) { return overlaps(entry.second); });
  std::erase_if(state.loadedOrigins,
                [&](const auto &entry) { return overlaps(entry.second); });
  retireTagState(body, state, *written, destination, fresh, overlaps);
  // Whole-root object invalidation is conservative for indirect aliases.
  // An independently retained typed field identity still denotes its current
  // scalar value after a disjoint owned-field write. Recover only that exact
  // correlation; overlapping writes already retired it above.
  for (const auto &[value, origin] : state.fieldOrigins)
    if (const auto fact = state.integers.find(value);
        fact != state.integers.end()) {
      auto [field, inserted] = state.objects[origin.root].integers.try_emplace(
          origin.path, fact->second);
      if (!inserted && field->second.domain == fact->second.domain &&
          !intersect(field->second, fact->second.lower, fact->second.upper,
                     fact->second.evidence)) {
        state.reachable = false;
        return;
      }
      for (const auto &place : body.places)
        if (const auto path = fieldPath(body, origin.root, place.id);
            path && *path == origin.path &&
            constantIntegerDomain(place.type) == field->second.domain)
          state.integerPlaces[aliases.canonicalPlace(place.id)] = field->second;
    }
}

[[nodiscard]] const MirLoan *referenceCarrierInitializationLoan(
    const MirBody &body, const MirInstruction &instruction,
    const MirProgram *program = nullptr, const AbstractState *state = nullptr) {
  if (instruction.kind != MirInstructionKind::Initialize ||
      !instruction.destination || instruction.operands.size() != 1) {
    return nullptr;
  }
  const MirPlace *destination = body.findPlace(*instruction.destination);
  const MirOperand &source = instruction.operands.front();
  if (destination == nullptr ||
      destination->root != MirPlaceRootKind::Binding ||
      destination->binding == 0 ||
      destination->type.kind != SemanticType::Reference ||
      source.kind != MirOperandKind::Loan || source.place == 0 ||
      source.loan == 0) {
    return nullptr;
  }
  const MirLoan *loan = body.findLoan(source.loan);
  const MirPlace *address = body.findPlace(source.place);
  bool exactDerivedAddress = false;
  if (program && state && address && loan) {
    const auto actual =
        borrowedAddressForPlace(program, body, *state, address->id);
    const auto retained = state->borrowedAddresses.find(loan->id);
    exactDerivedAddress =
        actual && retained != state->borrowedAddresses.end() &&
        addressKey(*actual) == addressKey(retained->second) &&
        addressPointeeType(body, retained->second) &&
        *addressPointeeType(body, retained->second) == address->type;
  }
  return loan != nullptr && address != nullptr && !loan->entry &&
                 loan->carriers.size() == 1 &&
                 loan->carriers.front() == destination->binding &&
                 ((address->root == MirPlaceRootKind::Loan &&
                   address->loan == loan->id) ||
                  loan->source == address->id || exactDerivedAddress)
             ? loan
             : nullptr;
}

[[nodiscard]] bool initializesReferenceCarrier(
    const MirBody &body, const MirInstruction &instruction,
    const MirProgram *program = nullptr, const AbstractState *state = nullptr) {
  const auto *loan =
      referenceCarrierInitializationLoan(body, instruction, program, state);
  return loan && !loan->escapes &&
         (loan->kind == MirLoanKind::Local ||
          loan->kind == MirLoanKind::CallResult);
}

// Creating a local carrier for a returned loan does not write its referent.
// This deliberately retains the escape and publishes no address/value fact.
[[nodiscard]] bool
initializesReturnedReferenceCarrier(const MirProgram &program,
                                    const MirBody &body,
                                    const MirInstruction &instruction) {
  const auto *loan = referenceCarrierInitializationLoan(body, instruction);
  const auto *destination = instruction.destination
                                ? body.findPlace(*instruction.destination)
                                : nullptr;
  const auto *source = instruction.operands.size() == 1
                           ? body.findPlace(instruction.operands.front().place)
                           : nullptr;
  if (!loan || loan->kind != MirLoanKind::Return || !loan->escapes ||
      !destination || destination->initiallyAvailable ||
      destination->foreignStorage || destination->capture ||
      !destination->projections.empty() ||
      destination->type.arguments.size() != 1 || !source ||
      destination->type.arguments.front() != source->type ||
      instruction.operation != MirOperation::None ||
      instruction.intrinsic != IntrinsicKind::None || instruction.receiver ||
      instruction.functionTarget || instruction.constructorTarget ||
      instruction.bodyTarget || instruction.lambdaTarget ||
      instruction.nativeCallbackAdapter || instruction.threadTaskAdapter ||
      instruction.callableBoundary || instruction.callableInvocation ||
      instruction.rawMemoryAccess ||
      instruction.unsafeOperation != UnsafeOperationKind::None)
    return false;
  const auto effect = effects(program, body, instruction);
  return !effect.readsUnknownMemory && !effect.writesUnknownMemory &&
         !effect.invokesUserCode && !effect.invokesRuntime &&
         !effect.allocates && !effect.maySynchronize && !effect.movesValue &&
         !effect.dropsValue;
}

struct FixedArrayIndex {
  MirPlaceId arrayPlace = 0;
  MirPlaceId elementPlace = 0;
  std::uint64_t length = 0;
  std::optional<IntegerFact> index;
  // A multidimensional element access folds every dimension into one place
  // and one bounds site, and the emitted text checks each dimension in turn.
  // The site is therefore dischargeable only when every earlier dimension is
  // also proven; an unresolved or unproven parent leaves this false.
  bool parentsProven = false;
};

[[nodiscard]] std::optional<IntegerFact>
fixedArrayDimensionIndex(const MirBody &body, const AbstractState &state,
                         MirPlaceId elementPlace,
                         const MirPlaceProjection &projection) {
  if (projection.constantIndex) {
    const std::optional<CheckedIntegerDomain> domain =
        constantIntegerDomain(SemanticType::UInt64);
    if (!domain) {
      return std::nullopt;
    }
    Evidence evidence;
    addPlace(evidence, elementPlace);
    return IntegerFact{.domain = *domain,
                       .lower = {.magnitude = *projection.constantIndex},
                       .upper = {.magnitude = *projection.constantIndex},
                       .evidence = std::move(evidence)};
  }
  if (projection.index == 0) {
    return std::nullopt;
  }
  return integerForValue(body, state, projection.index);
}

[[nodiscard]] bool fixedArrayDimensionWithin(const IntegerFact &index,
                                             std::uint64_t length) {
  return !normalizeCheckedInteger(index.lower).negative &&
         compare(index.upper, CheckedIntegerValue{.magnitude = length}) < 0;
}

// Walks the nonterminal Index dimensions above `element` and reports whether
// each one is provably in bounds of its own sibling array place.
[[nodiscard]] bool fixedArrayParentsProven(const MirBody &body,
                                           const AbstractState &state,
                                           MirPlaceId arrayPlace) {
  const MirPlace *parent = body.findPlace(arrayPlace);
  while (parent != nullptr && !parent->projections.empty() &&
         parent->projections.back().kind == MirProjectionKind::Index) {
    const MirPlace *grandparent = fixedArrayParentPlace(body, *parent);
    if (grandparent == nullptr) {
      return false;
    }
    const std::optional<IntegerFact> index = fixedArrayDimensionIndex(
        body, state, parent->id, parent->projections.back());
    if (!index ||
        !fixedArrayDimensionWithin(*index, grandparent->type.arrayLength)) {
      return false;
    }
    parent = grandparent;
  }
  return parent != nullptr;
}

[[nodiscard]] FixedArrayIndex
fixedArrayIndex(const MirBody &body, const AbstractState &state,
                const MirInstruction &instruction) {
  MirPlaceId projectedId = 0;
  if (instruction.kind == MirInstructionKind::Load && instruction.result &&
      instruction.operands.size() == 1) {
    projectedId = instruction.operands.front().place;
  } else if (instruction.kind == MirInstructionKind::Assign &&
             instruction.destination && instruction.operands.size() == 1) {
    projectedId = *instruction.destination;
  }
  if (projectedId == 0 || !isMirBlockParameterType(instruction.info.type) ||
      instruction.info.traits.drop != DropKind::Trivial ||
      instruction.info.traits.containsBorrowedState) {
    return {};
  }
  const FixedArrayProjection projected =
      fixedArrayProjection(body, projectedId);
  if (projected.arrayPlace == 0) {
    return {};
  }
  std::optional<IntegerFact> index =
      fixedArrayDimensionIndex(body, state, projectedId, projected.projection);
  return {.arrayPlace = projected.arrayPlace,
          .elementPlace = projectedId,
          .length = projected.length,
          .index = std::move(index),
          .parentsProven =
              fixedArrayParentsProven(body, state, projected.arrayPlace)};
}

[[nodiscard]] bool within(const IntegerFact &index,
                          const IntegerFact &capacity) {
  return !normalizeCheckedInteger(index.lower).negative &&
         !normalizeCheckedInteger(capacity.lower).negative &&
         compare(index.lower, CheckedIntegerValue{}) >= 0 &&
         compare(index.upper, capacity.lower) < 0;
}

[[nodiscard]] std::optional<MirBodyAddress>
closedCallTarget(const MirProgram &program, const MirInstruction &instruction) {
  if (instruction.dispatch != CallDispatch::Static ||
      instruction.nativeCallbackAdapter || instruction.threadTaskAdapter ||
      instruction.lambdaTarget) {
    return std::nullopt;
  }
  if (instruction.kind == MirInstructionKind::Call &&
      instruction.functionTarget) {
    const MirFunctionInstance *target =
        program.findFunctionInstance(*instruction.functionTarget);
    if (target == nullptr ||
        target->definitionKind != MirDefinitionKind::Source ||
        target->linkage != LanguageLinkage::Gti || target->virtualMethod ||
        target->pureVirtual || target->body.async) {
      // Draft RFC 0015: calling an async function only creates its task.
      // The body runs later from a scheduler resume, so the call neither
      // enters the body nor returns its result.
      return std::nullopt;
    }
    return MirBodyAddress{.kind = MirBodyKind::Function,
                          .owner = *instruction.functionTarget};
  }
  if (instruction.kind == MirInstructionKind::Construct &&
      instruction.constructorTarget) {
    const MirConstructorInstance *target =
        program.findConstructorInstance(*instruction.constructorTarget);
    if (target == nullptr ||
        target->definitionKind != MirDefinitionKind::Source) {
      return std::nullopt;
    }
    return MirBodyAddress{.kind = MirBodyKind::Constructor,
                          .owner = *instruction.constructorTarget};
  }
  return std::nullopt;
}

// Final-address construction that runs one exact source constructor of an
// ordinary record. Skip the address and any lifetime-only owner witness.
[[nodiscard]] std::optional<MirBodyAddress>
closedObjectConstructTarget(const MirProgram &program,
                            const MirInstruction &instruction) {
  const bool owned =
      instruction.intrinsic == IntrinsicKind::ObjectConstructOwned;
  const std::size_t offset = owned ? 2 : 1;
  if (instruction.tombstone || instruction.kind != MirInstructionKind::Call ||
      (!owned && instruction.intrinsic != IntrinsicKind::ObjectConstruct) ||
      !instruction.constructorTarget || instruction.elementCleanup ||
      instruction.receiver || instruction.result ||
      instruction.nativeCallbackAdapter || instruction.threadTaskAdapter ||
      instruction.rawMemoryAccess || !instruction.lifecycle.empty() ||
      instruction.unsafeOperation != UnsafeOperationKind::ObjectLifetime ||
      instruction.dispatch != CallDispatch::Static ||
      instruction.constructorKind != ConstructorKind::Ordinary ||
      instruction.operation != MirOperation::None ||
      instruction.synchronization.kind != SynchronizationOperationKind::None ||
      instruction.operands.size() < offset ||
      !mir_detail::objectConstruct(program, instruction))
    return std::nullopt;
  const auto &address = instruction.operands.front().type;
  const MirConstructorInstance *constructor =
      program.findConstructorInstance(*instruction.constructorTarget);
  const MirClassInstance *owner =
      constructor ? program.findClassInstance(constructor->owner) : nullptr;
  if (address.kind != SemanticType::RawPointer ||
      address.arguments.size() != 1 ||
      address.pointerAccess != AccessMode::Mutable || !constructor ||
      constructor->definitionKind != MirDefinitionKind::Source ||
      constructor->parameterTypes.size() + offset !=
          instruction.operands.size() ||
      !owner || owner->type != address.arguments.front() ||
      owner->kind == ClassKind::Union || owner->unionLayout ||
      owner->traits.containsBorrowedState || owner->polymorphic ||
      owner->abstract || !owner->bases.empty() ||
      !owner->structuralBases.empty() ||
      owner->compilerCapability != CompilerCapabilityTypeKind::None)
    return std::nullopt;
  return MirBodyAddress{.kind = MirBodyKind::Constructor,
                        .owner = *instruction.constructorTarget};
}

[[nodiscard]] bool owningCallOperand(const MirBody &body,
                                     const MirOperand &operand) {
  const MirInstruction *input = definingInstruction(body, operand.value);
  if (input == nullptr || input->kind != MirInstructionKind::CallInput) {
    return false;
  }
  const bool owningType = operand.type.kind == SemanticType::Class ||
                          operand.type.kind == SemanticType::UniqueOwner ||
                          operand.type.kind == SemanticType::SharedPointer;
  return owningType &&
         (input->callInputKind == HirCallInputKind::CopyValue ||
          input->callInputKind == HirCallInputKind::MoveValue ||
          input->callInputKind == HirCallInputKind::MoveBorrowedTemporary);
}

[[nodiscard]] ClosedCallContext
contextForCall(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
               const MirInstruction &instruction, const AbstractState &state) {
  ClosedCallContext result;
  result.reached = true;
  if (instruction.receiver) {
    result.receiver.observed = true;
    result.receiver.fact =
        objectForOperand(body, aliases, state, *instruction.receiver);
  }
  result.arguments.resize(instruction.operands.size());
  result.argumentObjects.resize(instruction.operands.size());
  for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
    result.arguments[index].observed = true;
    result.arguments[index].fact =
        integerForOperand(body, state, instruction.operands[index]);
    result.argumentObjects[index].observed = true;
    result.argumentObjects[index].fact =
        objectForOperand(body, aliases, state, instruction.operands[index]);
  }
  return result;
}

void invalidateObjectOperand(const MirBody &body,
                             const MirPlaceAliasEscapeAnalysis &aliases,
                             const MirOperand &operand, AbstractState &state) {
  const MirPlaceId origin =
      objectOriginForOperand(body, aliases, state, operand);
  if (origin != 0) {
    invalidatePlaceRoot(body, aliases, state, origin);
  } else if (operand.value != 0) {
    state.objectValues.erase(operand.value);
  }
}

[[nodiscard]] bool parameterAllowsMutation(const SemanticType &type);
// A checked floating write targets one live floating object. Live objects
// never partially overlap, so it changes no live integer object and no
// pointer/reference carrier. It publishes no integer value.
[[nodiscard]] bool floatingScalar(const SemanticType &type) {
  return type.kind == SemanticType::Float || type.kind == SemanticType::Double;
}
struct DisjointScalarFields {
  std::map<MirPlaceId, IntegerFieldFacts> objects;
  std::map<MirPlaceId, IntegerFact> places;
  ConstructedScalars pointees;
  EntryRelativeFields relative;
  std::map<FieldOrigin, EntryRelativeField> storedRelative;
};

// Only declaration-bound process adapters, and the constant byte provider
// that stands in for them, have this contract. Their ordering, allocation and
// failure effects are unchanged; this profile describes writes to
// already-live non-byte scalar objects, not arbitrary storage bytes.
[[nodiscard]] std::optional<unsigned>
processScalarWriteWidth(const MirProgram *program,
                        const MirInstruction &instruction) {
  if (program && instruction.kind == MirInstructionKind::Call &&
      (instruction.intrinsic == IntrinsicKind::ConstantAllocate ||
       instruction.intrinsic == IntrinsicKind::ConstantRelease) &&
      !instruction.receiver && !instruction.destination &&
      !instruction.rawMemoryAccess)
    return 0; // Like the native provider: fresh storage, or retired storage.
  if (!program || instruction.kind != MirInstructionKind::Call ||
      instruction.dispatch != CallDispatch::Static || instruction.receiver ||
      instruction.nativeCallbackAdapter || instruction.threadTaskAdapter ||
      instruction.lambdaTarget || !instruction.functionTarget ||
      instruction.intrinsic != IntrinsicKind::None)
    return std::nullopt;
  const auto *target =
      program->findFunctionInstance(*instruction.functionTarget);
  if (!target)
    return std::nullopt;
  switch (target->processMemoryOperation) {
  case ProcessMemoryRuntimeOperation::PosixAllocate:
    return 32; // Only its int32 status pointee is written.
  case ProcessMemoryRuntimeOperation::NativeSizeMax:
  case ProcessMemoryRuntimeOperation::AddressIsAligned:
  case ProcessMemoryRuntimeOperation::PosixPointerSize:
  case ProcessMemoryRuntimeOperation::PosixOutOfMemoryStatus:
  case ProcessMemoryRuntimeOperation::PosixInvalidArgumentStatus:
  case ProcessMemoryRuntimeOperation::PosixMalloc:
  case ProcessMemoryRuntimeOperation::AlignedAllocate:
  case ProcessMemoryRuntimeOperation::PosixRelease:
  case ProcessMemoryRuntimeOperation::AlignedRelease:
    // Release requires retired storage with no live object. This does not
    // retain any fact about pointees, initialized prefixes or raw addresses.
    return 0;
  case ProcessMemoryRuntimeOperation::None:
  case ProcessMemoryRuntimeOperation::Count:
    return std::nullopt;
  }
  return std::nullopt;
}

[[nodiscard]] DisjointScalarFields
preserveDifferentWidthFields(const MirProgram *program, MirBodyAddress address,
                             const MirBody &body, const AbstractState &state,
                             std::optional<unsigned> writtenWidth) {
  DisjointScalarFields saved;
  for (const auto &[root, object] : state.objects)
    for (const auto &[path, fact] : object.integers)
      if (fact.domain.width != writtenWidth && fact.domain.width > 8 &&
          liveScalarPath(program, address, body, root, path))
        saved.objects[root].emplace(path, fact);
  for (const auto &[place, fact] : state.integerPlaces)
    if (fact.domain.width != writtenWidth && fact.domain.width > 8 &&
        liveScalarPath(program, address, body, place, {}))
      saved.places.emplace(place, fact);
  for (const auto &[path, fact] : state.entryRelativeFields)
    if (fact.domain.width > 8 && fact.domain.width != writtenWidth &&
        liveScalarPath(program, address, body, 0, path))
      saved.relative.emplace(path, fact);
  for (const auto &[field, fact] : state.storedRelativeMetadata)
    if (fact.domain.width > 8 && fact.domain.width != writtenWidth &&
        liveScalarPath(program, address, body, field.root, field.path))
      saved.storedRelative.emplace(field, fact);
  for (const auto &[pointer, fact] : state.constructedScalars)
    if (fact.value.domain.width > 8 && fact.value.domain.width != writtenWidth)
      saved.pointees.emplace(pointer, fact);
  return saved;
}

// A plain typed write either targets the same complete live scalar or is
// disjoint from it. A known equal singleton therefore survives either alias
// outcome. This carries no pointer, prefix, or entry-relative identity.
[[nodiscard]] DisjointScalarFields
preserveSameValueFields(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body, const AbstractState &state,
                        const IntegerFact &written, MirBlockId block,
                        MirInstructionId instruction) {
  DisjointScalarFields saved;
  if (written.domain.width <= 8 || !singleton(written))
    return saved;
  const auto same = [&](const IntegerFact &fact) {
    return fact.domain == written.domain && singleton(fact) &&
           compare(fact.lower, written.lower) == 0;
  };
  const auto retained = [&](IntegerFact fact) {
    fact.evidence = merged(fact.evidence, written.evidence);
    add(fact.evidence, block);
    addInstruction(fact.evidence, instruction);
    return fact;
  };
  for (const auto &[root, object] : state.objects)
    for (const auto &[path, fact] : object.integers)
      if (same(fact) && liveScalarPath(program, address, body, root, path))
        saved.objects[root].emplace(path, retained(fact));
  for (const auto &[place, fact] : state.integerPlaces)
    if (same(fact) && liveScalarPath(program, address, body, place, {}))
      saved.places.emplace(place, retained(fact));
  return saved;
}

void restoreDifferentWidthFields(AbstractState &state,
                                 const DisjointScalarFields &saved) {
  for (const auto &[root, fields] : saved.objects)
    for (const auto &[path, fact] : fields)
      state.objects[root].integers.insert_or_assign(path, fact);
  for (const auto &[place, fact] : saved.places)
    state.integerPlaces.insert_or_assign(place, fact);
  for (const auto &[pointer, fact] : saved.pointees)
    publishConstructedScalar(state, pointer, fact);
  for (const auto &[path, fact] : saved.relative)
    state.entryRelativeFields.insert_or_assign(path, fact);
  for (const auto &[field, fact] : saved.storedRelative)
    state.storedRelativeMetadata.insert_or_assign(field, fact);
}

[[nodiscard]] bool relativeReceiverRoot(const MirBody &body, MirPlaceId root) {
  const auto *place = root ? body.findPlace(root) : nullptr;
  return !root || (place && place->root == MirPlaceRootKind::This &&
                   place->projections.empty());
}
[[nodiscard]] std::optional<EntryRelativeField>
relativeMetadataAt(const MirBody &body, const AbstractState &state,
                   const FieldOrigin &field) {
  if (relativeReceiverRoot(body, field.root)) {
    const auto found = state.entryRelativeFields.find(field.path);
    return found == state.entryRelativeFields.end()
               ? std::nullopt
               : std::optional{found->second};
  }
  const auto found = state.storedRelativeMetadata.find(field);
  return found == state.storedRelativeMetadata.end()
             ? std::nullopt
             : std::optional{found->second};
}
void publishRelativeMetadata(const MirProgram &program, MirBodyAddress address,
                             const MirBody &body, AbstractState &state,
                             const FieldOrigin &field,
                             EntryRelativeField fact) {
  const auto *type =
      liveOwnedPathType(&program, address, body, field.root, field.path);
  if (!type || constantIntegerDomain(*type) != fact.domain ||
      fact.domain.width <= 8)
    return;
  if (relativeReceiverRoot(body, field.root))
    state.entryRelativeFields.insert_or_assign(field.path, std::move(fact));
  else if (state.storedRelativeMetadata.size() < 128 ||
           state.storedRelativeMetadata.contains(field))
    state.storedRelativeMetadata.insert_or_assign(field, std::move(fact));
}
[[nodiscard]] std::optional<FieldOrigin> metadataCarrierForPlace(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, MirPlaceId source) {
  const auto *place = body.findPlace(source);
  if (!place || place->type.kind != SemanticType::Class)
    return std::nullopt;
  const bool receiver = place->root == MirPlaceRootKind::This;
  const auto root = receiver ? aliases.canonicalPlace(thisRoot(body))
                             : aggregateRoot(body, aliases, source);
  if (!receiver && !root)
    return std::nullopt;
  const auto path = fieldPath(body, root, source, true);
  if (!path || !liveOwnedPathType(&program, address, body, root, *path))
    return std::nullopt;
  return FieldOrigin{root, *path};
}

[[nodiscard]] EntryRelativeFields relativeMetadataForOperand(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state,
    const MirOperand &operand) {
  if (operand.kind == MirOperandKind::Value) {
    const auto found = state.stagedRelativeMetadata.find(operand.value);
    return found == state.stagedRelativeMetadata.end() ? EntryRelativeFields{}
                                                       : found->second;
  }
  const auto origin =
      metadataCarrierForPlace(program, address, body, aliases, operand.place);
  EntryRelativeFields result;
  if (!origin)
    return result;
  const auto take = [&](const FieldPath &path, const EntryRelativeField &fact) {
    if (origin->path.size() > path.size() ||
        !std::equal(origin->path.begin(), origin->path.end(), path.begin()))
      return;
    result.emplace(FieldPath(path.begin() + origin->path.size(), path.end()),
                   fact);
  };
  if (relativeReceiverRoot(body, origin->root))
    for (const auto &[path, fact] : state.entryRelativeFields)
      take(path, fact);
  else
    for (const auto &[field, fact] : state.storedRelativeMetadata)
      if (field.root == origin->root)
        take(field.path, fact);
  return result;
}

void killUnknownMemory(const MirBody &body, AbstractState &state);

// The storage transaction still invalidates every raw/prefix/address fact.
// Only typed live scalar values survive; status writes also discard int32.
// Preserve the prior barrier so a later sealed operation cannot erase an
// earlier unknown write from a closed body's effect history.
void preserveProcessStorageScalars(const MirProgram *program,
                                   MirBodyAddress address, const MirBody &body,
                                   AbstractState &state,
                                   LiveMemoryBarrier barrier) {
  if (barrier == LiveMemoryBarrier::FreshStorage) {
    // An independently closed all-path profile touches only storage acquired
    // during that call. No fact is restored after an opaque invalidation.
    state.hasOpaqueEffects = true;
    state.liveMemoryBarrier = std::max(state.liveMemoryBarrier, barrier);
    return;
  }
  auto saved = preserveDifferentWidthFields(
      program, address, body, state,
      barrier == LiveMemoryBarrier::ProcessStorageWithStatus32
          ? std::optional<unsigned>{32}
          : std::nullopt);
  saved.pointees.clear();
  const auto prior = state.liveMemoryBarrier;
  killUnknownMemory(body, state);
  restoreDifferentWidthFields(state, saved);
  state.hasOpaqueEffects = true;
  state.liveMemoryBarrier = std::max(prior, barrier);
}

// An opaque effect reaches only storage whose identity reached it. A local
// binding that no earlier instruction may have captured, and that this
// instruction does not take as an input, keeps its own non-byte integer
// fields and scalars. Facts about storage it points to, its prefixes and its
// address identities are not retained.
[[nodiscard]] DisjointScalarFields preserveUncapturedLocals(
    const MirProgram *program, MirBodyAddress address, const MirBody &body,
    const MirLocalCaptureAnalysis *captures, const MirInstruction &instruction,
    const AbstractState &state) {
  DisjointScalarFields saved;
  if (program == nullptr || captures == nullptr || !captures->valid)
    return saved;
  const auto uncaptured = [&](const MirPlace &place) {
    if (place.root != MirPlaceRootKind::Binding || place.binding == 0)
      return false;
    const MirPlace *root = body.findPlace(rootForBinding(body, place.binding));
    return root != nullptr && root->type.kind != SemanticType::Reference &&
           !captures->mayBeCapturedBefore(place.binding, instruction.id) &&
           !captures->involves(place.binding, instruction.id);
  };
  for (const auto &[root, object] : state.objects) {
    const MirPlace *place = body.findPlace(root);
    if (place == nullptr || !place->projections.empty() || !uncaptured(*place))
      continue;
    for (const auto &[path, fact] : object.integers)
      if (fact.domain.width > 8 &&
          liveScalarPath(program, address, body, root, path))
        saved.objects[root].emplace(path, fact);
  }
  for (const auto &[id, fact] : state.integerPlaces)
    if (const MirPlace *place = body.findPlace(id);
        place != nullptr && uncaptured(*place) && fact.domain.width > 8 &&
        liveScalarPath(program, address, body, id, {}))
      saved.places.emplace(id, fact);
  return saved;
}
[[nodiscard]] std::optional<std::vector<MirPlaceId>>
operandProtectedPlaces(const MirBody &body, const MirOperand &operand);
[[nodiscard]] bool
operandMayAliasPlace(const MirBody &body,
                     const MirPlaceAliasEscapeAnalysis &aliases,
                     const MirOperand &operand, MirPlaceId tracked);
void killGlobalAliases(const MirBody &body, AbstractState &state);
void preserveLiveScalarFactsForConstruction(const MirProgram *program,
                                            MirBodyAddress address,
                                            const MirBody &body,
                                            AbstractState &state);
[[nodiscard]] std::vector<FieldOrigin> liveScalarFields(
    const MirProgram *program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state);
[[nodiscard]] std::optional<FieldOrigin> receiverFieldOrigin(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state,
    const MirInstruction &instruction, const FieldPath &path);
[[nodiscard]] std::optional<FieldOrigin>
normalizedFieldOrigin(const MirProgram &program, MirBodyAddress address,
                      const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      MirPlaceId receiver, const FieldPath &path);
[[nodiscard]] std::optional<FieldOrigin>
ownedPointerFieldOrigin(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body,
                        const MirPlaceAliasEscapeAnalysis &aliases,
                        MirPlaceId place, const FieldPath &suffix = {});

[[nodiscard]] bool
mayAliasRepresentedGlobal(const MirBody &body,
                          const MirPlaceAliasEscapeAnalysis &aliases,
                          MirPlaceId id) {
  const auto *place = body.findPlace(id);
  if (!place)
    return false;
  if (place->root == MirPlaceRootKind::Symbol)
    return true;
  // A carrier or loan-rooted place may protect a global even though the
  // write itself has no Symbol root. Only represented possible aliases
  // participate; an independent ordinary local is not a global write.
  return std::any_of(
      body.places.begin(), body.places.end(), [&](const auto &global) {
        return global.root == MirPlaceRootKind::Symbol &&
               aliases.relation(id, global.id) != MirAliasRelation::NoAlias;
      });
}

// An owning prepared value is distinct from every surviving caller object.
// Restrict this to closed scalar records with no address-bearing inventory or
// active cleanup; a nominally generated move alone also permits pointers.
[[nodiscard]] bool
independentPreparedReceiver(const MirProgram &program, const MirBody &body,
                            const MirOperand &operand,
                            bool receiverLocalWritesOnly = false) {
  if (operand.kind != MirOperandKind::Value || !operand.value)
    return false;
  const auto *input = definingInstruction(body, operand.value);
  if (!input || input->kind != MirInstructionKind::CallInput ||
      input->info.category != ValueCategory::Value ||
      input->info.type != operand.type ||
      !isMirStructuralValueTransfer(program, *input))
    return false;
  if (receiverLocalWritesOnly)
    return true; // The exact callee cannot follow an address-bearing field.
  std::set<HirClassInstanceId> visiting;
  std::size_t budget = 64;
  const auto scalarInventory = [&](const auto &self,
                                   const SemanticType &type) -> bool {
    if (!budget)
      return false;
    --budget;
    if (isMirScalarValueType(&program, type))
      return type.kind != SemanticType::RawPointer &&
             type.kind != SemanticType::NullPtr;
    if (type.kind != SemanticType::Class)
      return false;
    const MirClassInstance *record =
        findClass(program, type, MirClassTypeMatch::Unique);
    if (!record || record->destructor || record->cOpaqueHandle ||
        record->destructorStatus != SpecialMemberStatus::Generated ||
        record->compilerCapability != CompilerCapabilityTypeKind::None ||
        record->traits.containsBorrowedState || record->unionLayout ||
        record->polymorphic || record->abstract || !record->bases.empty() ||
        !record->structuralBases.empty() || !visiting.insert(record->id).second)
      return false;
    const bool accepted = std::all_of(
        record->declaredFields.begin(), record->declaredFields.end(),
        [&](const auto &field) { return self(self, field.type); });
    visiting.erase(record->id);
    return accepted;
  };
  return scalarInventory(scalarInventory, operand.type);
}

void invalidateClosedCallInputs(
    const MirProgram &program, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases,
    const MirInstruction &instruction, MirBodyAddress address,
    MirBodyAddress target, bool opaqueEffects,
    LiveMemoryBarrier liveMemoryBarrier, bool pointerRelayOnly,
    bool frameLocalWritesOnly, bool receiverLocalWritesOnly,
    const MirLocalCaptureAnalysis *captures, AbstractState &state) {
  const auto killUnknownMemory = [&](const MirBody &body,
                                     AbstractState &state) {
    const auto uncaptured = preserveUncapturedLocals(
        &program, address, body, captures, instruction, state);
    lang::killUnknownMemory(body, state);
    restoreDifferentWidthFields(state, uncaptured);
  };
  const auto summary = exactMirInvocationSummary(program, body, instruction);
  const bool structuralConstructionOnly =
      opaqueEffects &&
      liveMemoryBarrier == LiveMemoryBarrier::VacantStructuralConstruction;
  const bool processStorageOnly =
      opaqueEffects && processStorageBarrier(liveMemoryBarrier);
  if (!summary || (opaqueEffects &&
                   ((summary->traits.maySynchronize && !processStorageOnly) ||
                    (summary->traits.writesUnknownMemory &&
                     !structuralConstructionOnly && !processStorageOnly)))) {
    killUnknownMemory(body, state);
    return;
  }
  if (structuralConstructionOnly)
    preserveLiveScalarFactsForConstruction(&program, address, body, state);
  else if (processStorageOnly)
    preserveProcessStorageScalars(&program, address, body, state,
                                  liveMemoryBarrier);
  const auto *function = target.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(target.owner)
                             : nullptr;
  const auto *constructor = target.kind == MirBodyKind::Constructor
                                ? program.findConstructorInstance(target.owner)
                                : nullptr;
  const auto *parameters = function      ? &function->parameterTypes
                           : constructor ? &constructor->parameterTypes
                                         : nullptr;
  if (parameters == nullptr ||
      parameters->size() != instruction.operands.size()) {
    killUnknownMemory(body, state);
    return;
  }
  // An exact source address relay with no writes may return a checked borrow.
  // Returning the address is an escape, not a mutation of its lifetime witness
  // or pointee. Unknown retention/effects never enter this profile.
  if (pointerRelayOnly && !summary->traits.writesPlace &&
      !summary->traits.writesUnknownMemory)
    return;

  // Scalar/object return summaries do not describe every post-call referent.
  // Invalidate the exact staged inputs first; independently proven object
  // summaries may subsequently republish their supported field facts. A shell
  // reference also protects the external owners in its stored dependency.
  const auto invalidate = [&](const MirOperand &operand) {
    const auto sources = operandProtectedPlaces(body, operand);
    if (!sources) {
      // An unknown staged identity may name any local; preserve nothing.
      lang::killUnknownMemory(body, state);
      return;
    }
    // MayAlias is not transitive: invalidate from actual sources, never from
    // all places which might alias a source and then expand aliasing again.
    for (const auto source : *sources) {
      if (mayAliasRepresentedGlobal(body, aliases, source)) {
        state.mayWriteGlobals = true;
        killGlobalAliases(body, state);
      }
      invalidatePlaceRoot(body, aliases, state, source);
    }
  };
  if (summary->traits.writesPlace)
    for (const auto &place : body.places)
      if (place.root == MirPlaceRootKind::Symbol)
        invalidatePlaceRoot(body, aliases, state, place.id);
  if (function && instruction.receiver &&
      receiverAllowsMutation(function->receiverMutability) &&
      (summary->traits.writesPlace || summary->receiverEscapes ||
       function->receiverMutability == ReceiverMutability::Consuming)) {
    if (function->receiverMutability == ReceiverMutability::Consuming &&
        !opaqueEffects &&
        (!summary->receiverEscapes || receiverLocalWritesOnly) &&
        independentPreparedReceiver(program, body, *instruction.receiver,
                                    receiverLocalWritesOnly)) {
      // Only the consumed prepared value dies. No borrowed/caller place has
      // been proved independent, and all ordinary arguments are still visited.
      const auto value = instruction.receiver->value;
      state.objectValues.erase(value);
      state.stagedMetadata.erase(value);
      state.stagedRelativeMetadata.erase(value);
      state.valueAlternatives.erase(value);
      state.fieldOrigins.erase(value);
      state.aggregateOrigins.erase(value);
      state.scalarAddressValues.erase(value);
      state.entryRelativeValues.erase(value);
    } else {
      invalidate(*instruction.receiver);
    }
  }
  for (std::size_t index = 0; index < parameters->size(); ++index) {
    // Returning/forwarding a raw address does not overwrite another already
    // live object. Only the fully interpreted vacant structural profile may use
    // that contract; actual raw writes, destruction, or an unknown call mark
    // the successful path Unknown instead. Checked references and ordinary
    // receiver/global writes still invalidate their exact protected inputs.
    if ((structuralConstructionOnly || processStorageOnly) &&
        (*parameters)[index].kind == SemanticType::RawPointer)
      continue;
    // A closed frame/vacant-construction write profile can also copy an
    // address into a fresh return carrier. Escaping the address is not an
    // immediate pointee write; capture/alias analysis still sees the escape
    // and later opaque operations still invalidate reachable storage.
    if ((pointerRelayOnly || frameLocalWritesOnly) &&
        (*parameters)[index].kind == SemanticType::RawPointer)
      continue;
    const bool escapes = index >= summary->argumentsEscape.size() ||
                         summary->argumentsEscape[index];
    if (parameterAllowsMutation((*parameters)[index]) &&
        (summary->traits.writesPlace || escapes))
      invalidate(instruction.operands[index]);
  }
}

// The broad writesPlace effect also includes reassigning a by-value pointer
// formal. Such an assignment changes the callee's pointer variable, not caller
// memory. This exact transport profile permits that distinction without making
// a raw store, reference write, cleanup, or unhandled operation harmless.
[[nodiscard]] bool onlyLocalPointerAssignments(const MirProgram &program,
                                               MirBodyAddress address) {
  const auto *function = address.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(address.owner)
                             : nullptr;
  if (!function ||
      function->parameterBindings.size() != function->parameterTypes.size())
    return false;
  for (const auto &block : function->body.blocks)
    for (const auto &instruction : block.instructions) {
      const auto effect = effects(program, function->body, instruction);
      if (!effect.writesPlace)
        continue;
      if (instruction.kind != MirInstructionKind::Assign ||
          !instruction.destination || instruction.operands.size() != 1 ||
          instruction.operation != MirOperation::Assign ||
          instruction.rawMemoryAccess || !instruction.lifecycle.empty() ||
          effect.writesUnknownMemory || effect.readsUnknownMemory ||
          effect.invokesUserCode || effect.invokesRuntime ||
          effect.maySynchronize || effect.movesValue || effect.dropsValue)
        return false;
      const auto *place = function->body.findPlace(*instruction.destination);
      if (!place || place->root != MirPlaceRootKind::Binding ||
          !place->projections.empty() || place->traits.containsBorrowedState ||
          place->type.kind != SemanticType::RawPointer)
        return false;
      const auto parameter =
          std::find(function->parameterBindings.begin(),
                    function->parameterBindings.end(), place->binding);
      if (parameter == function->parameterBindings.end() ||
          function->parameterTypes[static_cast<std::size_t>(
              parameter - function->parameterBindings.begin())] != place->type)
        return false;
    }
  return true;
}

[[nodiscard]] std::optional<ScalarAddress> applyInputAddressOffset(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state,
    const MirInstruction &instruction, const InputAddress &input,
    ScalarAddress pointer) {
  if (input.index) {
    if (pointer.index)
      return std::nullopt;
    const auto &index = *input.index;
    const EntryRelativeField update{
        .field = index.field, .domain = index.domain, .offset = index.offset};
    std::optional<IntegerFact> currentValue;
    std::optional<EntryRelativeField> relative;
    std::optional<std::size_t> parameter;
    if (index.parameter) {
      if (*index.parameter >= instruction.operands.size())
        return std::nullopt;
      const auto &operand = instruction.operands[*index.parameter];
      if (constantIntegerDomain(operand.type) != index.domain)
        return std::nullopt;
      currentValue = integerForOperand(body, state, operand);
      relative = entryRelativeValue(state, operand);
      parameter = readonlyIntegerParameter(&program, address, body, operand);
    } else {
      const auto origin = receiverFieldOrigin(program, address, body, aliases,
                                              state, instruction, index.field);
      if (!origin)
        return std::nullopt;
      if (const auto object =
              extractObjectFact(body, aliases, origin->root, state))
        if (const auto field = object->integers.find(origin->path);
            field != object->integers.end())
          currentValue = field->second;
      const auto *root = body.findPlace(origin->root);
      if (!origin->root || (root && root->root == MirPlaceRootKind::This &&
                            root->projections.empty()))
        if (const auto current = state.entryRelativeFields.find(origin->path);
            current != state.entryRelativeFields.end())
          relative = current->second;
    }
    const auto value =
        currentValue ? applyEntryRelative(*currentValue, update) : std::nullopt;
    if (parameter) {
      pointer.index = EntryIndex{{}, index.domain, index.offset, parameter};
    } else if (value && singleton(*value) && !value->lower.negative) {
      auto displaced = offsetAddress(pointer, value->lower.magnitude, false);
      if (!displaced)
        return std::nullopt;
      pointer = std::move(*displaced);
      pointer.evidence = merged(pointer.evidence, value->evidence);
    } else if (relative && relative->domain == index.domain) {
      const auto composed = shiftEntryRelative(*relative, index.offset);
      if (!composed)
        return std::nullopt;
      pointer.index =
          EntryIndex{composed->field, composed->domain, composed->offset};
      pointer.evidence = merged(pointer.evidence, composed->evidence);
    } else {
      return std::nullopt;
    }
  }
  const auto displaced =
      offsetAddress(std::move(pointer), input.elementOffset, false);
  return displaced ? projectPointee(&program, body, *displaced, input.subobject)
                   : std::nullopt;
}

// Substitute the actual current input address before applying a call's effects.
// A field path is not a fresh allocation or a license to recreate an entry
// identity after mutation. A previously unobserved field can receive a new
// body-local current-value snapshot; old pointee facts are never resurrected.
[[nodiscard]] std::optional<ScalarAddress> inputAddressForCall(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, AbstractState &state,
    const MirInstruction &instruction, const InputAddress &input) {
  if (input.parameter && *input.parameter >= instruction.operands.size())
    return std::nullopt;
  const auto *operand =
      input.parameter
          ? &instruction.operands[*input.parameter]
          : (instruction.receiver ? &*instruction.receiver : nullptr);
  if (!operand)
    return std::nullopt;
  const auto displaced = [&](std::optional<ScalarAddress> pointer) {
    return pointer
               ? applyInputAddressOffset(program, address, body, aliases, state,
                                         instruction, input, *pointer)
               : std::nullopt;
  };
  if (input.field.empty())
    return displaced(scalarAddressForOperand(body, state, *operand));
  const auto root = objectOriginForOperand(body, aliases, state, *operand);
  if (!root)
    return std::nullopt;
  if (const auto field = ownedPointerFieldOrigin(&program, address, body,
                                                 aliases, root, input.field))
    if (const auto found = state.fieldAddresses.find(*field);
        found != state.fieldAddresses.end())
      return displaced(found->second);
  for (const auto &place : body.places) {
    const auto path = fieldPath(body, root, place.id);
    if (!path || *path != input.field)
      continue;
    if (const auto found =
            state.scalarAddressPlaces.find(aliases.canonicalPlace(place.id));
        found != state.scalarAddressPlaces.end())
      return displaced(found->second);
  }
  if (const auto field = ownedPointerFieldOrigin(&program, address, body,
                                                 aliases, root, input.field)) {
    const auto *type =
        liveOwnedPathType(&program, address, body, field->root, field->path);
    if (type && type->kind == SemanticType::RawPointer &&
        type->arguments.size() == 1 && state.fieldAddresses.size() < 1024) {
      const auto contents =
          extractObjectFact(body, aliases, field->root, state);
      ScalarAddress pointer{.kind = AddressOriginKind::EntryPointerField,
                            .place = field->root,
                            .field = field->path,
                            .fieldPointee = type->arguments.front(),
                            .observation = instruction.id};
      addInstruction(pointer.evidence, instruction.id);
      // The same MIR call may execute again after an intervening field write.
      // Reusing its syntactic observation ID must not revive older contents
      // or equate any surviving saved address with this new observation.
      const auto sameObservation = [&](const auto &old) {
        return old.kind == pointer.kind && old.place == pointer.place &&
               old.field == pointer.field &&
               old.observation == pointer.observation;
      };
      std::erase_if(state.constructedScalars, [&](const auto &entry) {
        return sameObservation(entry.first);
      });
      const auto oldAddress = [&](const auto &entry) {
        return sameObservation(entry.second);
      };
      std::erase_if(state.scalarAddressValues, oldAddress);
      std::erase_if(state.scalarAddressPlaces, oldAddress);
      std::erase_if(state.fieldAddresses, oldAddress);
      std::erase_if(state.borrowedAddresses, oldAddress);
      std::erase_if(state.borrowedRegions, [&](const auto &entry) {
        return sameObservation(entry.second.base);
      });
      state.fieldAddresses.emplace(*field, pointer);
      if (contents)
        for (const auto &[path, fact] : contents->scalarPointees) {
          if (path.pointer != field->path)
            continue;
          const auto cell =
              projectPointee(&program, body, pointer, path.subobject);
          const auto *type = cell ? addressPointeeType(body, *cell) : nullptr;
          if (!type || constantIntegerDomain(*type) != fact.domain)
            continue;
          auto value = rebased(fact, 0, instruction.id);
          value.evidence = merged(value.evidence, pointer.evidence);
          publishConstructedScalar(state, addressKey(*cell),
                                   ConstructedScalar{std::move(value)});
        }
      return displaced(std::move(pointer));
    }
  }
  return std::nullopt;
}

// A returned element address whose index has no exact caller representation,
// such as a caller-local loop counter, still denotes one element at the
// substituted base displaced by the index's current interval.
[[nodiscard]] std::optional<AddressRegion> inputRegionForCall(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, AbstractState &state,
    const MirInstruction &instruction, const InputAddress &input) {
  if (!input.index)
    return std::nullopt;
  const auto &index = *input.index;
  std::optional<IntegerFact> current;
  if (index.parameter) {
    if (*index.parameter >= instruction.operands.size())
      return std::nullopt;
    const auto &operand = instruction.operands[*index.parameter];
    if (constantIntegerDomain(operand.type) != index.domain)
      return std::nullopt;
    current = integerForOperand(body, state, operand);
  } else if (const auto origin =
                 receiverFieldOrigin(program, address, body, aliases, state,
                                     instruction, index.field)) {
    if (const auto object =
            extractObjectFact(body, aliases, origin->root, state))
      if (const auto field = object->integers.find(origin->path);
          field != object->integers.end())
        current = field->second;
  }
  if (!current || current->domain != index.domain)
    return std::nullopt;
  auto offsets = applyEntryRelative(
      *current, EntryRelativeField{index.field, index.domain, index.offset});
  if (!offsets || offsets->lower.negative)
    return std::nullopt;
  InputAddress base = input;
  base.index.reset();
  auto pointer = inputAddressForCall(program, address, body, aliases, state,
                                     instruction, base);
  return pointer ? normalizedRegion(std::move(*pointer), std::move(*offsets))
                 : std::nullopt;
}

// Rebases a callee's per-alternative postconditions and boolean tag test to
// this call's receiver and checked reference arguments. It runs after the
// call's own effects retired the caller state they may change.
void applyClosedCallTags(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const MirBlock &block,
    const MirInstruction &instruction, const ClosedCallSummary &summary,
    MirPlaceId receiverOrigin, const std::vector<MirPlaceId> &argumentOrigins,
    AbstractState &state) {
  const auto inputRoot = [&](const InputField &input) -> MirPlaceId {
    if (!input.parameter)
      return instruction.receiver ? receiverOrigin : 0;
    return *input.parameter < argumentOrigins.size()
               ? argumentOrigins[*input.parameter]
               : 0;
  };
  const bool constructsPlace =
      instruction.kind == MirInstructionKind::Construct &&
      instruction.destination;
  if (summary.resultAlternatives && (instruction.result || constructsPlace)) {
    TagAlternatives alternatives{.path = summary.resultAlternatives->path};
    for (const auto &[variant, facts] : summary.resultAlternatives->facts) {
      auto &rebasedFacts = alternatives.facts[variant];
      for (const auto &[input, fact] : facts) {
        const MirPlaceId root = inputRoot(input);
        if (root == 0 || rebasedFacts.size() >= maxTagFacts)
          continue;
        if (const auto origin = normalizedFieldOrigin(
                program, address, body, aliases, root, input.field)) {
          IntegerFact value = fact;
          stabilize(value);
          rebasedFacts.emplace(
              *origin, rebased(std::move(value), block.id, instruction.id));
        }
      }
    }
    if (instruction.result &&
        (state.valueAlternatives.size() < maxTagCarriers ||
         state.valueAlternatives.contains(*instruction.result)))
      state.valueAlternatives.insert_or_assign(*instruction.result,
                                               alternatives);
    if (constructsPlace)
      storeAlternatives(&program, address, body, aliases, state,
                        *instruction.destination, std::move(alternatives));
  }
  if (summary.resultPredicate && instruction.result &&
      instruction.info.type == SemanticType::Bool &&
      state.tagPredicates.size() < maxTagCarriers) {
    const MirPlaceId root = inputRoot(summary.resultPredicate->carrier);
    auto carrier = root ? ownedRootPath(body, aliases, root) : std::nullopt;
    if (carrier) {
      const auto &suffix = summary.resultPredicate->carrier.field;
      carrier->path.insert(carrier->path.end(), suffix.begin(), suffix.end());
      if (carrierPayload(&program, address, body, *carrier)) {
        TagPredicate predicate{.carrier = std::move(*carrier),
                               .results = summary.resultPredicate->results};
        add(predicate.evidence, block.id);
        addInstruction(predicate.evidence, instruction.id);
        addValue(predicate.evidence, *instruction.result);
        state.tagPredicates.insert_or_assign(*instruction.result,
                                             std::move(predicate));
      }
    }
  }
}

[[nodiscard]] bool
applyClosedCall(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
                const MirBlock &block, const MirInstruction &instruction,
                AbstractState &state, ClosedCallRound *closedCalls,
                MirBodyAddress address) {
  if (closedCalls == nullptr ||
      (instruction.kind != MirInstructionKind::Call &&
       instruction.kind != MirInstructionKind::Construct) ||
      instruction.intrinsic != IntrinsicKind::None) {
    return false;
  }
  const std::optional<MirBodyAddress> target =
      closedCallTarget(closedCalls->program, instruction);
  const bool owningArgument = std::any_of(
      instruction.operands.begin(), instruction.operands.end(),
      [&](const MirOperand &operand) {
        const auto *input = definingInstruction(body, operand.value);
        return owningCallOperand(body, operand) &&
               (!input ||
                !isMirStructuralValueTransfer(closedCalls->program, *input));
      });
  if (!target || closedCalls->rejected.contains(*target) || owningArgument) {
    // A permanently unsupported edge is an opaque transfer, not a pending
    // source summary. The caller still has an ordinary successful continuation
    // after the barrier below, although that edge supplies no result or
    // post-call memory facts. Only an admitted, not-yet-available source
    // summary postpones the continuation and retries the caller.
    return false;
  }

  ClosedCallContext discovered =
      contextForCall(body, aliases, instruction, state);
  closedCalls->discovered.emplace_back(*target, std::move(discovered));
  // A verified terminal source call has no successful continuation to
  // summarize. Still discover its body for checks before termination, but do
  // not postpone the caller's other successful paths waiting for a return
  // postcondition that cannot exist. Invoke failure edges retain their own
  // conservative pre-instruction transfer.
  if (target->kind == MirBodyKind::Function)
    if (const auto *function =
            closedCalls->program.findFunctionInstance(target->owner);
        function && instruction.neverReturns &&
        (function->neverReturns || instruction.noNormalBorrowResult)) {
      state.reachable = false;
      return true;
    }
  const auto found = closedCalls->summaries.find(*target);
  if (found == closedCalls->summaries.end() || !found->second.complete) {
    closedCalls->incompleteBodies.insert(address);
    // Do not turn a temporarily unavailable predecessor summary into an
    // observed top context for later calls. A subsequent program round
    // replays this body once the exact predecessor summary exists.
    state.reachable = false;
    return true;
  }
  const ClosedCallSummary &summary = found->second;

  const MirPlaceId receiverOrigin =
      instruction.receiver
          ? objectOriginForOperand(body, aliases, state, *instruction.receiver)
          : 0;
  std::vector<MirPlaceId> argumentOrigins;
  argumentOrigins.reserve(instruction.operands.size());
  for (const auto &operand : instruction.operands)
    argumentOrigins.push_back(
        objectOriginForOperand(body, aliases, state, operand));
  const auto resultField =
      summary.receiverResultField.fact
          ? receiverFieldOrigin(closedCalls->program, address, body, aliases,
                                state, instruction,
                                *summary.receiverResultField.fact)
          : std::nullopt;
  std::optional<IntegerFact> currentResultField;
  const auto invocation =
      exactMirInvocationSummary(closedCalls->program, body, instruction);
  auto untouchedFields =
      summary.scalarStoresOnly && invocation &&
              !invocation->traits.maySynchronize
          ? preserveDifferentWidthFields(&closedCalls->program, address, body,
                                         state, summary.scalarStoreWidth)
          : DisjointScalarFields{};
  if (summary.processMemoryEffects)
    untouchedFields.pointees.clear();
  // A store profile without a store width admits only callee-frame writes:
  // independent locals, local transfers/drops and equally closed callees.
  const bool frameLocalWrites =
      summary.scalarStoresOnly && !summary.processMemoryEffects &&
      !summary.scalarStoreWidth && !summary.floatingScalarStores;
  const bool pointerRelayOnly =
      (summary.returnedPointer || summary.returnedBorrow) &&
      !summary.hasOpaqueEffects && !summary.mayWriteGlobals && invocation &&
      (!invocation->traits.writesPlace || summary.localPointerWritesOnly ||
       frameLocalWrites) &&
      !invocation->traits.writesUnknownMemory &&
      !invocation->traits.maySynchronize;
  std::optional<ScalarAddress> returnedAddress;
  if (pointerRelayOnly && summary.returnedPointer)
    returnedAddress =
        inputAddressForCall(closedCalls->program, address, body, aliases, state,
                            instruction, *summary.returnedPointer);
  std::optional<ScalarAddress> borrowedAddress;
  if (pointerRelayOnly && summary.returnedBorrow)
    borrowedAddress =
        inputAddressForCall(closedCalls->program, address, body, aliases, state,
                            instruction, *summary.returnedBorrow);
  std::optional<AddressRegion> borrowedRegion;
  if (pointerRelayOnly && summary.returnedBorrow && !borrowedAddress)
    borrowedRegion =
        inputRegionForCall(closedCalls->program, address, body, aliases, state,
                           instruction, *summary.returnedBorrow);
  struct RelocatedPublication {
    FieldOrigin sourceEnd;
    FieldOrigin destinationEnd;
    FieldOrigin destinationPointer;
    std::optional<ScalarAddress> pointer;
    IntegerFact count;
    std::optional<IntegerFact> values;
    std::optional<EntryRelativeField> relativeCount;
  };
  std::optional<RelocatedPublication> relocated;
  if (summary.relocatedPrefix && summary.relocatedPrefix->destinationEnd) {
    const auto &transfer = *summary.relocatedPrefix;
    const auto rootFor = [&](const std::optional<std::size_t> &parameter) {
      return parameter ? (*parameter < argumentOrigins.size()
                              ? argumentOrigins[*parameter]
                              : 0)
                       : receiverOrigin;
    };
    const auto sourceRoot = rootFor(transfer.source.parameter);
    const auto destinationRoot = rootFor(transfer.destination.parameter);
    const auto sourceEnd =
        normalizedFieldOrigin(closedCalls->program, address, body, aliases,
                              sourceRoot, transfer.count.field);
    const auto destinationEnd =
        normalizedFieldOrigin(closedCalls->program, address, body, aliases,
                              destinationRoot, transfer.destinationEnd->field);
    const auto sourcePointer =
        ownedPointerFieldOrigin(&closedCalls->program, address, body, aliases,
                                sourceRoot, transfer.source.field);
    const auto destinationPointer =
        ownedPointerFieldOrigin(&closedCalls->program, address, body, aliases,
                                destinationRoot, transfer.destination.field);
    if (sourceEnd && destinationEnd && sourcePointer && destinationPointer &&
        sourceEnd->root == sourcePointer->root &&
        destinationEnd->root == destinationPointer->root &&
        sourceEnd->root != destinationEnd->root &&
        aliases.relation(sourceEnd->root, destinationEnd->root) ==
            MirAliasRelation::NoAlias) {
      const auto source =
          extractObjectFact(body, aliases, sourceEnd->root, state);
      const auto destination =
          extractObjectFact(body, aliases, destinationEnd->root, state);
      const auto pointer =
          inputAddressForCall(closedCalls->program, address, body, aliases,
                              state, instruction, transfer.destination);
      if (source && destination) {
        const auto count = source->integers.find(sourceEnd->path);
        const auto empty = destination->integers.find(destinationEnd->path);
        const auto values = source->prefixes.find(
            PrefixField{sourcePointer->path, sourceEnd->path, {}});
        if (count != source->integers.end() &&
            empty != destination->integers.end() && singleton(empty->second) &&
            !empty->second.lower.negative &&
            empty->second.lower.magnitude == 0 &&
            !count->second.lower.negative && count->second.domain.width == 64 &&
            !count->second.domain.signedValue)
          relocated = RelocatedPublication{
              *sourceEnd,
              *destinationEnd,
              *destinationPointer,
              pointer,
              count->second,
              pointer && values != source->prefixes.end() &&
                      values->second.domain == transfer.domain
                  ? std::optional{values->second}
                  : std::nullopt,
              relativeMetadataAt(body, state, *sourceEnd)};
      }
    }
  }
  std::vector<std::pair<ScalarAddress, ConstructedScalar>> constructed;
  std::vector<std::pair<MirPlaceId, std::pair<PrefixField, IntegerFact>>>
      appendedPrefixes;
  std::vector<std::pair<FieldOrigin, ScalarAddress>> pointerFields;
  for (const auto &[output, input] : summary.pointerFieldValues) {
    const auto root = output.parameter
                          ? (*output.parameter < argumentOrigins.size()
                                 ? argumentOrigins[*output.parameter]
                                 : 0)
                          : receiverOrigin;
    if (!root)
      continue;
    const auto field = ownedPointerFieldOrigin(
        &closedCalls->program, address, body, aliases, root, output.field);
    auto pointer = inputAddressForCall(closedCalls->program, address, body,
                                       aliases, state, instruction, input);
    const auto *type = field ? liveOwnedPathType(&closedCalls->program, address,
                                                 body, field->root, field->path)
                             : nullptr;
    const auto *pointee =
        pointer ? addressPointeeType(body, *pointer) : nullptr;
    if (field && pointer && type && pointee &&
        type->kind == SemanticType::RawPointer && type->arguments.size() == 1 &&
        type->arguments.front() == *pointee)
      pointerFields.emplace_back(*field, std::move(*pointer));
  }
  for (const auto &[destination, postcondition] :
       summary.constructedParameters) {
    auto pointer =
        inputAddressForCall(closedCalls->program, address, body, aliases, state,
                            instruction, destination);
    auto value = rebased(postcondition.value, block.id, instruction.id);
    stabilize(value);
    std::optional<std::size_t> valueParameter;
    if (postcondition.valueParameter) {
      if (*postcondition.valueParameter >= instruction.operands.size())
        continue;
      const auto &operand = instruction.operands[*postcondition.valueParameter];
      auto actual = postcondition.valueField.empty()
                        ? integerForOperand(body, state, operand)
                        : std::optional<IntegerFact>{};
      if (!postcondition.valueField.empty())
        if (const auto object = objectForOperand(body, aliases, state, operand))
          if (const auto field =
                  object->integers.find(postcondition.valueField);
              field != object->integers.end())
            actual = field->second;
      if (!actual || actual->domain != value.domain)
        continue;
      value = postcondition.valueField.empty()
                  ? *actual
                  : rebased(*actual, block.id, instruction.id, operand.value,
                            operand.place);
      valueParameter = postcondition.valueField.empty()
                           ? readonlyIntegerParameter(&closedCalls->program,
                                                      address, body, operand)
                           : readonlyRecordParameter(&closedCalls->program,
                                                     address, body, operand);
    }
    // A closed append proves construction at the old endpoint, advances that
    // endpoint by exactly one, and leaves the pointer field unchanged. The
    // existing typed-store profile excludes overlapping payload-width writes;
    // raw/native/destructive effects never enter this transfer.
    if (!destination.parameter && !destination.field.empty() &&
        destination.elementOffset == 0 && destination.index &&
        !destination.index->parameter && !destination.index->offset.negative &&
        destination.index->offset.magnitude == 0 && summary.scalarStoresOnly &&
        !summary.processMemoryEffects && !summary.mayWriteGlobals &&
        invocation && !invocation->traits.maySynchronize &&
        summary.liveMemoryBarrier != LiveMemoryBarrier::Unknown &&
        !processStorageBarrier(summary.liveMemoryBarrier) &&
        value.domain.width > 8 &&
        (!summary.scalarStoreWidth ||
         *summary.scalarStoreWidth != value.domain.width)) {
      const auto &endPath = destination.index->field;
      const auto update = summary.receiverUpdates.find(endPath);
      const auto unchanged = summary.pointerFieldValues.find(
          InputField{std::nullopt, destination.field});
      if (update != summary.receiverUpdates.end() &&
          update->second.field == endPath &&
          update->second.domain == destination.index->domain &&
          !update->second.offset.negative &&
          update->second.offset.magnitude == 1 &&
          unchanged != summary.pointerFieldValues.end() &&
          unchanged->second ==
              InputAddress{
                  std::nullopt, destination.field, 0, std::nullopt, {}}) {
        const auto end =
            receiverFieldOrigin(closedCalls->program, address, body, aliases,
                                state, instruction, endPath);
        const auto field =
            ownedPointerFieldOrigin(&closedCalls->program, address, body,
                                    aliases, receiverOrigin, destination.field);
        if (end && field && end->root == field->root)
          if (const auto object =
                  extractObjectFact(body, aliases, end->root, state)) {
            const auto length = object->integers.find(end->path);
            const PrefixField path{field->path, end->path,
                                   destination.subobject};
            const auto previous = object->prefixes.find(path);
            if (length != object->integers.end() &&
                !length->second.lower.negative &&
                applyEntryRelative(length->second, update->second) &&
                ((singleton(length->second) &&
                  length->second.lower.magnitude == 0) ||
                 (previous != object->prefixes.end() &&
                  previous->second.domain == value.domain))) {
              auto envelope = previous == object->prefixes.end() ||
                                      (singleton(length->second) &&
                                       length->second.lower.magnitude == 0)
                                  ? value
                                  : joinedElementFact(previous->second, value);
              envelope.evidence =
                  merged(envelope.evidence, length->second.evidence);
              addInstruction(envelope.evidence, instruction.id);
              appendedPrefixes.emplace_back(
                  end->root, std::pair{path, std::move(envelope)});
            }
          }
      }
    }
    if (!pointer)
      continue;
    const auto *pointee = addressPointeeType(body, *pointer);
    if (!pointee || constantIntegerDomain(*pointee) != value.domain)
      continue;
    value.evidence = merged(value.evidence, pointer->evidence);
    add(value.evidence, block.id);
    addInstruction(value.evidence, instruction.id);
    constructed.emplace_back(
        *pointer, ConstructedScalar{value,
                                    valueParameter,
                                    {},
                                    valueParameter ? postcondition.valueField
                                                   : FieldPath{}});
  }
  // A missing numerical postcondition is not a write. Closed, non-writing,
  // non-escaping source calls retain caller memory even if analysis of local
  // result preparation no longer contains the borrowed input's object fact.
  const bool preservesMemory =
      !summary.hasOpaqueEffects && !summary.mayWriteGlobals && invocation &&
      (!invocation->traits.writesPlace || frameLocalWrites) &&
      !invocation->traits.writesUnknownMemory &&
      !invocation->traits.maySynchronize &&
      (pointerRelayOnly ||
       (!invocation->receiverEscapes &&
        std::none_of(invocation->argumentsEscape.begin(),
                     invocation->argumentsEscape.end(),
                     [](bool escapes) { return escapes; })));
  std::map<MirPlaceId, PrefixFacts> unchangedPrefixes;
  if (preservesMemory)
    for (const auto &[root, object] : state.objects)
      if (!object.prefixes.empty())
        unchangedPrefixes.emplace(root, object.prefixes);
  std::vector<std::pair<FieldOrigin, IntegerFact>> updatedFields;
  EntryRelativeFields composedUpdates;
  // A completed successful-body relation is a postcondition, not a memory
  // preservation claim. Capture its exact entry scalar before normal call
  // invalidation, then publish only that proved output afterward. Opaque or
  // synchronizing effects still execute and invalidate every unrelated fact.
  if (invocation) {
    for (const auto &[path, update] : summary.receiverUpdates) {
      const auto origin =
          receiverFieldOrigin(closedCalls->program, address, body, aliases,
                              state, instruction, path);
      const auto input =
          receiverFieldOrigin(closedCalls->program, address, body, aliases,
                              state, instruction, update.field);
      const auto *outputType =
          origin ? liveOwnedPathType(&closedCalls->program, address, body,
                                     origin->root, origin->path)
                 : nullptr;
      if (!origin || !input || !outputType ||
          constantIntegerDomain(*outputType) != update.domain)
        continue;
      if (const auto object =
              extractObjectFact(body, aliases, input->root, state))
        if (const auto field = object->integers.find(input->path);
            field != object->integers.end())
          if (auto fact = applyEntryRelative(field->second, update)) {
            // The relation reads its named entry field; that need not be
            // the field it overwrites (for example after an owning transfer).
            // Callee instruction/place identities are body-local. The call is
            // the replay boundary; retain caller input evidence and this call.
            add(fact->evidence, block.id);
            addInstruction(fact->evidence, instruction.id);
            updatedFields.emplace_back(*origin, std::move(*fact));
          }
      const auto *root = body.findPlace(origin->root);
      const auto *inputRoot = body.findPlace(input->root);
      if ((origin->root && (!root || root->root != MirPlaceRootKind::This ||
                            !root->projections.empty())) ||
          (input->root &&
           (!inputRoot || inputRoot->root != MirPlaceRootKind::This ||
            !inputRoot->projections.empty())))
        continue;
      if (const auto old = state.entryRelativeFields.find(input->path);
          old != state.entryRelativeFields.end() &&
          old->second.domain == update.domain)
        if (auto composed = shiftEntryRelative(old->second, update.offset)) {
          add(composed->evidence, block.id);
          addInstruction(composed->evidence, instruction.id);
          composedUpdates.emplace(origin->path, std::move(*composed));
        }
    }
  }
  if (resultField && !summary.mayWriteGlobals && invocation &&
      !invocation->traits.writesPlace &&
      !invocation->traits.writesUnknownMemory &&
      !invocation->traits.maySynchronize) {
    if (const auto object =
            extractObjectFact(body, aliases, resultField->root, state))
      if (const auto field = object->integers.find(resultField->path);
          field != object->integers.end() &&
          constantIntegerDomain(instruction.info.type) == field->second.domain)
        currentResultField = field->second;
  }
  invalidateClosedCallInputs(
      closedCalls->program, body, aliases, instruction, address, *target,
      summary.hasOpaqueEffects, summary.liveMemoryBarrier, pointerRelayOnly,
      frameLocalWrites && !summary.hasOpaqueEffects && !summary.mayWriteGlobals,
      summary.receiverLocalWritesOnly && !summary.hasOpaqueEffects &&
          !summary.mayWriteGlobals,
      closedCalls->localCaptures, state);
  if (summary.mayWriteGlobals) {
    // A checked reference or receiver can denote a callee-only global whose
    // Symbol is absent from this body. Current effect summaries do not carry
    // a written-global set, so invalidate possible aliases conservatively.
    // Independent SSA values and actual readonly scalar copies remain valid.
    state.mayWriteGlobals = true;
    killGlobalAliases(body, state);
  }
  state.liveMemoryBarrier =
      std::max(state.liveMemoryBarrier, summary.liveMemoryBarrier);
  const auto disjointFields =
      constructed.empty() ? std::vector<FieldOrigin>{}
                          : liveScalarFields(&closedCalls->program, address,
                                             body, aliases, state);
  for (auto &[pointer, value] : constructed) {
    // Capture after the complete call's input invalidation and before its
    // postconditions. A field rebuilt by the callee is not an independently
    // live object merely because the callee also exports a scalar value.
    value.disjointFields = disjointFields;
    publishConstructedScalar(state, addressKey(pointer), std::move(value));
  }
  if (summary.hasOpaqueEffects) {
    // Opacity blocks recurrence invariance; it is not independent write
    // authority. The exact effect summary above governs caller invalidation.
    state.hasOpaqueEffects = true;
  }
  // A call-result loan designates the returned referent whatever value
  // category the call expression itself received; a compound-assignment
  // target, for example, produces that loan from a value-category call.
  const MirLoan *resultLoan =
      instruction.loan ? body.findLoan(*instruction.loan) : nullptr;
  const bool referentResult =
      resultLoan && (instruction.info.category == ValueCategory::Place ||
                     resultLoan->kind == MirLoanKind::CallResult);
  if (instruction.result) {
    if (borrowedAddress && referentResult &&
        addressPointeeType(body, *borrowedAddress) &&
        *addressPointeeType(body, *borrowedAddress) == instruction.info.type) {
      add(borrowedAddress->evidence, block.id);
      addInstruction(borrowedAddress->evidence, instruction.id);
      addValue(borrowedAddress->evidence, *instruction.result);
      state.borrowedAddresses[*instruction.loan] = *borrowedAddress;
    } else if (borrowedRegion && referentResult &&
               addressPointeeType(body, borrowedRegion->base) &&
               *addressPointeeType(body, borrowedRegion->base) ==
                   instruction.info.type) {
      add(borrowedRegion->base.evidence, block.id);
      addInstruction(borrowedRegion->base.evidence, instruction.id);
      addValue(borrowedRegion->base.evidence, *instruction.result);
      state.borrowedRegions[*instruction.loan] = std::move(*borrowedRegion);
    }
    if (returnedAddress &&
        instruction.info.type.kind == SemanticType::RawPointer &&
        instruction.info.type.arguments.size() == 1 &&
        addressPointeeType(body, *returnedAddress) &&
        *addressPointeeType(body, *returnedAddress) ==
            instruction.info.type.arguments.front()) {
      add(returnedAddress->evidence, block.id);
      addInstruction(returnedAddress->evidence, instruction.id);
      addValue(returnedAddress->evidence, *instruction.result);
      state.scalarAddressValues[*instruction.result] =
          std::move(*returnedAddress);
    }
    if (summary.result.observed && summary.result.fact) {
      IntegerFact fact = *summary.result.fact;
      stabilize(fact);
      state.integers[*instruction.result] = rebased(
          std::move(fact), block.id, instruction.id, *instruction.result);
    } else {
      state.integers.erase(*instruction.result);
    }
    if (summary.constructed.observed && summary.constructed.fact) {
      ObjectFact object = *summary.constructed.fact;
      stabilize(object);
      state.objectValues[*instruction.result] = std::move(object);
    }
  }
  if (instruction.kind == MirInstructionKind::Construct &&
      instruction.destination && summary.constructed.observed &&
      summary.constructed.fact) {
    ObjectFact object = *summary.constructed.fact;
    stabilize(object);
    // Source-constructor effects have already been applied above. Publishing
    // its successful result into a fresh temporary is only a shell write.
    invalidatePlaceRoot(body, aliases, state, *instruction.destination, true);
    seedObjectFact(body, aliases, *instruction.destination, object, state);
  }
  if (instruction.loan && summary.result.observed) {
    for (const MirPlace &place : body.places) {
      if (place.root != MirPlaceRootKind::Loan ||
          place.loan != *instruction.loan) {
        continue;
      }
      const MirPlaceId destination = aliases.canonicalPlace(place.id);
      if (summary.result.fact) {
        IntegerFact fact = *summary.result.fact;
        stabilize(fact);
        state.integerPlaces[destination] =
            rebased(std::move(fact), block.id, instruction.id, 0, destination);
      } else {
        state.integerPlaces.erase(destination);
      }
    }
  }
  if (instruction.receiver && summary.receiver.observed) {
    if (summary.receiver.fact) {
      ObjectFact object = *summary.receiver.fact;
      stabilize(object);
      if (receiverOrigin != 0)
        seedObjectFact(body, aliases, receiverOrigin, object, state);
      else
        applyObjectToOperand(body, aliases, *instruction.receiver, object,
                             state);
    } else if (!preservesMemory) {
      invalidateObjectOperand(body, aliases, *instruction.receiver, state);
    }
  }
  const std::size_t count =
      std::min(instruction.operands.size(), summary.argumentObjects.size());
  for (std::size_t index = 0; index < count; ++index) {
    if (!summary.argumentObjects[index].observed) {
      continue;
    }
    if (summary.argumentObjects[index].fact) {
      ObjectFact object = *summary.argumentObjects[index].fact;
      stabilize(object);
      if (argumentOrigins[index] != 0)
        seedObjectFact(body, aliases, argumentOrigins[index], object, state);
      else
        applyObjectToOperand(body, aliases, instruction.operands[index], object,
                             state);
    } else if (!preservesMemory) {
      invalidateObjectOperand(body, aliases, instruction.operands[index],
                              state);
    }
  }
  // Joined absolute postconditions describe every invocation. A proved
  // entry-relative update instead transforms this particular caller's state.
  // Publish it last so older nested summaries cannot widen it away.
  for (auto &[origin, fact] : updatedFields) {
    // A callee's absolute postcondition can impose an invariant envelope
    // (for example a guarded increment never exceeds four). Retain that
    // independently proved bound when it contains this caller's translated
    // interval; otherwise normal context discovery must widen the callee.
    if (const auto object =
            extractObjectFact(body, aliases, origin.root, state))
      if (const auto current = object->integers.find(origin.path);
          current != object->integers.end() &&
          current->second.domain == fact.domain &&
          current->second.wideningEnvelope) {
        const auto bounds = *current->second.wideningEnvelope;
        if (compare(bounds.first, fact.lower) <= 0 &&
            compare(bounds.second, fact.upper) >= 0) {
          auto envelope = fact.wideningEnvelope.value_or(bounds);
          if (compare(bounds.first, envelope.first) > 0)
            envelope.first = bounds.first;
          if (compare(bounds.second, envelope.second) < 0)
            envelope.second = bounds.second;
          fact.wideningEnvelope = envelope;
          fact.evidence = merged(fact.evidence, current->second.evidence);
        }
      }
    publishFieldFact(body, state, origin, fact);
  }
  for (auto &[path, update] : composedUpdates)
    state.entryRelativeFields.insert_or_assign(path, std::move(update));
  if (instruction.result && resultField) {
    state.fieldOrigins.insert_or_assign(*instruction.result, *resultField);
    if (currentResultField) {
      // A shared getter summary joins all calling contexts. It must not erase
      // this caller's more precise current field when the exact invocation
      // cannot write memory. The return identity is independently proved.
      state.integers[*instruction.result] = rebased(
          *currentResultField, block.id, instruction.id, *instruction.result);
      publishFieldFact(body, state, *resultField, *currentResultField);
    }
    const auto *root = body.findPlace(resultField->root);
    if (!resultField->root || (root && root->root == MirPlaceRootKind::This &&
                               root->projections.empty()))
      if (const auto relative =
              state.entryRelativeFields.find(resultField->path);
          relative != state.entryRelativeFields.end()) {
        auto value = relative->second;
        addInstruction(value.evidence, instruction.id);
        addValue(value.evidence, *instruction.result);
        state.entryRelativeValues[*instruction.result] = std::move(value);
      }
  } else if (instruction.result)
    state.fieldOrigins.erase(*instruction.result);
  restoreDifferentWidthFields(state, untouchedFields);
  for (auto &[field, pointer] : pointerFields) {
    if (state.fieldAddresses.size() >= 1024 &&
        !state.fieldAddresses.contains(field))
      continue;
    add(pointer.evidence, block.id);
    addInstruction(pointer.evidence, instruction.id);
    state.fieldAddresses.insert_or_assign(field, std::move(pointer));
  }
  for (auto &[root, prefixes] : unchangedPrefixes)
    if (const auto object = state.objects.find(root);
        object != state.objects.end())
      object->second.prefixes = std::move(prefixes);
  for (auto &[root, prefix] : appendedPrefixes) {
    auto &object = state.objects[root];
    if (object.prefixes.size() < 64 || object.prefixes.contains(prefix.first))
      object.prefixes.insert_or_assign(std::move(prefix.first),
                                       std::move(prefix.second));
  }
  if (relocated) {
    // Successful typed transfer and independently proved endpoint publication
    // establish this destination only. The call's ordinary barrier already
    // retired source/alias snapshots; do not restore general memory purity.
    auto count = rebased(relocated->count, block.id, instruction.id);
    auto &destination = state.objects[relocated->destinationEnd.root];
    destination.integers.insert_or_assign(relocated->destinationEnd.path,
                                          count);
    if (relocated->values)
      destination.prefixes.insert_or_assign(
          PrefixField{relocated->destinationPointer.path,
                      relocated->destinationEnd.path,
                      {}},
          rebased(*relocated->values, block.id, instruction.id));
    // Endpoint copying is an ordinary scalar store proved independently of
    // pointer identity. Raw address/prefix facts still require the witness.
    if (relocated->pointer)
      state.fieldAddresses.insert_or_assign(relocated->destinationPointer,
                                            *relocated->pointer);
    auto zero = count;
    zero.lower = {};
    zero.upper = {};
    publishFieldFact(body, state, relocated->sourceEnd, zero);
    publishFieldFact(body, state, relocated->destinationEnd, count);
    if (relocated->relativeCount &&
        relocated->relativeCount->domain == count.domain)
      publishRelativeMetadata(closedCalls->program, address, body, state,
                              relocated->destinationEnd,
                              *relocated->relativeCount);
  }
  applyClosedCallTags(closedCalls->program, address, body, aliases, block,
                      instruction, summary, receiverOrigin, argumentOrigins,
                      state);
  return true;
}

void killUnknownMemory(const MirBody &body, AbstractState &state) {
  state.liveMemoryBarrier = LiveMemoryBarrier::Unknown;
  retireAllTagMemory(state);
  state.constructedScalars.clear();
  // Readonly scalar copies are actual immutable values, not readonly
  // references to mutable storage. Valid unknown/raw effects cannot change
  // them; exact reinitialization still invalidates their own place above.
  std::erase_if(state.integerPlaces, [&](const auto &fact) {
    return !immutableScalarBinding(body, fact.first);
  });
  state.arrayElements.clear();
  state.aggregateElements.clear();
  state.aggregateElementIntegers.clear();
  state.objects.clear();
  state.loadedOrigins.clear();
  state.fieldOrigins.clear();
  state.entryRelativeFields.clear();
  state.storedRelativeMetadata.clear();
  state.entryRelativeValues.clear();
  preserveEntryPointerIdentities(body, state);
  state.aggregateOrigins.clear();
  state.objectValues.clear();
}

void killGlobalAliases(const MirBody &body, AbstractState &state) {
  std::map<MirPlaceId, IntegerFact> independent;
  for (const auto &[id, fact] : state.integerPlaces) {
    const auto *place = body.findPlace(id);
    if (place && place->root == MirPlaceRootKind::Binding && place->binding &&
        place->projections.empty() && !place->traits.containsBorrowedState &&
        constantIntegerDomain(place->type))
      independent.emplace(id, fact);
  }
  // A represented direct global write can alias checked referents, but does
  // not overwrite independent scalar local/parameter storage. Actual raw or
  // unknown writes still take killUnknownMemory instead.
  killUnknownMemory(body, state);
  state.integerPlaces.insert(independent.begin(), independent.end());
}

[[nodiscard]] bool inertRawAddressOperation(const MirInstruction &instruction) {
  if (instruction.rawMemoryAccess || !instruction.result ||
      instruction.destination || instruction.receiver)
    return false;
  const bool pointerComputation =
      instruction.kind == MirInstructionKind::Compute &&
      instruction.unsafeOperation == UnsafeOperationKind::PointerArithmetic &&
      (instruction.operation == MirOperation::PointerAdd ||
       instruction.operation == MirOperation::PointerSubtract ||
       instruction.operation == MirOperation::PointerDifference);
  const bool pointerConversion =
      instruction.kind == MirInstructionKind::Call &&
      instruction.intrinsic == IntrinsicKind::RawPointerConversion &&
      instruction.operands.size() == 1 &&
      instruction.operands.front().type.kind == SemanticType::RawPointer &&
      instruction.info.type.kind == SemanticType::RawPointer;
  const auto effect = effects(instruction);
  return (pointerComputation || pointerConversion) && !effect.writesPlace &&
         !effect.readsUnknownMemory && !effect.writesUnknownMemory &&
         !effect.invokesUserCode && !effect.invokesRuntime &&
         !effect.maySynchronize;
}

[[nodiscard]] bool inertLifecycleMarker(const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Lifecycle &&
         instruction.lifecycle.empty() && !instruction.rawMemoryAccess &&
         (instruction.fullExpressionEnd ||
          instruction.earlyExitFullExpressionEnd ||
          instruction.cleanupBoundaryEnd) &&
         !instruction.result && !instruction.destination &&
         !instruction.receiver && instruction.operands.empty() &&
         !instruction.loan && !instruction.functionTarget &&
         !instruction.constructorTarget && !instruction.bodyTarget &&
         !instruction.nativeCallbackAdapter && !instruction.threadTaskAdapter &&
         instruction.synchronization.kind ==
             SynchronizationOperationKind::None &&
         instruction.operation == MirOperation::None &&
         instruction.intrinsic == IntrinsicKind::None;
}

[[nodiscard]] bool ownerWitnessFormation(const MirBody &body,
                                         const MirInstruction &instruction) {
  // The verified loan asserts lifetime/access, not address identity or the
  // pointee's value. Forming it does not modify its witness or other memory.
  // Actual reads/writes through the loan still use normal alias invalidation.
  const auto effect = effects(instruction);
  return mir_detail::rawBorrowResultLoan(body, instruction) &&
         !instruction.rawMemoryAccess && !effect.writesPlace &&
         !effect.writesUnknownMemory && !effect.invokesUserCode &&
         !effect.invokesRuntime && !effect.maySynchronize;
}

[[nodiscard]] bool nonMutatingLoanBoundary(const MirBody &body,
                                           const MirInstruction &instruction) {
  if ((instruction.kind != MirInstructionKind::Borrow &&
       instruction.kind != MirInstructionKind::ActivateBorrow &&
       instruction.kind != MirInstructionKind::EndBorrow) ||
      !instruction.loan || !body.findLoan(*instruction.loan) ||
      instruction.result || instruction.destination || instruction.receiver ||
      instruction.rawMemoryAccess || !instruction.lifecycle.empty() ||
      instruction.operation != MirOperation::None ||
      instruction.intrinsic != IntrinsicKind::None ||
      instruction.functionTarget || instruction.constructorTarget ||
      instruction.bodyTarget || instruction.nativeCallbackAdapter ||
      instruction.threadTaskAdapter || instruction.hostedStartupOperation ||
      instruction.synchronization.kind != SynchronizationOperationKind::None)
    return false;
  const auto effect = effects(instruction);
  return !effect.writesPlace && !effect.writesUnknownMemory &&
         !effect.invokesUserCode && !effect.invokesRuntime &&
         !effect.maySynchronize;
}

[[nodiscard]] const SemanticType *
implicitReceiverType(const MirProgram *program, MirBodyAddress address) {
  if (!program)
    return nullptr;
  HirClassInstanceId owner = 0;
  if (address.kind == MirBodyKind::Function) {
    const auto *function = program->findFunctionInstance(address.owner);
    owner = function && function->owner ? *function->owner : 0;
  } else if (address.kind == MirBodyKind::Constructor) {
    const auto *constructor = program->findConstructorInstance(address.owner);
    owner = constructor ? constructor->owner : 0;
  } else if (address.kind == MirBodyKind::FieldInitializers) {
    owner = address.owner;
  }
  const auto *record = program->findClassInstance(owner);
  return record ? &record->type : nullptr;
}

[[nodiscard]] const SemanticType *ordinaryFieldType(const MirProgram *program,
                                                    const SemanticType *type,
                                                    SymbolId field) {
  if (!program || !type || type->kind != SemanticType::Class)
    return nullptr;
  const MirClassInstance *record = findClass(*program, *type);
  if (!record || record->kind == ClassKind::Union ||
      record->compilerCapability != CompilerCapabilityTypeKind::None)
    return nullptr;
  const auto member = std::find_if(
      record->declaredFields.begin(), record->declaredFields.end(),
      [&](const auto &candidate) { return candidate.symbol == field; });
  return member == record->declaredFields.end() ? nullptr : &member->type;
}

[[nodiscard]] const MirPayloadEnum *payloadAtPath(const MirProgram *program,
                                                  const SemanticType &type,
                                                  const FieldPath &path) {
  const SemanticType *current = &type;
  for (const auto field : path) {
    current = ordinaryFieldType(program, current, field);
    if (!current)
      return nullptr;
  }
  return program && current->kind == SemanticType::Enum
             ? program->findPayloadEnum(*current)
             : nullptr;
}

[[nodiscard]] const SemanticType *
liveOwnedPathType(const MirProgram *program, MirBodyAddress address,
                  const MirBody &body, MirPlaceId root,
                  const FieldPath &suffix = {}) {
  const MirPlace *place = root ? body.findPlace(root) : nullptr;
  const SemanticType *type = nullptr;
  if (!root || (place && place->root == MirPlaceRootKind::This)) {
    type = implicitReceiverType(program, address);
  } else if (place && (place->root == MirPlaceRootKind::Binding ||
                       place->root == MirPlaceRootKind::Symbol ||
                       place->root == MirPlaceRootKind::Temporary)) {
    const auto base = std::find_if(body.places.begin(), body.places.end(),
                                   [&](const auto &candidate) {
                                     return samePlaceRoot(candidate, *place) &&
                                            candidate.projections.empty();
                                   });
    if (base != body.places.end())
      type = &base->type;
  }
  // Only the outer checked reference may be transparent. A reference stored
  // inside an object is a different live owner, not an owned field path.
  bool outerReference = type && type->kind == SemanticType::Reference &&
                        type->arguments.size() == 1;
  if (outerReference)
    type = &type->arguments.front();
  bool fieldSeen = false;
  if (place)
    for (const auto &projection : place->projections) {
      if (projection.kind == MirProjectionKind::Dereference && outerReference &&
          !fieldSeen) {
        outerReference = false;
        continue;
      }
      if (projection.kind != MirProjectionKind::Field)
        return nullptr;
      fieldSeen = true;
      type = ordinaryFieldType(program, type, projection.field);
      if (!type)
        return nullptr;
    }
  for (const auto field : suffix) {
    type = ordinaryFieldType(program, type, field);
    if (!type)
      return nullptr;
  }
  return type;
}

[[nodiscard]] bool liveScalarPath(const MirProgram *program,
                                  MirBodyAddress address, const MirBody &body,
                                  MirPlaceId root,
                                  const FieldPath &suffix = {}) {
  const auto *type = liveOwnedPathType(program, address, body, root, suffix);
  const auto domain = type ? constantIntegerDomain(*type) : std::nullopt;
  return domain && domain->width > 8;
}

[[nodiscard]] std::optional<FieldOrigin>
ownedPointerFieldOrigin(const MirProgram *program, MirBodyAddress address,
                        const MirBody &body,
                        const MirPlaceAliasEscapeAnalysis &aliases,
                        MirPlaceId id, const FieldPath &suffix) {
  const auto *place = body.findPlace(id);
  if (!place || (place->root != MirPlaceRootKind::This &&
                 place->root != MirPlaceRootKind::Binding))
    return std::nullopt;
  const auto root =
      aliases.canonicalPlace(place->root == MirPlaceRootKind::This
                                 ? thisRoot(body)
                                 : rootForBinding(body, place->binding));
  if (!root && place->root != MirPlaceRootKind::This)
    return std::nullopt;
  auto path = fieldPath(body, root, id, true);
  if (!path)
    return std::nullopt;
  path->insert(path->end(), suffix.begin(), suffix.end());
  const auto *type = liveOwnedPathType(program, address, body, root, *path);
  if (path->empty() || !type || type->kind != SemanticType::RawPointer ||
      type->arguments.size() != 1)
    return std::nullopt;
  return FieldOrigin{root, std::move(*path)};
}

[[nodiscard]] std::optional<FieldOrigin> fieldOriginForPlace(
    const MirProgram *program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, MirPlaceId source) {
  const auto *place = body.findPlace(source);
  if (!place)
    return std::nullopt;
  const bool receiver = place->root == MirPlaceRootKind::This;
  const MirPlaceId root = receiver ? aliases.canonicalPlace(thisRoot(body))
                                   : aggregateRoot(body, aliases, source);
  if (!receiver && !root)
    return std::nullopt;
  const auto path = fieldPath(body, root, source);
  if (!path || !liveScalarPath(program, address, body, root, *path))
    return std::nullopt;
  return FieldOrigin{.root = root, .path = *path};
}

[[nodiscard]] std::optional<FieldOrigin> receiverFieldOrigin(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state,
    const MirInstruction &instruction, const FieldPath &path) {
  if (!instruction.receiver)
    return std::nullopt;
  const MirPlaceId receiver =
      objectOriginForOperand(body, aliases, state, *instruction.receiver);
  return normalizedFieldOrigin(program, address, body, aliases, receiver, path);
}

[[nodiscard]] std::optional<FieldOrigin>
normalizedFieldOrigin(const MirProgram &program, MirBodyAddress address,
                      const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      MirPlaceId receiver, const FieldPath &path) {
  const auto *place = body.findPlace(receiver);
  if (!place || !liveScalarPath(&program, address, body, receiver, path))
    return std::nullopt;
  FieldOrigin origin{.root = receiver, .path = path};
  if (place->root == MirPlaceRootKind::This ||
      place->root == MirPlaceRootKind::Binding) {
    const auto root =
        aliases.canonicalPlace(place->root == MirPlaceRootKind::This
                                   ? thisRoot(body)
                                   : rootForBinding(body, place->binding));
    const auto prefix = fieldPath(body, root, receiver, true);
    if (!prefix)
      return std::nullopt;
    origin.root = root;
    origin.path = *prefix;
    origin.path.insert(origin.path.end(), path.begin(), path.end());
  }
  if (!liveScalarPath(&program, address, body, origin.root, origin.path))
    return std::nullopt;
  return origin;
}

void preserveLiveScalarFactsForConstruction(const MirProgram *program,
                                            MirBodyAddress address,
                                            const MirBody &body,
                                            AbstractState &state) {
  // The sealed operation requires vacant, nonconflicting final storage. Its
  // structural form invokes no constructor/user code, so it cannot overwrite an
  // already live non-byte scalar place in a valid program. Byte/array storage
  // may provide an object's backing representation and is not preserved.
  retireAllTagMemory(state);
  std::erase_if(state.integerPlaces, [&](const auto &entry) {
    return !liveScalarPath(program, address, body, entry.first);
  });
  for (auto &[root, object] : state.objects) {
    std::erase_if(object.integers, [&](const auto &entry) {
      return !liveScalarPath(program, address, body, root, entry.first);
    });
    object.elements.reset();
    object.elementIntegers.clear();
    object.scalarPointees.clear();
    object.prefixes.clear();
  }
  state.arrayElements.clear();
  state.aggregateElements.clear();
  state.aggregateElementIntegers.clear();
  state.loadedOrigins.clear();
  state.fieldOrigins.clear();
  std::erase_if(state.entryRelativeFields, [&](const auto &entry) {
    return !liveScalarPath(program, address, body, 0, entry.first);
  });
  std::erase_if(state.storedRelativeMetadata, [&](const auto &entry) {
    return !liveScalarPath(program, address, body, entry.first.root,
                           entry.first.path);
  });
  state.entryRelativeValues.clear();
  preserveEntryPointerIdentities(body, state, true);
  state.aggregateOrigins.clear();
  state.objectValues.clear();
  state.hasOpaqueEffects = true;
  state.liveMemoryBarrier = std::max(
      state.liveMemoryBarrier, LiveMemoryBarrier::VacantStructuralConstruction);
}

[[nodiscard]] std::vector<FieldOrigin> liveScalarFields(
    const MirProgram *program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const AbstractState &state) {
  std::vector<FieldOrigin> result;
  const auto retain = [&](FieldOrigin field) {
    // Omitted relations lose precision. Never substitute a larger region or
    // use an interval of field identities when the budget is exhausted.
    if (result.size() < 64 &&
        std::find(result.begin(), result.end(), field) == result.end())
      result.push_back(std::move(field));
  };
  for (const auto &[root, object] : state.objects)
    for (const auto &[path, fact] : object.integers) {
      (void)fact;
      if (liveScalarPath(program, address, body, root, path))
        retain({root, path});
    }
  for (const auto &[place, fact] : state.integerPlaces) {
    (void)fact;
    if (const auto field =
            fieldOriginForPlace(program, address, body, aliases, place))
      retain(*field);
  }
  return result;
}

[[nodiscard]] bool independentValueParameter(const MirProgram *program,
                                             MirBodyAddress address,
                                             const MirPlace &place) {
  if (!program || place.root != MirPlaceRootKind::Binding || !place.binding ||
      place.traits.containsBorrowedState)
    return false;
  // The selected formal, not a reference's projected pointee type, proves
  // that this body owns independent parameter storage. Callers still prove
  // the particular scalar/generated operation touches only that storage.
  return parameterOrdinal(*program, address, place).has_value() &&
         (isMirScalarValueType(program, place.type) ||
          place.type.kind == SemanticType::Class);
}

void invalidateValueStorage(const MirProgram *program, MirBodyAddress address,
                            const MirBody &body,
                            const MirPlaceAliasEscapeAnalysis &aliases,
                            AbstractState &state, MirPlaceId source,
                            bool passiveLocalDrop = false,
                            bool movedResultRetirement = false) {
  const auto *place = body.findPlace(source);
  std::map<MirPlaceId, ObjectFact> receivers;
  std::map<MirPlaceId, IntegerFact> fields;
  EntryRelativeFields updates;
  ConstructedScalars pointees;
  std::map<FieldOrigin, ScalarAddress> receiverPointers;
  // The existing formal profile requires the exact by-value signature. A
  // passive drop may additionally retire independent local storage, witnessed
  // by its unprojected owning initialization. Reference/payload projections,
  // initially available inputs and synthesized field bindings do not qualify.
  const bool independentLocal =
      passiveLocalDrop && place &&
      (address.kind == MirBodyKind::Function ||
       address.kind == MirBodyKind::Constructor) &&
      place->root == MirPlaceRootKind::Binding && place->binding &&
      place->projections.empty() && !place->initiallyAvailable &&
      !place->traits.containsBorrowedState &&
      place->type.kind != SemanticType::Reference &&
      rootForBinding(body, place->binding) == source &&
      std::any_of(
          body.blocks.begin(), body.blocks.end(), [&](const auto &block) {
            return std::any_of(
                block.instructions.begin(), block.instructions.end(),
                [&](const auto &initialization) {
                  return !initialization.tombstone &&
                         initialization.kind ==
                             MirInstructionKind::Initialize &&
                         initialization.destination == source &&
                         initialization.operands.size() == 1 &&
                         initialization.operands.front().type == place->type;
                });
          });
  const bool independentTemporary =
      place && place->root == MirPlaceRootKind::Temporary &&
      place->projections.empty() && !place->initiallyAvailable &&
      !place->traits.containsBorrowedState;
  const bool independentMovedResult =
      movedResultRetirement && place &&
      place->root == MirPlaceRootKind::Value && place->value &&
      place->projections.empty() && !place->initiallyAvailable &&
      !place->traits.containsBorrowedState &&
      place->type.kind == SemanticType::Class;
  if (place &&
      (independentLocal || independentTemporary || independentMovedResult ||
       independentValueParameter(program, address, *place))) {
    // Structural movement/cleanup of independent value storage cannot write
    // an owned receiver field. Retain entry pointer identities, not addresses
    // observed after retargeting to storage that might now be retired.
    for (const auto &[field, pointer] : state.fieldAddresses) {
      const auto *root = body.findPlace(field.root);
      if ((!field.root || (root && root->root == MirPlaceRootKind::This)) &&
          pointer.kind != AddressOriginKind::ExistingPlace &&
          !pointer.observation)
        receiverPointers.emplace(field, pointer);
    }
    for (const auto &[pointer, fact] : state.constructedScalars)
      if (pointer.kind != AddressOriginKind::ExistingPlace &&
          !pointer.observation)
        pointees.emplace(pointer, fact);
    updates = state.entryRelativeFields;
    std::erase_if(updates, [&](const auto &entry) {
      return !liveScalarPath(program, address, body, 0, entry.first);
    });
    for (const auto &[root, object] : state.objects) {
      const auto *storage = body.findPlace(root);
      if (root && (!storage || storage->root != MirPlaceRootKind::This))
        continue;
      ObjectFact receiver = object;
      std::erase_if(receiver.integers, [&](const auto &entry) {
        return !liveScalarPath(program, address, body, root, entry.first);
      });
      receiver.elements.reset();
      receiver.elementIntegers.clear();
      std::erase_if(receiver.scalarPointees, [&](const auto &entry) {
        return !receiverPointers.contains({root, entry.first.pointer});
      });
      std::erase_if(receiver.prefixes, [&](const auto &entry) {
        return !receiverPointers.contains({root, entry.first.pointer}) ||
               !receiver.integers.contains(entry.first.end);
      });
      receivers.emplace(root, std::move(receiver));
    }
    for (const auto &[root, fact] : state.integerPlaces)
      if (const auto *storage = body.findPlace(root);
          storage && storage->root == MirPlaceRootKind::This &&
          liveScalarPath(program, address, body, root))
        fields.emplace(root, fact);
  }
  invalidatePlaceRoot(body, aliases, state, source);
  for (auto &[root, object] : receivers)
    state.objects.insert_or_assign(root, std::move(object));
  for (auto &[root, fact] : fields)
    state.integerPlaces.insert_or_assign(root, std::move(fact));
  state.entryRelativeFields.insert(updates.begin(), updates.end());
  state.fieldAddresses.insert(receiverPointers.begin(), receiverPointers.end());
  for (auto &[pointer, fact] : pointees)
    publishConstructedScalar(state, pointer, std::move(fact));
}

// A generated move may stage a cleanup-owning shell without executing its
// destructor. Only inaccessible scalar value metadata crosses that staging;
// neither the raw pointers nor any storage they designate acquire a fact.
[[nodiscard]] bool
isolatedMetadataMove(const MirProgram &program, const MirBody &body,
                     const MirPlaceAliasEscapeAnalysis &aliases,
                     const MirInstruction &instruction,
                     const ClosedCallRound *round) {
  if (!round || !round->localCaptures || !round->localCaptures->valid ||
      instruction.tombstone || instruction.kind != MirInstructionKind::Move ||
      !instruction.result || instruction.destination || instruction.receiver ||
      instruction.operands.size() != 1 || instruction.rawMemoryAccess ||
      instruction.unsafeOperation != UnsafeOperationKind::None ||
      instruction.operation != MirOperation::None ||
      (instruction.intrinsic != IntrinsicKind::None &&
       instruction.intrinsic != IntrinsicKind::Move) ||
      instruction.synchronization.kind != SynchronizationOperationKind::None ||
      instruction.hostedStartupOperation ||
      instruction.operands.front().kind != MirOperandKind::Move ||
      instruction.operands.front().type != instruction.info.type ||
      instruction.info.type.kind != SemanticType::Class ||
      std::any_of(instruction.lifecycle.begin(), instruction.lifecycle.end(),
                  [](const MirLifecycleEvent &event) {
                    return event.kind != MirLifecycleEventKind::Initialize &&
                           event.kind != MirLifecycleEventKind::Move &&
                           event.kind != MirLifecycleEventKind::Reparent &&
                           event.kind != MirLifecycleEventKind::TransferOut;
                  }))
    return false;
  const auto *source = body.findPlace(instruction.operands.front().place);
  if (!source || source->root != MirPlaceRootKind::Binding ||
      !source->binding || !source->projections.empty() ||
      source->traits.containsBorrowedState ||
      round->localCaptures->mayBeCapturedBefore(source->binding,
                                                instruction.id))
    return false;
  // Restrict the already verified generated relocation to ordinary records.
  // Native capabilities, inline manual storage and open layouts need their
  // own storage/capture analysis and are not inferred from a move trait.
  std::set<HirClassInstanceId> visiting;
  std::size_t budget = 64;
  const auto plain = [&](const auto &self, const SemanticType &type) -> bool {
    if (budget == 0)
      return false;
    --budget;
    if (isMirScalarValueType(&program, type))
      return true;
    if (type.kind != SemanticType::Class)
      return false;
    const MirClassInstance *owner =
        findClass(program, type, MirClassTypeMatch::Unique);
    if (!owner ||
        owner->compilerCapability != CompilerCapabilityTypeKind::None ||
        owner->moveConstructor != SpecialMemberStatus::Generated ||
        owner->traits.containsBorrowedState || owner->unionLayout ||
        owner->polymorphic || owner->abstract || owner->cOpaqueHandle ||
        !owner->bases.empty() || !owner->structuralBases.empty() ||
        !visiting.insert(owner->id).second)
      return false;
    const bool result = std::all_of(
        owner->declaredFields.begin(), owner->declaredFields.end(),
        [&](const auto &field) {
          return field.field && field.symbol && self(self, field.type);
        });
    visiting.erase(owner->id);
    return result;
  };
  if (!plain(plain, instruction.info.type) ||
      mirTypeMoveRelocationKind(program, instruction.info.type) ==
          RelocationKind::Unavailable)
    return false;
  const MirInstruction *publication = nullptr;
  std::size_t usesRemaining = 4096;
  for (const auto &block : body.blocks) {
    if (block.terminator.value &&
        block.terminator.value->kind == MirOperandKind::Value &&
        block.terminator.value->value == *instruction.result)
      return false;
    for (const auto &use : block.instructions) {
      if (usesRemaining == 0)
        return false;
      --usesRemaining;
      if (use.receiver && use.receiver->kind == MirOperandKind::Value &&
          use.receiver->value == *instruction.result)
        return false;
      for (const auto &operand : use.operands)
        if (operand.kind == MirOperandKind::Value &&
            operand.value == *instruction.result) {
          if (publication || !use.destination || use.operands.size() != 1 ||
              (use.kind != MirInstructionKind::Initialize &&
               use.kind != MirInstructionKind::Assign) ||
              use.rawMemoryAccess ||
              use.unsafeOperation != UnsafeOperationKind::None ||
              aliases.relation(source->id, *use.destination) !=
                  MirAliasRelation::NoAlias)
            return false;
          publication = &use;
        }
    }
  }
  return publication != nullptr;
}

[[nodiscard]] bool scalarResultMove(const MirProgram *program,
                                    const MirInstruction &instruction,
                                    const MirBody &body) {
  if (instruction.kind != MirInstructionKind::Move || !instruction.result ||
      instruction.destination || instruction.operands.size() != 1 ||
      instruction.operands.front().kind != MirOperandKind::Move ||
      instruction.operation != MirOperation::None || instruction.receiver ||
      !instruction.lifecycle.empty() || instruction.rawMemoryAccess ||
      instruction.unsafeOperation != UnsafeOperationKind::None ||
      !isMirScalarValueType(program, instruction.info.type))
    return false;
  const auto *source = body.findPlace(instruction.operands.front().place);
  const auto effect = effects(instruction);
  return source && source->type == instruction.info.type &&
         instruction.operands.front().type == source->type &&
         !source->traits.containsBorrowedState && !effect.readsUnknownMemory &&
         !effect.writesUnknownMemory && !effect.invokesUserCode &&
         !effect.invokesRuntime && !effect.maySynchronize;
}

// Constructing an ordinary record in vacant final storage with an exact source
// constructor applies that constructor's closed summary. Its exit field facts
// become constructed cells at the exact pointee; vacant storage cannot
// overwrite a live object. A pending summary postpones the caller like any
// other closed call, and an unsupported one keeps the general barrier.
[[nodiscard]] bool applyClosedObjectConstruction(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const MirBlock &block, const MirInstruction &instruction,
    AbstractState &state, ClosedCallRound *closedCalls,
    MirBodyAddress address) {
  if (closedCalls == nullptr)
    return false;
  const MirProgram *program = &closedCalls->program;
  const auto target = closedObjectConstructTarget(*program, instruction);
  if (!target)
    return false;
  const auto pointer =
      scalarAddressForOperand(body, state, instruction.operands.front());
  MirInstruction constructor = instruction;
  constructor.kind = MirInstructionKind::Construct;
  constructor.intrinsic = IntrinsicKind::None;
  constructor.unsafeOperation = UnsafeOperationKind::None;
  // The owner witness is a lifetime input, not a source constructor argument.
  const std::size_t offset =
      instruction.intrinsic == IntrinsicKind::ObjectConstructOwned ? 2 : 1;
  constructor.operands.erase(constructor.operands.begin(),
                             constructor.operands.begin() + offset);
  constructor.info.type = instruction.operands.front().type.arguments.front();
  if (!applyClosedCall(body, aliases, block, constructor, state, closedCalls,
                       address))
    return false;
  const auto summary = closedCalls->summaries.find(*target);
  if (!state.reachable || summary == closedCalls->summaries.end() ||
      !summary->second.complete)
    return true;
  preserveLiveScalarFactsForConstruction(program, address, body, state);
  const auto &constructed = summary->second.constructed;
  if (!pointer || !constructed.observed || !constructed.fact)
    return true;
  const auto disjoint =
      liveScalarFields(program, address, body, aliases, state);
  for (const auto &[path, field] : constructed.fact->integers) {
    auto cell = projectPointee(program, body, *pointer, path);
    const auto *type = cell ? addressPointeeType(body, *cell) : nullptr;
    if (path.empty() || !type || field.domain.width <= 8 ||
        constantIntegerDomain(*type) != field.domain)
      continue;
    auto fact = field;
    stabilize(fact);
    fact = rebased(std::move(fact), block.id, instruction.id);
    fact.evidence = merged(fact.evidence, pointer->evidence);
    add(fact.evidence, block.id);
    addInstruction(fact.evidence, instruction.id);
    publishConstructedScalar(
        state, addressKey(*cell),
        ConstructedScalar{std::move(fact), std::nullopt, disjoint});
  }
  return true;
}

void applyInstructionCore(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const MirBlock &block, const MirInstruction &instruction,
    AbstractState &state, const PlaceThresholds *thresholds = nullptr,
    ClosedCallRound *closedCalls = nullptr, MirBodyAddress address = {}) {
  if (!state.reachable || instruction.tombstone) {
    return;
  }
  const MirProgram *program =
      closedCalls == nullptr ? nullptr : &closedCalls->program;
  if (instruction.result) {
    state.stagedMetadata.erase(*instruction.result);
    state.stagedRelativeMetadata.erase(*instruction.result);
    state.valueAlternatives.erase(*instruction.result);
    state.tagPredicates.erase(*instruction.result);
    state.entryRelativeValues.erase(*instruction.result);
    state.scalarAddressValues.erase(*instruction.result);
    // A loop re-executes this definition: the previous iteration's orders
    // describe a value this one replaces.
    eraseOrders(state, *instruction.result);
    if (instruction.loan) {
      state.borrowedAddresses.erase(*instruction.loan);
      state.borrowedRegions.erase(*instruction.loan);
    }
  }
  const auto retireResultFacts = [&] {
    if (!instruction.result)
      return;
    // The same SSA definition executes again on a loop backedge. Facts from
    // its earlier observation do not constrain a new opaque/query result.
    state.integers.erase(*instruction.result);
    state.arrayValues.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
  };
  const auto unknownEffectBarrier = [&] {
    const auto uncaptured = preserveUncapturedLocals(
        program, address, body,
        closedCalls == nullptr ? nullptr : closedCalls->localCaptures,
        instruction, state);
    killUnknownMemory(body, state);
    restoreDifferentWidthFields(state, uncaptured);
    state.hasOpaqueEffects = true;
  };
  const auto effect = effects(instruction);
  if (((effect.writesPlace || effect.initializesValue || effect.dropsValue) &&
       instruction.destination &&
       mayAliasRepresentedGlobal(body, aliases, *instruction.destination)) ||
      std::any_of(instruction.operands.begin(), instruction.operands.end(),
                  [&](const auto &operand) {
                    return operand.kind == MirOperandKind::Move &&
                           mayAliasRepresentedGlobal(body, aliases,
                                                     operand.place);
                  })) {
    state.mayWriteGlobals = true;
    killGlobalAliases(body, state);
  }
  // A completed process-storage success profile never hides an actual
  // synchronization operation. Mark it before specialized transfer handlers;
  // Unknown is monotone through subsequent calls, process operations and joins.
  if (instruction.synchronization.kind != SynchronizationOperationKind::None) {
    unknownEffectBarrier();
    retireResultFacts();
    return;
  }
  // The empty full-expression marker can inherit the source expression's
  // unsafe classification. It does not repeat that expression's operation;
  // its actual Load/Call/Compute instruction already carries the effects.
  // The same holds for checked loan bookkeeping without raw access: keep its
  // observable schedule, but do not repeat the producer's memory operation.
  if (nonMutatingLoanBoundary(body, instruction)) {
    if (instruction.kind == MirInstructionKind::EndBorrow) {
      state.borrowedAddresses.erase(*instruction.loan);
      state.borrowedRegions.erase(*instruction.loan);
    } else if (instruction.kind == MirInstructionKind::Borrow) {
      std::optional<ScalarAddress> pointer;
      // A field reborrow can carry its parent loan as the operand. The
      // child's typed source place owns the projection; the lifetime witness
      // alone never establishes a pointee address.
      if (const auto *loan = body.findLoan(*instruction.loan))
        pointer = borrowedAddressForPlace(program, body, state, loan->source);
      if (!pointer && instruction.operands.size() == 1 &&
          instruction.operands.front().kind == MirOperandKind::Loan)
        if (const auto found =
                state.borrowedAddresses.find(instruction.operands.front().loan);
            found != state.borrowedAddresses.end() &&
            addressPointeeType(body, found->second) &&
            *addressPointeeType(body, found->second) == instruction.info.type)
          pointer = found->second;
      if (!pointer && instruction.operands.size() == 1 &&
          instruction.operands.front().place)
        pointer = borrowedAddressForPlace(program, body, state,
                                          instruction.operands.front().place);
      state.borrowedAddresses.erase(*instruction.loan);
      state.borrowedRegions.erase(*instruction.loan);
      if (pointer) {
        state.borrowedAddresses[*instruction.loan] = *pointer;
      } else {
        // The same typed-source rule relays a region reborrow.
        std::optional<AddressRegion> region;
        if (const auto *loan = body.findLoan(*instruction.loan))
          region = borrowedRegionForPlace(program, body, state, loan->source);
        if (!region && instruction.operands.size() == 1 &&
            instruction.operands.front().kind == MirOperandKind::Loan)
          if (const auto found =
                  state.borrowedRegions.find(instruction.operands.front().loan);
              found != state.borrowedRegions.end() &&
              addressPointeeType(body, found->second.base) &&
              *addressPointeeType(body, found->second.base) ==
                  instruction.info.type)
            region = found->second;
        if (!region && instruction.operands.size() == 1 &&
            instruction.operands.front().place)
          region = borrowedRegionForPlace(program, body, state,
                                          instruction.operands.front().place);
        if (region)
          state.borrowedRegions[*instruction.loan] = std::move(*region);
      }
    }
    return;
  }
  if (inertLifecycleMarker(instruction))
    return;
  // Preparing an already evaluated pointer SSA value does not repeat the
  // source expression's unsafe operation. Keep this exact staging transfer
  // before the raw-operation barrier; the original operation is unchanged.
  if (instruction.kind == MirInstructionKind::CallInput && instruction.result &&
      instruction.operands.size() == 1 &&
      instruction.operands[0].kind == MirOperandKind::Value &&
      instruction.operands[0].type.kind == SemanticType::RawPointer &&
      instruction.info.type.kind == SemanticType::RawPointer &&
      instruction.operands[0].type.arguments ==
          instruction.info.type.arguments &&
      !instruction.rawMemoryAccess && instruction.lifecycle.empty() &&
      !instruction.destination && !instruction.receiver &&
      instruction.operation == MirOperation::None &&
      instruction.intrinsic == IntrinsicKind::None && !effect.writesPlace &&
      !effect.readsUnknownMemory && !effect.writesUnknownMemory &&
      !effect.invokesUserCode && !effect.invokesRuntime &&
      !effect.maySynchronize && !effect.movesValue && !effect.dropsValue) {
    if (auto pointer =
            scalarAddressForOperand(body, state, instruction.operands[0])) {
      add(pointer->evidence, block.id);
      addInstruction(pointer->evidence, instruction.id);
      addValue(pointer->evidence, *instruction.result);
      state.scalarAddressValues[*instruction.result] = std::move(*pointer);
    }
    return;
  }
  if (applyClosedObjectConstruction(body, aliases, block, instruction, state,
                                    closedCalls, address))
    return;
  if (program ? isMirStructuralFinalAddressConstruction(*program, instruction)
              : isMirScalarFinalAddressConstruction(instruction)) {
    const std::size_t offset =
        (instruction.intrinsic == IntrinsicKind::ObjectConstructOwned ||
         instruction.intrinsic == IntrinsicKind::ObjectInitializeOwned)
            ? 2
            : 1;
    std::optional<ScalarAddress> pointer;
    std::optional<IntegerFact> value;
    std::optional<ObjectFact> record;
    std::optional<std::size_t> parameter;
    pointer = scalarAddressForOperand(body, state, instruction.operands[0]);
    // Every scalar leaf shares the vacant-construction effect profile; only
    // an integer pointee also publishes the constructed value.
    const auto integerPointee =
        isMirScalarFinalAddressConstruction(instruction)
            ? constantIntegerDomain(
                  instruction.operands[0].type.arguments.front())
            : std::nullopt;
    if (integerPointee && instruction.operands.size() == offset) {
      // The sealed zero-argument scalar construction value-initializes its
      // exact pointee. This is a successful construction postcondition, not
      // a claim that vacant bytes or neighbouring elements contain zero.
      value = IntegerFact{.domain = *integerPointee, .lower = {}, .upper = {}};
    } else if (instruction.operands.size() == offset + 1 &&
               (integerPointee ||
                !isMirScalarFinalAddressConstruction(instruction))) {
      if (integerPointee) {
        value = integerForOperand(body, state, instruction.operands[offset]);
        parameter = readonlyIntegerParameter(program, address, body,
                                             instruction.operands[offset]);
      } else {
        record = objectForOperand(body, aliases, state,
                                  instruction.operands[offset]);
        parameter = readonlyRecordParameter(program, address, body,
                                            instruction.operands[offset]);
      }
    }
    preserveLiveScalarFactsForConstruction(program, address, body, state);
    // Byte scalars can be backing representation for later construction, so
    // this live-object profile deliberately does not retain them.
    if (pointer && value && value->domain.width > 8) {
      value->evidence = merged(value->evidence, pointer->evidence);
      add(value->evidence, block.id);
      addInstruction(value->evidence, instruction.id);
      publishConstructedScalar(
          state, addressKey(*pointer),
          ConstructedScalar{
              *value, parameter,
              liveScalarFields(program, address, body, aliases, state)});
    }
    if (pointer && record) {
      const auto disjoint =
          liveScalarFields(program, address, body, aliases, state);
      for (const auto &[path, field] : record->integers) {
        auto cell = projectPointee(program, body, *pointer, path);
        const auto *type = cell ? addressPointeeType(body, *cell) : nullptr;
        if (path.empty() || !type || field.domain.width <= 8 ||
            constantIntegerDomain(*type) != field.domain)
          continue;
        auto fact = rebased(field, block.id, instruction.id,
                            instruction.operands[offset].value,
                            instruction.operands[offset].place);
        fact.evidence = merged(fact.evidence, pointer->evidence);
        add(fact.evidence, block.id);
        addInstruction(fact.evidence, instruction.id);
        publishConstructedScalar(
            state, addressKey(*cell),
            ConstructedScalar{std::move(fact), parameter, disjoint,
                              parameter ? path : FieldPath{}});
      }
    }
    return;
  }
  if (inertRawAddressOperation(instruction)) {
    // Address arithmetic/conversion neither observes nor modifies a pointee.
    // An exact nonnegative element displacement preserves typed identity, but
    // establishes no extent, lifetime or initialized-element coverage.
    if (instruction.operands.size() == 1 &&
        instruction.info.type.kind == SemanticType::RawPointer &&
        instruction.info.type.arguments.size() == 1 &&
        instruction.operands[0].type.kind == SemanticType::RawPointer &&
        instruction.operands[0].type.arguments ==
            instruction.info.type.arguments &&
        (instruction.intrinsic == IntrinsicKind::RawPointerConversion ||
         instruction.operation == MirOperation::Convert)) {
      if (auto pointer =
              scalarAddressForOperand(body, state, instruction.operands[0])) {
        add(pointer->evidence, block.id);
        addInstruction(pointer->evidence, instruction.id);
        addValue(pointer->evidence, *instruction.result);
        state.scalarAddressValues[*instruction.result] = std::move(*pointer);
      }
    } else if ((instruction.operation == MirOperation::PointerAdd ||
                instruction.operation == MirOperation::PointerSubtract) &&
               instruction.operands.size() == 2) {
      auto pointer =
          scalarAddressForOperand(body, state, instruction.operands[0]);
      const auto offset =
          integerForOperand(body, state, instruction.operands[1]);
      if (pointer && offset && !offset->lower.negative &&
          instruction.info.type.kind == SemanticType::RawPointer &&
          instruction.info.type.arguments ==
              instruction.operands[0].type.arguments) {
        const auto relative =
            entryRelativeValue(state, instruction.operands[1]);
        if (relative && !pointer->index &&
            instruction.operation == MirOperation::PointerAdd) {
          pointer->index =
              EntryIndex{relative->field, relative->domain, relative->offset};
          pointer->evidence = merged(pointer->evidence, relative->evidence);
        } else if (const auto parameter = readonlyIntegerParameter(
                       program, address, body, instruction.operands[1]);
                   parameter && !pointer->index &&
                   instruction.operation == MirOperation::PointerAdd) {
          pointer->index = EntryIndex{{}, offset->domain, {}, parameter};
        } else if (singleton(*offset)) {
          pointer = offsetAddress(*pointer, offset->lower.magnitude,
                                  instruction.operation ==
                                      MirOperation::PointerSubtract);
        } else {
          pointer.reset();
        }
        if (pointer) {
          pointer->evidence = merged(pointer->evidence, offset->evidence);
          add(pointer->evidence, block.id);
          addInstruction(pointer->evidence, instruction.id);
          addValue(pointer->evidence, *instruction.result);
          state.scalarAddressValues[*instruction.result] = std::move(*pointer);
        }
      }
    }
    state.integers.erase(*instruction.result);
    state.arrayValues.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
    state.fieldOrigins.erase(*instruction.result);
    return;
  }
  if (ownerWitnessFormation(body, instruction)) {
    if (auto pointer =
            scalarAddressForOperand(body, state, instruction.operands[0])) {
      add(pointer->evidence, block.id);
      addInstruction(pointer->evidence, instruction.id);
      addValue(pointer->evidence, *instruction.result);
      state.borrowedAddresses[*instruction.loan] = *pointer;
    }
    state.integers.erase(*instruction.result);
    state.arrayValues.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
    state.loadedOrigins.erase(*instruction.result);
    state.fieldOrigins.erase(*instruction.result);
    state.aggregateOrigins.erase(*instruction.result);
    return;
  }
  if (const auto width = processScalarWriteWidth(program, instruction)) {
    preserveProcessStorageScalars(
        program, address, body, state,
        *width ? LiveMemoryBarrier::ProcessStorageWithStatus32
               : LiveMemoryBarrier::ProcessStorage);
    retireResultFacts();
    return;
  }

  if (instruction.unsafeOperation == UnsafeOperationKind::DeclaredUnsafeCall &&
      !instruction.rawMemoryAccess &&
      applyClosedCall(body, aliases, block, instruction, state, closedCalls,
                      address)) {
    // An unsafe declaration requires caller obligations; it does not replace
    // the exact source body's execution/effect authority. Its actual raw
    // operations still hit the per-instruction barrier in that body.
    return;
  }
  if (instruction.rawMemoryAccess ||
      instruction.unsafeOperation != UnsafeOperationKind::None) {
    // A typed read through an exact address-of can use that place's current
    // value. A loan witness is never an address identity. Keep the raw load
    // itself, its unsafe obligation and the opaque call boundary; this is
    // solely a local value fact, not permission to speculate or remove it.
    if (instruction.kind == MirInstructionKind::Load && instruction.result &&
        instruction.operands.size() == 1 && instruction.rawMemoryAccess &&
        instruction.unsafeOperation == UnsafeOperationKind::RawDereference &&
        instruction.lifecycle.empty() && !effect.writesPlace &&
        !effect.writesUnknownMemory && !effect.invokesUserCode &&
        !effect.maySynchronize &&
        constantIntegerDomain(instruction.info.type)) {
      const auto *place = body.findPlace(instruction.operands.front().place);
      if (place && place->root == MirPlaceRootKind::Value &&
          place->projections.size() == 1 &&
          place->projections.front().kind ==
              MirProjectionKind::RawDereference) {
        const auto found = state.scalarAddressValues.find(place->value);
        if (found != state.scalarAddressValues.end() &&
            place->type == instruction.info.type) {
          if (auto value =
                  integerAtAddress(body, state, found->second,
                                   instruction.info.type, program, address)) {
            value->evidence = merged(value->evidence, found->second.evidence);
            state.integers[*instruction.result] =
                rebased(std::move(*value), block.id, instruction.id,
                        *instruction.result, place->id);
            state.hasOpaqueEffects = true;
            return;
          }
        }
      }
    }
    // Other raw operations have no supported load/store transfer and cannot
    // establish an effect-closed invocation. Earlier contextual facts remain
    // useful, but later mutable memory is unknown.
    // Handle this before the ordinary Load/Assign transfer paths as well as
    // Compute. Immutable SSA facts established earlier remain immutable.
    unknownEffectBarrier();
    if (instruction.result) {
      state.integers.erase(*instruction.result);
      state.arrayValues.erase(*instruction.result);
      state.objectValues.erase(*instruction.result);
    }
    return;
  }
  if (scalarResultMove(program, instruction, body)) {
    const auto &source = instruction.operands.front();
    const auto fact =
        integerForPlace(body, state, aliases.canonicalPlace(source.place));
    // Movement retires the source. Do not retain place-derived origins or
    // make a later source read usable; only the independent result SSA value
    // receives the old scalar envelope. Exact by-value scalar parameters
    // cannot overlap owned receiver fields, including an unmaterialized This.
    invalidateValueStorage(program, address, body, aliases, state,
                           source.place);
    state.loadedOrigins.erase(*instruction.result);
    state.fieldOrigins.erase(*instruction.result);
    state.aggregateOrigins.erase(*instruction.result);
    state.arrayValues.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
    state.integers.erase(*instruction.result);
    if (fact)
      state.integers[*instruction.result] = rebased(
          *fact, block.id, instruction.id, *instruction.result, source.place);
    return;
  }
  const bool metadataMove =
      program &&
      isolatedMetadataMove(*program, body, aliases, instruction, closedCalls);
  if (program &&
      (isMirStructuralValueTransfer(*program, instruction) || metadataMove)) {
    const auto &source = instruction.operands.front();
    auto object = objectForOperand(body, aliases, state, source);
    auto relative = metadataMove
                        ? relativeMetadataForOperand(*program, address, body,
                                                     aliases, state, source)
                        : EntryRelativeFields{};

    if (object) {
      object->scalarPointees.clear();
      object->prefixes.clear();
      if (metadataMove) {
        object->elements.reset();
        object->elementIntegers.clear();
      }
    }
    // Prepared values own an independent snapshot. In particular a later
    // argument may modify the source without modifying this earlier copy.
    // Movement retires its old place; no source correlation crosses transport.
    if (source.kind == MirOperandKind::Move && source.place)
      invalidateValueStorage(program, address, body, aliases, state,
                             source.place);
    if (instruction.destination)
      invalidatePlaceRoot(body, aliases, state, *instruction.destination,
                          instruction.kind == MirInstructionKind::CallInput);
    state.loadedOrigins.erase(*instruction.result);
    state.fieldOrigins.erase(*instruction.result);
    state.aggregateOrigins.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
    if (!relative.empty() && state.stagedRelativeMetadata.size() < 64)
      state.stagedRelativeMetadata[*instruction.result] = std::move(relative);
    if (object) {
      if (metadataMove && state.stagedMetadata.size() < 64)
        state.stagedMetadata[*instruction.result] = *object;
      state.objectValues[*instruction.result] = *object;
      if (instruction.destination)
        seedObjectFact(body, aliases, *instruction.destination, *object, state);
    }
    return;
  }
  if (program && isMirStructuralPayloadExtraction(*program, instruction) &&
      !effect.writesUnknownMemory && !effect.invokesUserCode &&
      !effect.maySynchronize) {
    // Extracting a passive payload retires its exact source storage. It is
    // not an unknown write to unrelated objects. Keep no payload, pointer or
    // variant provenance in the result; variant/lifetime validation remains
    // owned by verified MIR.
    invalidateValueStorage(program, address, body, aliases, state,
                           instruction.operands.front().place);
    state.integers.erase(*instruction.result);
    state.arrayValues.erase(*instruction.result);
    state.objectValues.erase(*instruction.result);
    state.loadedOrigins.erase(*instruction.result);
    state.fieldOrigins.erase(*instruction.result);
    state.aggregateOrigins.erase(*instruction.result);
    return;
  }
  if (instruction.kind == MirInstructionKind::Compute) {
    if (instruction.result)
      state.fieldOrigins.erase(*instruction.result);
    // Compute is a representation kind, not a purity promise. An extended
    // operation must not carry old place facts across newly classified memory,
    // lifecycle, or synchronization effects just because no scalar transfer
    // function recognizes it yet.
    const MirEffectTraits effect = effects(instruction);
    if (effect.writesPlace || effect.writesUnknownMemory ||
        effect.invokesUserCode || effect.maySynchronize) {
      unknownEffectBarrier();
      if (instruction.result) {
        state.integers.erase(*instruction.result);
        state.arrayValues.erase(*instruction.result);
      }
      return;
    }
    if (const std::optional<IntegerFact> fact =
            computeIntegerFact(body, state, instruction)) {
      state.integers[*instruction.result] = *fact;
    } else if (instruction.result &&
               instruction.operation == MirOperation::Convert &&
               instruction.operands.size() == 1) {
      const auto source =
          integerForOperand(body, state, instruction.operands.front());
      const auto target = constantIntegerDomain(instruction.info.type);
      if (source && target)
        if (const auto converted =
                successfulConvertedIntegerFact(*source, *target))
          state.integers[*instruction.result] = rebased(
              *converted, block.id, instruction.id, *instruction.result);
    }
    if (instruction.result && instruction.operands.size() == 1 &&
        instruction.info.type.kind == SemanticType::RawPointer &&
        instruction.info.type.arguments.size() == 1) {
      std::optional<ScalarAddress> origin;
      if (instruction.operation == MirOperation::AddressOf) {
        const auto *place = body.findPlace(instruction.operands.front().place);
        if (place &&
            (place->root == MirPlaceRootKind::Binding ||
             place->root == MirPlaceRootKind::This) &&
            std::all_of(place->projections.begin(), place->projections.end(),
                        [](const auto &projection) {
                          return projection.kind == MirProjectionKind::Field;
                        }) &&
            constantIntegerDomain(place->type) &&
            place->type == instruction.info.type.arguments.front())
          origin = ScalarAddress{.place = place->id};
      } else if (instruction.operation == MirOperation::Identity ||
                 (instruction.operation == MirOperation::Convert &&
                  instruction.operands.front().type.kind ==
                      SemanticType::RawPointer &&
                  instruction.operands.front().type.arguments ==
                      instruction.info.type.arguments)) {
        origin =
            scalarAddressForOperand(body, state, instruction.operands.front());
      }
      if (origin) {
        add(origin->evidence, block.id);
        addInstruction(origin->evidence, instruction.id);
        addValue(origin->evidence, *instruction.result);
        addPlace(origin->evidence, origin->place);
        state.scalarAddressValues[*instruction.result] = std::move(*origin);
      }
    }
    if (auto relative = computeEntryRelative(body, state, instruction,
                                             instruction.operation)) {
      add(relative->evidence, block.id);
      addInstruction(relative->evidence, instruction.id);
      addValue(relative->evidence, *instruction.result);
      state.entryRelativeValues[*instruction.result] = std::move(*relative);
    }
    if (const std::optional<IntegerFact> elements =
            aggregateArrayFact(body, state, instruction)) {
      state.arrayValues[*instruction.result] = *elements;
    }
    if (instruction.result && instruction.operation == MirOperation::Identity &&
        instruction.operands.size() == 1 &&
        instruction.operands.front().kind == MirOperandKind::Value) {
      const auto origin =
          state.loadedOrigins.find(instruction.operands.front().value);
      if (origin != state.loadedOrigins.end()) {
        state.loadedOrigins[*instruction.result] = origin->second;
      }
      if (const auto field =
              state.fieldOrigins.find(instruction.operands.front().value);
          field != state.fieldOrigins.end())
        state.fieldOrigins[*instruction.result] = field->second;
      const auto aggregateOrigin =
          state.aggregateOrigins.find(instruction.operands.front().value);
      if (aggregateOrigin != state.aggregateOrigins.end()) {
        state.aggregateOrigins[*instruction.result] = aggregateOrigin->second;
      }
      const auto object =
          state.objectValues.find(instruction.operands.front().value);
      if (object != state.objectValues.end()) {
        state.objectValues[*instruction.result] = object->second;
      }
    }
    return;
  }
  if (instruction.kind == MirInstructionKind::CallInput && instruction.result &&
      instruction.operands.size() == 1) {
    state.fieldOrigins.erase(*instruction.result);
    const MirOperand &source = instruction.operands.front();
    if (source.type == instruction.info.type ||
        (source.type.kind == SemanticType::RawPointer &&
         instruction.info.type.kind == SemanticType::RawPointer &&
         source.type.arguments == instruction.info.type.arguments))
      if (auto origin = scalarAddressForOperand(body, state, source)) {
        addInstruction(origin->evidence, instruction.id);
        addValue(origin->evidence, *instruction.result);
        state.scalarAddressValues[*instruction.result] = std::move(*origin);
      }
    if (source.kind == MirOperandKind::Value &&
        source.type == instruction.info.type)
      if (auto relative = entryRelativeValue(state, source)) {
        addInstruction(relative->evidence, instruction.id);
        addValue(relative->evidence, *instruction.result);
        state.entryRelativeValues[*instruction.result] = std::move(*relative);
      }
    if (const std::optional<IntegerFact> fact =
            integerForOperand(body, state, source)) {
      state.integers[*instruction.result] = rebased(
          *fact, block.id, instruction.id, *instruction.result, source.place);
    }
    if (source.value != 0) {
      if (const auto loaded = state.loadedOrigins.find(source.value);
          loaded != state.loadedOrigins.end()) {
        state.loadedOrigins[*instruction.result] = loaded->second;
      }
      if (const auto field = state.fieldOrigins.find(source.value);
          field != state.fieldOrigins.end())
        state.fieldOrigins[*instruction.result] = field->second;
    } else if (source.place != 0) {
      state.loadedOrigins[*instruction.result] =
          aliases.canonicalPlace(source.place);
    }
    if (const MirPlaceId origin =
            objectOriginForOperand(body, aliases, state, source);
        origin != 0) {
      state.aggregateOrigins[*instruction.result] = origin;
    }
    if (const std::optional<ObjectFact> object =
            objectForOperand(body, aliases, state, source)) {
      state.objectValues[*instruction.result] = *object;
    }
    return;
  }
  if (instruction.kind == MirInstructionKind::Load && instruction.result &&
      instruction.operands.size() == 1) {
    state.fieldOrigins.erase(*instruction.result);
    const MirOperand &source = instruction.operands.front();
    if (source.place != 0) {
      const MirPlaceId sourcePlace = aliases.canonicalPlace(source.place);
      if (instruction.info.type.kind == SemanticType::RawPointer &&
          instruction.info.type.arguments.size() == 1) {
        const auto found = state.scalarAddressPlaces.find(sourcePlace);
        std::optional<ScalarAddress> pointer =
            found == state.scalarAddressPlaces.end()
                ? std::nullopt
                : std::optional{found->second};
        if (!pointer)
          if (const auto field = ownedPointerFieldOrigin(program, address, body,
                                                         aliases, sourcePlace))
            if (const auto stored = state.fieldAddresses.find(*field);
                stored != state.fieldAddresses.end())
              pointer = stored->second;
        const auto *pointee =
            pointer ? addressPointeeType(body, *pointer) : nullptr;
        if (pointee && *pointee == instruction.info.type.arguments.front()) {
          auto origin = *pointer;
          addInstruction(origin.evidence, instruction.id);
          addValue(origin.evidence, *instruction.result);
          addPlace(origin.evidence, sourcePlace);
          state.scalarAddressValues[*instruction.result] = std::move(origin);
        }
      }
      if (const auto path = fieldPath(body, 0, sourcePlace))
        if (const auto found = state.entryRelativeFields.find(*path);
            found != state.entryRelativeFields.end() &&
            constantIntegerDomain(instruction.info.type) ==
                found->second.domain) {
          auto relative = found->second;
          add(relative.evidence, block.id);
          addInstruction(relative.evidence, instruction.id);
          addValue(relative.evidence, *instruction.result);
          addPlace(relative.evidence, sourcePlace);
          state.entryRelativeValues[*instruction.result] = std::move(relative);
        }
      const FixedArrayProjection projected =
          fixedArrayProjection(body, source.place);
      const MirPlaceId arrayPlace =
          aliases.canonicalPlace(projected.arrayPlace);
      const std::optional<IndexedAggregateAccess> indexed =
          indexedAggregateAccess(program, body, aliases, source.place);
      const auto arrayElements = state.arrayElements.find(arrayPlace);
      std::optional<IntegerFact> fact;
      if (const auto pointer =
              borrowedAddressForPlace(program, body, state, source.place)) {
        if (auto value =
                integerAtAddress(body, state, *pointer, instruction.info.type,
                                 program, address)) {
          value->evidence = merged(value->evidence, pointer->evidence);
          fact = std::move(*value);
        }
      } else if (const auto region = borrowedRegionForPlace(
                     program, body, state, source.place)) {
        fact = integerInRegion(body, state, *region, instruction.info.type);
      }
      if (indexed) {
        if (indexed->field.empty()) {
          if (const auto elements = state.aggregateElements.find(indexed->root);
              elements != state.aggregateElements.end()) {
            fact = elements->second;
          }
        } else if (const auto fields =
                       state.aggregateElementIntegers.find(indexed->root);
                   fields != state.aggregateElementIntegers.end()) {
          if (const auto element = fields->second.find(indexed->field);
              element != fields->second.end()) {
            fact = element->second;
          }
        }
      }
      if (!fact && projected.arrayPlace != 0 &&
          arrayElements != state.arrayElements.end()) {
        fact = arrayElements->second;
      }
      if (!fact) {
        fact = integerForPlace(body, state, sourcePlace);
      }
      if (fact) {
        IntegerFact loaded = *fact;
        add(loaded.evidence, block.id);
        addInstruction(loaded.evidence, instruction.id);
        addValue(loaded.evidence, *instruction.result);
        addPlace(loaded.evidence, source.place);
        addPlace(loaded.evidence, projected.arrayPlace);
        state.integers[*instruction.result] = std::move(loaded);
        state.loadedOrigins[*instruction.result] = sourcePlace;
        if (const auto field = fieldOriginForPlace(program, address, body,
                                                   aliases, source.place))
          state.fieldOrigins[*instruction.result] = *field;
      }
      if (const std::optional<IntegerFact> elements =
              arrayForOperand(state, aliases, source)) {
        IntegerFact loaded = *elements;
        add(loaded.evidence, block.id);
        addInstruction(loaded.evidence, instruction.id);
        addValue(loaded.evidence, *instruction.result);
        addPlace(loaded.evidence, source.place);
        state.arrayValues[*instruction.result] = std::move(loaded);
      }
      const MirPlaceId objectRoot = aggregateRoot(body, aliases, source.place);
      if (objectRoot != 0) {
        state.aggregateOrigins[*instruction.result] = objectRoot;
        if (const std::optional<ObjectFact> object =
                extractObjectFact(body, aliases, objectRoot, state)) {
          state.objectValues[*instruction.result] = *object;
        }
      }
    }
    return;
  }
  if ((instruction.kind == MirInstructionKind::Initialize ||
       instruction.kind == MirInstructionKind::Assign ||
       instruction.kind == MirInstructionKind::Move) &&
      instruction.destination && !instruction.operands.empty()) {
    const bool referenceCarrierInitialization =
        initializesReferenceCarrier(body, instruction, program, &state);
    const MirPlaceId destination =
        aliases.canonicalPlace(*instruction.destination);
    const FixedArrayProjection projected =
        fixedArrayProjection(body, *instruction.destination);
    const MirPlaceId arrayPlace = aliases.canonicalPlace(projected.arrayPlace);
    const std::optional<IndexedAggregateAccess> indexed =
        indexedAggregateAccess(program, body, aliases,
                               *instruction.destination);
    const auto previousArray = state.arrayElements.find(arrayPlace);
    const std::optional<IntegerFact> previousElements =
        projected.arrayPlace != 0 && previousArray != state.arrayElements.end()
            ? std::optional<IntegerFact>{previousArray->second}
            : std::nullopt;
    const auto previousAggregate =
        indexed ? state.aggregateElements.find(indexed->root)
                : state.aggregateElements.end();
    const std::optional<IntegerFact> previousAggregateElements =
        indexed && indexed->field.empty() &&
                previousAggregate != state.aggregateElements.end()
            ? std::optional<IntegerFact>{previousAggregate->second}
            : std::nullopt;
    std::optional<IntegerFact> previousAggregateField;
    if (indexed && !indexed->field.empty()) {
      if (const auto fields =
              state.aggregateElementIntegers.find(indexed->root);
          fields != state.aggregateElementIntegers.end()) {
        if (const auto previous = fields->second.find(indexed->field);
            previous != fields->second.end()) {
          previousAggregateField = previous->second;
        }
      }
    }
    const MirOperand &source = instruction.operands.front();
    const auto *physicalDestination = body.findPlace(*instruction.destination);
    const bool independentScalarWrite =
        (instruction.kind == MirInstructionKind::Initialize ||
         instruction.kind == MirInstructionKind::Assign) &&
        physicalDestination &&
        (physicalDestination->root == MirPlaceRootKind::Binding ||
         (instruction.kind == MirInstructionKind::Initialize &&
          physicalDestination->root == MirPlaceRootKind::Temporary)) &&
        physicalDestination->projections.empty() &&
        (constantIntegerDomain(physicalDestination->type) ||
         physicalDestination->type == SemanticType::Bool ||
         physicalDestination->type.kind == SemanticType::RawPointer ||
         floatingScalar(physicalDestination->type)) &&
        !physicalDestination->traits.containsBorrowedState &&
        instruction.lifecycle.empty() && !instruction.rawMemoryAccess &&
        !effect.invokesUserCode && !effect.invokesRuntime &&
        !effect.writesUnknownMemory && !effect.maySynchronize;
    std::map<MirPlaceId, PrefixFacts> retainedPrefixes;
    if (referenceCarrierInitialization || independentScalarWrite)
      for (const auto &[root, object] : state.objects)
        if (!object.prefixes.empty())
          retainedPrefixes.emplace(root, object.prefixes);
    // Writing an independent local scalar cannot retarget a reference;
    // checked references never reseat. Their exact addresses and regions stay.
    const auto retainedBorrows = independentScalarWrite
                                     ? state.borrowedAddresses
                                     : decltype(state.borrowedAddresses){};
    const auto retainedRegions = independentScalarWrite
                                     ? state.borrowedRegions
                                     : decltype(state.borrowedRegions){};
    const auto writtenDomain =
        physicalDestination ? constantIntegerDomain(physicalDestination->type)
                            : std::nullopt;
    const std::optional<unsigned> writtenWidth =
        writtenDomain ? std::optional<unsigned>{writtenDomain->width}
                      : std::nullopt;
    const bool typedScalarWrite =
        (writtenDomain && writtenDomain->width > 8) ||
        (physicalDestination && floatingScalar(physicalDestination->type));
    const auto untouchedFields =
        instruction.kind == MirInstructionKind::Assign && typedScalarWrite &&
                !instruction.rawMemoryAccess &&
                instruction.unsafeOperation == UnsafeOperationKind::None &&
                instruction.lifecycle.empty() && !effect.invokesUserCode &&
                !effect.invokesRuntime && !effect.writesUnknownMemory &&
                !effect.maySynchronize
            ? preserveDifferentWidthFields(program, address, body, state,
                                           writtenWidth)
            : DisjointScalarFields{};
    // The written scalar is the physical destination; its canonical alias
    // representative may be the borrowed owner rather than the referent.
    const bool typedCheckedWrite =
        instruction.kind == MirInstructionKind::Assign && physicalDestination &&
        !instruction.rawMemoryAccess &&
        instruction.unsafeOperation == UnsafeOperationKind::None &&
        instruction.lifecycle.empty() && !effect.invokesUserCode &&
        !effect.invokesRuntime && !effect.writesUnknownMemory &&
        !effect.maySynchronize && typedScalarWrite;
    const auto checkedAddress =
        typedCheckedWrite ? borrowedAddressForPlace(program, body, state,
                                                    *instruction.destination)
                          : std::nullopt;
    // A region reference writes one unknown element of an exact base. It can
    // still join an initialized-prefix envelope, never publish an exact cell.
    const auto checkedRegion =
        typedCheckedWrite && !checkedAddress
            ? borrowedRegionForPlace(program, body, state,
                                     *instruction.destination)
            : std::nullopt;
    const ScalarAddress *checkedBase =
        checkedAddress ? &*checkedAddress
                       : (checkedRegion ? &checkedRegion->base : nullptr);
    // A typed non-byte scalar write cannot replace a live pointer/reference
    // carrier. Retain address identities, not other mutable pointee values.
    // The exact selected cell is republished only on the successful edge.
    const auto savedFieldAddresses =
        checkedBase ? state.fieldAddresses : decltype(state.fieldAddresses){};
    const auto savedBorrowedAddresses =
        checkedBase ? state.borrowedAddresses
                    : decltype(state.borrowedAddresses){};
    const auto savedBorrowedRegions =
        checkedBase ? state.borrowedRegions : decltype(state.borrowedRegions){};
    ConstructedScalars siblingPointees;
    if (checkedAddress && !checkedAddress->subobject.empty()) {
      auto written = addressKey(*checkedAddress);
      for (const auto &[cell, fact] : state.constructedScalars) {
        auto compared = cell;
        compared.subobject = written.subobject;
        const auto prefix =
            std::min(cell.subobject.size(), written.subobject.size());
        if (compared == written && !cell.subobject.empty() &&
            !std::equal(cell.subobject.begin(), cell.subobject.begin() + prefix,
                        written.subobject.begin()))
          siblingPointees.emplace(cell, fact);
      }
    }
    std::optional<IntegerFact> fact =
        source.place != 0
            ? integerForPlace(body, state, aliases.canonicalPlace(source.place))
            : integerForOperand(body, state, source);
    const auto receiverPath = fieldPath(body, 0, destination);
    const auto scalarAddress =
        (instruction.operation == MirOperation::None ||
         instruction.operation == MirOperation::Assign)
            ? scalarAddressForOperand(body, state, source)
            : std::nullopt;
    auto relative = entryRelativeValue(state, source);
    if (compoundCheckedOperation(instruction.operation)) {
      relative.reset();
      if (receiverPath && fact && singleton(*fact) &&
          (instruction.operation == MirOperation::AddAssign ||
           instruction.operation == MirOperation::SubtractAssign)) {
        if (const auto found = state.entryRelativeFields.find(*receiverPath);
            found != state.entryRelativeFields.end() &&
            fact->domain == found->second.domain) {
          auto offset = fact->lower;
          if (instruction.operation == MirOperation::SubtractAssign)
            offset.negative = !offset.negative;
          if (checkedIntegerFits(normalizeCheckedInteger(offset),
                                 {.width = 64, .signedValue = true})) {
            relative = shiftEntryRelative(found->second, offset);
            if (relative)
              relative->evidence = merged(relative->evidence, fact->evidence);
          }
        }
      }
    } else if (instruction.operation != MirOperation::None &&
               instruction.operation != MirOperation::Assign) {
      relative.reset();
    }
    if (compoundCheckedOperation(instruction.operation)) {
      fact = compoundIntegerFact(body, program, address, aliases, state,
                                 instruction);
    }
    if (checkedBase && typedScalarWrite &&
        (instruction.operation == MirOperation::None ||
         instruction.operation == MirOperation::Assign ||
         compoundCheckedOperation(instruction.operation))) {
      // A checked scalar assignment changes an existing live element, not
      // the region's coverage. Prefixes with this exact current base and
      // subobject weakly join the stored value with all previous elements.
      // Owned record fields which neither contain nor lie within the written
      // subobject are other storage of every element and stay unchanged.
      // Different pointer fields are never assumed disjoint.
      const auto disjointSubobject = [&](const FieldPath &other) {
        const auto &written = checkedBase->subobject;
        const auto common = std::min(other.size(), written.size());
        return !written.empty() && !other.empty() &&
               !std::equal(other.begin(), other.begin() + common,
                           written.begin());
      };
      for (const auto &[root, object] : state.objects) {
        for (const auto &[path, envelope] : object.prefixes) {
          const bool joined = path.subobject == checkedBase->subobject &&
                              fact && writtenDomain &&
                              envelope.domain == fact->domain &&
                              fact->domain == *writtenDomain;
          if (!joined && !disjointSubobject(path.subobject))
            continue;
          const auto base = state.fieldAddresses.find({root, path.pointer});
          const auto end = object.integers.find(path.end);
          if (base == state.fieldAddresses.end() || base->second.index ||
              !base->second.subobject.empty() || end == object.integers.end() ||
              end->second.domain.width == writtenWidth)
            continue;
          auto compared = addressKey(*checkedBase);
          compared.index.reset();
          compared.elementOffset = base->second.elementOffset;
          compared.subobject.clear();
          if (compared != addressKey(base->second))
            continue;
          auto updated = joined ? joinedElementFact(envelope, *fact) : envelope;
          updated.evidence = merged(updated.evidence, checkedBase->evidence);
          addInstruction(updated.evidence, instruction.id);
          retainedPrefixes[root].insert_or_assign(path, std::move(updated));
        }
      }
    }
    const std::optional<IntegerFact> sourceArray =
        arrayForOperand(state, aliases, source);
    // A scalar field load is not a copy of its enclosing aggregate. Its
    // origin place still identifies that owner for alias invalidation, but
    // only an aggregate value can transport an aggregate postcondition.
    const auto &sourceValueType = source.type.kind == SemanticType::Reference &&
                                          !source.type.arguments.empty()
                                      ? source.type.arguments.front()
                                      : source.type;
    std::optional<ObjectFact> sourceObject =
        sourceValueType.kind == SemanticType::Class ||
                sourceValueType.kind == SemanticType::Array
            ? objectForOperand(body, aliases, state, source)
            : std::nullopt;
    auto sourceRelative =
        program && source.kind == MirOperandKind::Value
            ? relativeMetadataForOperand(*program, address, body, aliases,
                                         state, source)
            : EntryRelativeFields{};
    state.stagedMetadata.erase(source.value);
    state.stagedRelativeMetadata.erase(source.value);
    const auto *producer = source.kind == MirOperandKind::Value
                               ? definingInstruction(body, source.value)
                               : nullptr;
    // A binding which reparents the constructor result's own drop obligation
    // adopts that SSA object; no copy or move constructor runs in between.
    const bool adoptsConstructedResult =
        producer && producer->successResultDrop && !producer->destination &&
        std::count_if(instruction.lifecycle.begin(),
                      instruction.lifecycle.end(),
                      [&](const MirLifecycleEvent &event) {
                        return event.kind == MirLifecycleEventKind::Reparent &&
                               event.source == *producer->successResultDrop;
                      }) == 1;
    const bool publishesConstructedResult =
        instruction.kind == MirInstructionKind::Initialize && producer &&
        producer->kind == MirInstructionKind::Construct &&
        (producer->successResultDestination == instruction.destination ||
         adoptsConstructedResult) &&
        producer->info.type == source.type;
    // Verified final-address publication and result adoption do not copy the
    // shell again. Ordinary copies, moves and replacement receive no pointee
    // snapshots.
    if (sourceObject && !publishesConstructedResult) {
      sourceObject->scalarPointees.clear();
      sourceObject->prefixes.clear();
    }
    const auto sameValueFields =
        typedCheckedWrite && writtenDomain && fact &&
                *writtenDomain == fact->domain &&
                (instruction.operation == MirOperation::None ||
                 instruction.operation == MirOperation::Assign)
            ? preserveSameValueFields(program, address, body, state, *fact,
                                      block.id, instruction.id)
            : DisjointScalarFields{};
    // Even exact indexed writes which retain aggregate envelopes retire
    // conditional memory correlations. Independent local initialization may
    // restore only its producer's freshly captured alternatives below.
    retireScalarPointeeSnapshots(state);
    if (!referenceCarrierInitialization &&
        (!indexed || (!previousAggregateElements && !previousAggregateField))) {
      invalidatePlaceRoot(body, aliases, state, destination);
    }
    restoreDifferentWidthFields(state, untouchedFields);
    restoreDifferentWidthFields(state, sameValueFields);
    if (checkedBase) {
      // A raw-derived checked reference may write a caller-owned object. This
      // is not vacant construction: callers must invalidate possible aliases
      // before consuming the exact successful postcondition.
      state.hasOpaqueEffects = true;
      state.liveMemoryBarrier = LiveMemoryBarrier::Unknown;
      state.fieldAddresses = savedFieldAddresses;
      state.borrowedAddresses = savedBorrowedAddresses;
      state.borrowedRegions = savedBorrowedRegions;
    }
    if (checkedAddress) {
      for (auto &[pointer, fact] : siblingPointees)
        publishConstructedScalar(state, pointer, std::move(fact));
      const auto *pointee = addressPointeeType(body, *checkedAddress);
      if (fact && pointee && *pointee == physicalDestination->type &&
          constantIntegerDomain(*pointee) == fact->domain) {
        auto stored = *fact;
        stored.evidence = merged(stored.evidence, checkedAddress->evidence);
        add(stored.evidence, block.id);
        addInstruction(stored.evidence, instruction.id);
        addPlace(stored.evidence, destination);
        publishConstructedScalar(state, addressKey(*checkedAddress),
                                 ConstructedScalar{std::move(stored)});
      }
    }
    if (scalarAddress && body.findPlace(destination) &&
        body.findPlace(destination)->type == source.type) {
      auto origin = *scalarAddress;
      add(origin.evidence, block.id);
      addInstruction(origin.evidence, instruction.id);
      addPlace(origin.evidence, destination);
      state.scalarAddressPlaces[destination] = origin;
      if (const auto field = ownedPointerFieldOrigin(program, address, body,
                                                     aliases, destination);
          field && (state.fieldAddresses.contains(*field) ||
                    state.fieldAddresses.size() < 1024))
        state.fieldAddresses.insert_or_assign(*field, origin);
      if (instruction.result && instruction.info.type == source.type) {
        addValue(origin.evidence, *instruction.result);
        state.scalarAddressValues[*instruction.result] = std::move(origin);
      }
    }
    if (receiverPath && relative && *receiverPath == relative->field &&
        body.findPlace(destination) &&
        constantIntegerDomain(body.findPlace(destination)->type) ==
            relative->domain) {
      add(relative->evidence, block.id);
      addInstruction(relative->evidence, instruction.id);
      addPlace(relative->evidence, destination);
      state.entryRelativeFields[*receiverPath] = std::move(*relative);
    }
    if (fact && projected.arrayPlace == 0) {
      IntegerFact stored = *fact;
      // A constructor initializer executes once before the body. Its exact
      // entry value can join a later callee's invariant envelope without
      // treating arbitrary loop-produced singleton values as invariants.
      if (address.kind == MirBodyKind::Constructor &&
          instruction.constructorInitializer && receiverPath &&
          singleton(stored))
        stabilize(stored);
      add(stored.evidence, block.id);
      addInstruction(stored.evidence, instruction.id);
      addPlace(stored.evidence, destination);
      const auto threshold = thresholds == nullptr
                                 ? PlaceThresholds::const_iterator{}
                                 : thresholds->find(destination);
      bool valid = true;
      if (thresholds != nullptr && threshold != thresholds->end()) {
        valid = intersect(stored, threshold->second.lower,
                          threshold->second.upper, threshold->second.evidence);
        if (valid) {
          stored.wideningEnvelope =
              std::pair{threshold->second.lower, threshold->second.upper};
        }
      }
      if (valid) {
        state.integerPlaces[destination] = std::move(stored);
      } else {
        state.integerPlaces.erase(destination);
      }
    } else {
      state.integerPlaces.erase(destination);
    }
    if (projected.arrayPlace != 0 && fact &&
        trackableArrayRoot(aliases, arrayPlace) &&
        (previousElements || projected.length == 1)) {
      IntegerFact elements = previousElements
                                 ? joinedElementFact(*previousElements, *fact)
                                 : *fact;
      add(elements.evidence, block.id);
      addInstruction(elements.evidence, instruction.id);
      addPlace(elements.evidence, projected.arrayPlace);
      addPlace(elements.evidence, projected.elementPlace);
      state.arrayElements[arrayPlace] = std::move(elements);
    } else if (const MirPlace *place = body.findPlace(destination);
               place != nullptr && place->type.kind == SemanticType::Array &&
               sourceArray && trackableArrayRoot(aliases, destination)) {
      IntegerFact elements = *sourceArray;
      add(elements.evidence, block.id);
      addInstruction(elements.evidence, instruction.id);
      addPlace(elements.evidence, destination);
      state.arrayElements[destination] = std::move(elements);
    }
    if (indexed && fact) {
      IntegerFact elements =
          indexed->field.empty()
              ? (previousAggregateElements
                     ? joinedElementFact(*previousAggregateElements, *fact)
                     : *fact)
              : (previousAggregateField
                     ? joinedElementFact(*previousAggregateField, *fact)
                     : *fact);
      add(elements.evidence, block.id);
      addInstruction(elements.evidence, instruction.id);
      addPlace(elements.evidence, indexed->root);
      addPlace(elements.evidence, *instruction.destination);
      ObjectFact &object = state.objects[indexed->root];
      if (indexed->field.empty()) {
        state.aggregateElements[indexed->root] = std::move(elements);
        object.elements = state.aggregateElements[indexed->root];
      } else {
        state.aggregateElementIntegers[indexed->root].insert_or_assign(
            indexed->field, std::move(elements));
        object.elementIntegers.insert_or_assign(
            indexed->field,
            state.aggregateElementIntegers[indexed->root].at(indexed->field));
      }
    }
    if (sourceObject) {
      seedObjectFact(body, aliases, destination, *sourceObject, state);
    }
    if (program && !sourceRelative.empty())
      if (const auto origin = metadataCarrierForPlace(*program, address, body,
                                                      aliases, destination))
        for (const auto &[path, relative] : sourceRelative) {
          auto field = *origin;
          field.path.insert(field.path.end(), path.begin(), path.end());
          publishRelativeMetadata(*program, address, body, state, field,
                                  relative);
        }
    for (auto &[root, prefixes] : retainedPrefixes)
      if (const auto object = state.objects.find(root);
          object != state.objects.end())
        object->second.prefixes = std::move(prefixes);
    if (independentScalarWrite) {
      state.borrowedAddresses = retainedBorrows;
      state.borrowedRegions = retainedRegions;
    }
    return;
  }
  if (instruction.kind == MirInstructionKind::Construct &&
      applyClosedCall(body, aliases, block, instruction, state, closedCalls,
                      address)) {
    return;
  }
  if (instruction.kind == MirInstructionKind::Drop && instruction.destination) {
    if (program && instruction.lifecycle.size() == 1) {
      const auto &event = instruction.lifecycle.front();
      const auto *drop = body.findDropObligation(event.source);
      const auto *place = body.findPlace(*instruction.destination);
      if (event.kind == MirLifecycleEventKind::Drop && !event.target && drop &&
          place && drop->place == place->id &&
          drop->dropType.type == place->type &&
          mirDropFollowsDefiniteMove(body, closedCalls->continuationsFor(body),
                                     block, drop->id, instruction.id)) {
        // Verified moved-from cleanup retires the shell but cannot invoke
        // its destructor. Reuse the lifecycle owner's proof; a live or
        // partially moved object still takes its ordinary cleanup barrier.
        const auto *producer = place->root == MirPlaceRootKind::Value
                                   ? definingInstruction(body, place->value)
                                   : nullptr;
        const bool movedResult = producer &&
                                 producer->kind == MirInstructionKind::Move &&
                                 producer->info.type == place->type;
        const auto uncaptured = preserveUncapturedLocals(
            program, address, body, closedCalls->localCaptures, instruction,
            state);
        invalidateValueStorage(program, address, body, aliases, state,
                               *instruction.destination, true, movedResult);
        restoreDifferentWidthFields(state, uncaptured);
        return;
      }
    }
    if (program && isMirStructuralValueDrop(*program, instruction)) {
      invalidateValueStorage(program, address, body, aliases, state,
                             *instruction.destination, true);
      return;
    }
    const MirEffectTraits effect = effects(instruction);
    if (effect.writesUnknownMemory || effect.invokesUserCode ||
        effect.maySynchronize) {
      unknownEffectBarrier();
    } else {
      invalidatePlaceRoot(body, aliases, state, *instruction.destination);
    }
    return;
  }
  if (program && address.kind == MirBodyKind::FieldInitializers) {
    const auto *owner = program->findClassInstance(address.owner);
    if (owner &&
        isMirDeclarationOnlyFieldInitialization(*owner, body, instruction))
      return; // Inventory only: the constructor owns the eventual write.
  }
  if (instruction.kind != MirInstructionKind::Call) {
    const MirEffectTraits effect = effects(instruction);
    const bool opaque =
        instruction.rawMemoryAccess ||
        instruction.unsafeOperation != UnsafeOperationKind::None ||
        effect.writesUnknownMemory || effect.invokesUserCode ||
        effect.maySynchronize;
    if (opaque) {
      unknownEffectBarrier();
    } else if (effect.writesPlace) {
      // A default Initialize with no value operands still writes its exact
      // destination, but does not itself introduce unknown execution effects.
      killUnknownMemory(body, state);
    }
    return;
  }

  if (independentLayoutQuery(instruction, effect)) {
    // Target layout queries compute values without touching existing objects.
    // Do not infer the queried size or alignment here; their value owner is
    // still the layout/backend contract.
    return;
  }

  if ((instruction.intrinsic == IntrinsicKind::IntegerWrappingAdd ||
       instruction.intrinsic == IntrinsicKind::IntegerWrappingSubtract ||
       instruction.intrinsic == IntrinsicKind::IntegerWrappingMultiply) &&
      instruction.result && !instruction.receiver &&
      instruction.operands.size() == 2) {
    // Modular arithmetic agrees with checked arithmetic only in a proved
    // non-wrapping input envelope. Failure to prove that envelope loses the
    // fact, never adds a trap or assumes native signed-overflow semantics.
    const auto operation =
        instruction.intrinsic == IntrinsicKind::IntegerWrappingAdd
            ? CheckedIntegerOperation::Add
        : instruction.intrinsic == IntrinsicKind::IntegerWrappingSubtract
            ? CheckedIntegerOperation::Subtract
            : CheckedIntegerOperation::Multiply;
    const auto left = integerForOperand(body, state, instruction.operands[0]);
    const auto right = integerForOperand(body, state, instruction.operands[1]);
    state.integers.erase(*instruction.result);
    if (left && right &&
        constantIntegerDomain(instruction.info.type) == left->domain)
      if (const auto fact = binaryFact(operation, *left, *right)) {
        state.integers[*instruction.result] =
            rebased(*fact, block.id, instruction.id, *instruction.result);
        const auto relativeOperation =
            operation == CheckedIntegerOperation::Add ? MirOperation::Add
            : operation == CheckedIntegerOperation::Subtract
                ? MirOperation::Subtract
                : MirOperation::Multiply;
        if (auto relative = computeEntryRelative(body, state, instruction,
                                                 relativeOperation)) {
          relative->evidence = merged(relative->evidence, fact->evidence);
          add(relative->evidence, block.id);
          addInstruction(relative->evidence, instruction.id);
          addValue(relative->evidence, *instruction.result);
          state.entryRelativeValues[*instruction.result] = std::move(*relative);
        }
      }
    return;
  }

  if ((instruction.intrinsic == IntrinsicKind::NumericTypeParameterConversion ||
       instruction.intrinsic == IntrinsicKind::NumericAliasConversion) &&
      instruction.result && instruction.operands.size() == 1) {
    const std::optional<IntegerFact> source =
        integerForOperand(body, state, instruction.operands.front());
    const std::optional<CheckedIntegerDomain> target =
        constantIntegerDomain(instruction.info.type);
    const std::optional<IntegerFact> converted =
        source && target ? successfulConvertedIntegerFact(*source, *target)
                         : std::nullopt;
    if (converted) {
      state.integers[*instruction.result] =
          rebased(*converted, block.id, instruction.id, *instruction.result);
    }
    return;
  }

  if (instruction.intrinsic == IntrinsicKind::StorageBoundsCheck &&
      instruction.info.type == SemanticType::Void && !instruction.result &&
      !instruction.receiver && instruction.operands.size() == 2 &&
      instruction.operands[0].type == SemanticType::UInt64 &&
      instruction.operands[1].type == SemanticType::UInt64) {
    // The general scalar bounds detector reads its staged integer inputs;
    // it neither mutates memory nor invokes source code. Its Invoke already
    // carries the exact failure/pre-instruction state. Do not turn this
    // primitive into an opaque memory barrier when a source owner uses it.
    return;
  }
  if (intrinsicBooleanFailureOutcome(instruction.intrinsic) &&
      instruction.info.type == SemanticType::Void && !instruction.result &&
      !instruction.receiver && instruction.operands.size() == 1 &&
      instruction.operands.front().type == SemanticType::Bool) {
    // These primitives test a source-computed condition and may fail; they
    // neither discover a container invariant nor perform a memory transfer.
    return;
  }

  if (applyClosedCall(body, aliases, block, instruction, state, closedCalls,
                      address)) {
    return;
  }

  // Calls outside the admitted closed-call vocabulary may mutate any
  // reachable place through a reference or opaque host boundary. Value facts
  // remain valid because MIR values are immutable.
  unknownEffectBarrier();
}

// Every checked indexing operation either fails or establishes its bounds.
// Keep these facts in the successful state even when the access could not be
// discharged beforehand. This also lets a loop carry bounded indices learned
// from an earlier iteration without making its first access unchecked.
void refineSuccessfulBounds(const MirBody &body, const MirBlock &block,
                            const MirInstruction &instruction,
                            AbstractState &state) {
  if (!state.reachable || instruction.tombstone)
    return;
  const auto hasBounds = [&](DefinedFailureDetail detail) {
    for (const auto &origin : instruction.definedFailure.localOrigins)
      for (const auto &outcome : origin.outcomes)
        if (outcome.code == DefinedFailureCode::IndexOutOfBounds &&
            outcome.detail == detail)
          return true;
    return false;
  };
  if (instruction.intrinsic == IntrinsicKind::StorageBoundsCheck &&
      instruction.info.type == SemanticType::Void && !instruction.result &&
      !instruction.receiver && instruction.operands.size() == 2 &&
      instruction.operands[0].type == SemanticType::UInt64 &&
      instruction.operands[1].type == SemanticType::UInt64) {
    // The trusted detector itself establishes index < size on return. Reuse
    // the same typed relation representation as a successful comparison.
    recordOrder(body, state, block.id, instruction, MirOperation::Less, true,
                {}, 0);
  }
  if (!hasBounds(DefinedFailureDetail::FixedArray))
    return;
  MirPlaceId projected = 0;
  if (instruction.kind == MirInstructionKind::Load && instruction.result &&
      instruction.operands.size() == 1)
    projected = instruction.operands.front().place;
  else if (instruction.kind == MirInstructionKind::Assign &&
           instruction.destination && instruction.operands.size() == 1)
    projected = *instruction.destination;
  else if (instruction.kind == MirInstructionKind::Compute &&
           instruction.operation == MirOperation::AddressOf &&
           instruction.operands.size() == 1)
    projected = instruction.operands.front().place;
  const MirPlace *element = body.findPlace(projected);
  while (element && !element->projections.empty() &&
         element->projections.back().kind == MirProjectionKind::Index) {
    const MirPlace *array = fixedArrayParentPlace(body, *element);
    if (!array)
      return;
    const auto &projection = element->projections.back();
    if (!projection.constantIndex && projection.index != 0) {
      const auto fact = integerForValue(body, state, projection.index);
      if (fact) {
        if (array->type.arrayLength == 0) {
          state.reachable = false;
          return;
        }
        Evidence evidence;
        add(evidence, block.id);
        addInstruction(evidence, instruction.id);
        addPlace(evidence, element->id);
        addPlace(evidence, array->id);
        addValue(evidence, projection.index);
        applyIntegerBounds(
            body, state, projection.index, *fact, CheckedIntegerValue{},
            CheckedIntegerValue{.magnitude = array->type.arrayLength - 1},
            evidence);
        if (!state.reachable)
          return;
      }
    }
    element = array;
  }
}

void applyInstruction(const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      const MirBlock &block, const MirInstruction &instruction,
                      AbstractState &state,
                      const PlaceThresholds *thresholds = nullptr,
                      ClosedCallRound *closedCalls = nullptr,
                      MirBodyAddress address = {}) {
  applyInstructionCore(body, aliases, block, instruction, state, thresholds,
                       closedCalls, address);
  refineSuccessfulBounds(body, block, instruction, state);
}

[[nodiscard]] BlockTransfer
transferBlock(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
              const MirBlock &block, AbstractState state,
              const PlaceThresholds *thresholds = nullptr,
              ClosedCallRound *closedCalls = nullptr,
              MirBodyAddress address = {}) {
  BlockTransfer result;
  for (const MirInstruction &instruction : block.instructions) {
    // Only Invoke's failure edge observes a pre-instruction state. Retaining
    // every intermediate state copies all scalar/place facts (and proof
    // evidence) for each instruction on every fixpoint iteration.
    if (block.terminator.kind == MirTerminatorKind::Invoke &&
        block.terminator.invokeInstruction == instruction.id) {
      result.beforeInvoke = state;
    }
    applyInstruction(body, aliases, block, instruction, state, thresholds,
                     closedCalls, address);
    transferTagState(closedCalls ? &closedCalls->program : nullptr, address,
                     body, aliases, instruction, state);
  }
  result.output = std::move(state);
  return result;
}

[[nodiscard]] IntegerFact joinedInteger(const IntegerFact &left,
                                        const IntegerFact &right, bool widen) {
  if (left.domain != right.domain) {
    return fullIntegerFact(left.domain, merged(left.evidence, right.evidence));
  }
  const bool lowerExpanded = compare(right.lower, left.lower) < 0;
  const bool upperExpanded = compare(right.upper, left.upper) > 0;
  const CheckedIntegerValue joinedLower =
      lowerExpanded ? right.lower : left.lower;
  const CheckedIntegerValue joinedUpper =
      upperExpanded ? right.upper : left.upper;
  const auto contains = [&](const auto &envelope, const IntegerFact &fact) {
    return compare(envelope.first, fact.lower) <= 0 &&
           compare(envelope.second, fact.upper) >= 0;
  };
  std::optional<std::pair<CheckedIntegerValue, CheckedIntegerValue>> envelope;
  if (left.wideningEnvelope && right.wideningEnvelope) {
    envelope = std::pair{compare(left.wideningEnvelope->first,
                                 right.wideningEnvelope->first) <= 0
                             ? left.wideningEnvelope->first
                             : right.wideningEnvelope->first,
                         compare(left.wideningEnvelope->second,
                                 right.wideningEnvelope->second) >= 0
                             ? left.wideningEnvelope->second
                             : right.wideningEnvelope->second};
  } else if (left.wideningEnvelope && contains(*left.wideningEnvelope, right)) {
    envelope = left.wideningEnvelope;
  } else if (right.wideningEnvelope &&
             contains(*right.wideningEnvelope, left)) {
    envelope = right.wideningEnvelope;
  }
  // A threshold which itself grows on a widening edge is not a stable
  // result-domain bound. Repeated affine updates must widen, not enumerate
  // the trip count by expanding their hint one element at a time.
  if (widen && envelope && left.wideningEnvelope &&
      (compare(envelope->first, left.wideningEnvelope->first) < 0 ||
       compare(envelope->second, left.wideningEnvelope->second) > 0))
    envelope.reset();
  const bool envelopeContainsJoin =
      envelope && compare(envelope->first, joinedLower) <= 0 &&
      compare(envelope->second, joinedUpper) >= 0;
  return {.domain = left.domain,
          .lower = widen && lowerExpanded
                       ? (envelopeContainsJoin ? envelope->first
                                               : minimumValue(left.domain))
                       : (lowerExpanded ? right.lower : left.lower),
          .upper = widen && upperExpanded
                       ? (envelopeContainsJoin ? envelope->second
                                               : maximumValue(left.domain))
                       : (upperExpanded ? right.upper : left.upper),
          .wideningEnvelope = envelopeContainsJoin ? envelope : std::nullopt,
          .evidence = merged(left.evidence, right.evidence)};
}

template <typename Key>
void joinIntegers(std::map<Key, IntegerFact> &target,
                  const std::map<Key, IntegerFact> &incoming, bool widen) {
  for (auto iterator = target.begin(); iterator != target.end();) {
    const auto found = incoming.find(iterator->first);
    if (found == incoming.end()) {
      iterator = target.erase(iterator);
      continue;
    }
    iterator->second = joinedInteger(iterator->second, found->second, widen);
    ++iterator;
  }
}

void joinOptionalInteger(std::optional<IntegerFact> &target,
                         const std::optional<IntegerFact> &incoming,
                         bool widen) {
  if (!target || !incoming) {
    target.reset();
    return;
  }
  target = joinedInteger(*target, *incoming, widen);
}

void joinObjectFacts(std::map<MirPlaceId, ObjectFact> &target,
                     const std::map<MirPlaceId, ObjectFact> &incoming,
                     bool widen) {
  for (auto iterator = target.begin(); iterator != target.end();) {
    const auto found = incoming.find(iterator->first);
    if (found == incoming.end()) {
      iterator = target.erase(iterator);
      continue;
    }
    (void)mergeObject(iterator->second, found->second, widen);
    ++iterator;
  }
}

// A missing alternative is impossible on its path, so joined alternatives are
// the union; a fact survives under one alternative only where every path that
// may hold that alternative agrees. An unknown carrier on either side erases.
template <typename Key>
void joinTagAlternatives(std::map<Key, TagAlternatives> &target,
                         const std::map<Key, TagAlternatives> &incoming,
                         bool widen) {
  for (auto entry = target.begin(); entry != target.end();) {
    const auto found = incoming.find(entry->first);
    if (found == incoming.end() || found->second.path != entry->second.path) {
      entry = target.erase(entry);
      continue;
    }
    for (const auto &[variant, facts] : found->second.facts) {
      auto [slot, inserted] = entry->second.facts.try_emplace(variant, facts);
      if (!inserted)
        joinIntegers(slot->second, facts, widen);
    }
    ++entry;
  }
}

void joinAggregateElementIntegers(
    std::map<MirPlaceId, IntegerFieldFacts> &target,
    const std::map<MirPlaceId, IntegerFieldFacts> &incoming, bool widen) {
  for (auto iterator = target.begin(); iterator != target.end();) {
    const auto found = incoming.find(iterator->first);
    if (found == incoming.end()) {
      iterator = target.erase(iterator);
      continue;
    }
    joinIntegers(iterator->second, found->second, widen);
    ++iterator;
  }
}

template <typename Key>
void joinConstructed(std::map<Key, ConstructedScalar> &target,
                     const std::map<Key, ConstructedScalar> &incoming,
                     bool widen) {
  for (auto entry = target.begin(); entry != target.end();) {
    const auto found = incoming.find(entry->first);
    if (found == incoming.end() ||
        entry->second.value.domain != found->second.value.domain) {
      entry = target.erase(entry);
      continue;
    }
    entry->second.value =
        joinedInteger(entry->second.value, found->second.value, widen);
    if (entry->second.valueParameter != found->second.valueParameter ||
        entry->second.valueField != found->second.valueField) {
      entry->second.valueParameter.reset();
      entry->second.valueField.clear();
    }
    std::erase_if(entry->second.disjointFields, [&](const auto &field) {
      return std::find(found->second.disjointFields.begin(),
                       found->second.disjointFields.end(),
                       field) == found->second.disjointFields.end();
    });
    ++entry;
  }
}

[[nodiscard]] bool mergeInto(AbstractState &target,
                             const AbstractState &incoming, bool widen) {
  if (!incoming.reachable) {
    return false;
  }
  if (!target.reachable) {
    target = incoming;
    return true;
  }
  const AbstractState before = target;
  target.hasOpaqueEffects |= incoming.hasOpaqueEffects;
  target.mayWriteGlobals |= incoming.mayWriteGlobals;
  target.liveMemoryBarrier =
      std::max(target.liveMemoryBarrier, incoming.liveMemoryBarrier);
  joinIntegers(target.integers, incoming.integers, widen);
  joinIntegers(target.integerPlaces, incoming.integerPlaces, widen);
  joinIntegers(target.arrayValues, incoming.arrayValues, widen);
  joinIntegers(target.arrayElements, incoming.arrayElements, widen);
  joinIntegers(target.aggregateElements, incoming.aggregateElements, widen);
  joinAggregateElementIntegers(target.aggregateElementIntegers,
                               incoming.aggregateElementIntegers, widen);
  joinObjectFacts(target.objects, incoming.objects, widen);
  joinTagAlternatives(target.valueAlternatives, incoming.valueAlternatives,
                      widen);
  joinTagAlternatives(target.placeAlternatives, incoming.placeAlternatives,
                      widen);
  std::erase_if(target.tagPredicates, [&](const auto &entry) {
    const auto found = incoming.tagPredicates.find(entry.first);
    return found == incoming.tagPredicates.end() ||
           found->second.carrier != entry.second.carrier ||
           found->second.results != entry.second.results;
  });
  joinEntryRelative(target.entryRelativeFields, incoming.entryRelativeFields);
  joinEntryRelative(target.entryRelativeValues, incoming.entryRelativeValues);
  joinEntryRelative(target.storedRelativeMetadata,
                    incoming.storedRelativeMetadata);
  for (auto entry = target.stagedRelativeMetadata.begin();
       entry != target.stagedRelativeMetadata.end();) {
    const auto found = incoming.stagedRelativeMetadata.find(entry->first);
    if (found == incoming.stagedRelativeMetadata.end()) {
      entry = target.stagedRelativeMetadata.erase(entry);
      continue;
    }
    joinEntryRelative(entry->second, found->second);
    if (entry->second.empty())
      entry = target.stagedRelativeMetadata.erase(entry);
    else
      ++entry;
  }
  joinScalarAddresses(target.scalarAddressValues, incoming.scalarAddressValues);
  joinScalarAddresses(target.scalarAddressPlaces, incoming.scalarAddressPlaces);
  joinScalarAddresses(target.fieldAddresses, incoming.fieldAddresses);
  // One loan reaching this join with different exact element addresses, or
  // with an exact address on one path and a region on another, still denotes
  // one element of their common exact base.
  const auto sameAddress = [](const ScalarAddress &left,
                              const ScalarAddress &right) {
    return addressKey(left) == addressKey(right) &&
           left.fieldPointee == right.fieldPointee &&
           left.subobjectType == right.subobjectType;
  };
  auto incomingRegions = incoming.borrowedRegions;
  const auto convert = [&](const AbstractState &from, const AbstractState &to,
                           std::map<MirLoanId, AddressRegion> &regions) {
    for (const auto &[loan, pointer] : from.borrowedAddresses) {
      const auto other = to.borrowedAddresses.find(loan);
      if (other != to.borrowedAddresses.end()
              ? sameAddress(other->second, pointer)
              : !to.borrowedRegions.contains(loan))
        continue;
      if (auto region = exactRegion(pointer))
        regions.emplace(loan, std::move(*region));
    }
  };
  convert(before, incoming, target.borrowedRegions);
  convert(incoming, before, incomingRegions);
  joinScalarAddresses(target.borrowedAddresses, incoming.borrowedAddresses);
  // A region survives only with the same exact base. Its displacement
  // interval joins and widens like any other integer fact.
  for (auto entry = target.borrowedRegions.begin();
       entry != target.borrowedRegions.end();) {
    const auto found = incomingRegions.find(entry->first);
    if (found == incomingRegions.end() ||
        addressKey(entry->second.base) != addressKey(found->second.base) ||
        entry->second.base.subobjectType != found->second.base.subobjectType ||
        entry->second.offsets.domain != found->second.offsets.domain) {
      entry = target.borrowedRegions.erase(entry);
      continue;
    }
    entry->second.base.evidence =
        merged(entry->second.base.evidence, found->second.base.evidence);
    entry->second.offsets =
        joinedInteger(entry->second.offsets, found->second.offsets, widen);
    ++entry;
  }
  joinConstructed(target.constructedScalars, incoming.constructedScalars,
                  widen);
  for (auto iterator = target.loadedOrigins.begin();
       iterator != target.loadedOrigins.end();) {
    const auto found = incoming.loadedOrigins.find(iterator->first);
    if (found == incoming.loadedOrigins.end() ||
        found->second != iterator->second) {
      iterator = target.loadedOrigins.erase(iterator);
    } else {
      ++iterator;
    }
  }
  std::erase_if(target.fieldOrigins, [&](const auto &entry) {
    const auto found = incoming.fieldOrigins.find(entry.first);
    return found == incoming.fieldOrigins.end() ||
           found->second != entry.second;
  });
  for (auto iterator = target.aggregateOrigins.begin();
       iterator != target.aggregateOrigins.end();) {
    const auto found = incoming.aggregateOrigins.find(iterator->first);
    if (found == incoming.aggregateOrigins.end() ||
        found->second != iterator->second) {
      iterator = target.aggregateOrigins.erase(iterator);
    } else {
      ++iterator;
    }
  }
  for (auto iterator = target.objectValues.begin();
       iterator != target.objectValues.end();) {
    const auto found = incoming.objectValues.find(iterator->first);
    if (found == incoming.objectValues.end() ||
        found->second != iterator->second) {
      iterator = target.objectValues.erase(iterator);
    } else {
      ++iterator;
    }
  }
  for (auto iterator = target.stagedMetadata.begin();
       iterator != target.stagedMetadata.end();) {
    const auto found = incoming.stagedMetadata.find(iterator->first);
    if (found == incoming.stagedMetadata.end() ||
        found->second != iterator->second) {
      iterator = target.stagedMetadata.erase(iterator);
    } else {
      ++iterator;
    }
  }
  // An order survives a join only when every incoming path establishes it,
  // and is strict only when every path's order is.
  for (auto iterator = target.orders.begin();
       iterator != target.orders.end();) {
    const auto found = incoming.orders.find(iterator->first);
    if (found == incoming.orders.end() ||
        found->second.domain != iterator->second.domain) {
      iterator = target.orders.erase(iterator);
      continue;
    }
    iterator->second.strict = iterator->second.strict && found->second.strict;
    iterator->second.evidence =
        merged(std::move(iterator->second.evidence), found->second.evidence);
    ++iterator;
  }
  return target != before;
}

void bindEdgeArguments(const MirBody &body, MirBlockId target,
                       const std::vector<MirOperand> &arguments,
                       AbstractState &state) {
  const MirBlock *block = body.findBlock(target);
  if (block == nullptr || block->parameters.size() != arguments.size() ||
      arguments.empty()) {
    return;
  }
  // Block arguments are simultaneous assignments. In particular, a backedge
  // may swap two parameters; publishing the first before reading the second
  // would substitute the new value for the old one. Snapshot just the argument
  // facts, not the entire (potentially large) abstract memory state.
  struct ArgumentFacts {
    std::optional<IntegerFact> integer;
    std::optional<MirPlaceId> loadedOrigin;
    std::optional<FieldOrigin> fieldOrigin;
    std::optional<EntryRelativeField> relative;
    std::optional<ScalarAddress> address;
  };
  std::vector<ArgumentFacts> inputs;
  inputs.reserve(arguments.size());
  for (const MirOperand &argument : arguments) {
    ArgumentFacts facts{.integer = integerForOperand(body, state, argument),
                        .relative = entryRelativeValue(state, argument),
                        .address =
                            scalarAddressForOperand(body, state, argument)};
    const auto loadedOrigin = argument.kind == MirOperandKind::Value
                                  ? state.loadedOrigins.find(argument.value)
                                  : state.loadedOrigins.end();
    if (loadedOrigin != state.loadedOrigins.end())
      facts.loadedOrigin = loadedOrigin->second;
    const auto fieldOrigin = argument.kind == MirOperandKind::Value
                                 ? state.fieldOrigins.find(argument.value)
                                 : state.fieldOrigins.end();
    if (fieldOrigin != state.fieldOrigins.end())
      facts.fieldOrigin = fieldOrigin->second;
    inputs.push_back(std::move(facts));
  }
  // Relational facts need the same simultaneous substitution. Keeping an old
  // order on a redefined parameter is unsound; dropping every such order
  // loses a branch's proof at a join or a forwarding block. Snapshot the
  // bounded graph before changing any origins or parameter facts, retaining
  // only endpoints that still denote the old value on this edge.
  const auto isParameter = [&](MirValueId value) {
    return std::any_of(
        block->parameters.begin(), block->parameters.end(),
        [&](const auto &parameter) { return parameter.value == value; });
  };
  ValueOrders rebound;
  for (const auto &[key, fact] : state.orders) {
    if (!isParameter(key.first) && !isParameter(key.second))
      rebound.emplace(key, fact);
  }
  const auto endpoints = [&](MirValueId value, CheckedIntegerDomain domain) {
    std::vector<std::pair<MirValueId, Evidence>> result;
    if (!isParameter(value))
      result.emplace_back(value, Evidence{});
    for (std::size_t index = 0;
         index < arguments.size() && result.size() < maxValueOrders; ++index) {
      const MirOperand &argument = arguments[index];
      const auto &parameter = block->parameters[index];
      if (argument.kind != MirOperandKind::Value || argument.value == 0 ||
          argument.literal || argument.type != parameter.type ||
          constantIntegerDomain(argument.type) != domain)
        continue;
      Evidence evidence;
      const MirValueId source = orderSource(body, argument.value, &evidence);
      if (!sameCurrentScalar(state, value, source, evidence))
        continue;
      add(evidence, target);
      addValue(evidence, argument.value);
      addValue(evidence, parameter.value);
      result.emplace_back(parameter.value, std::move(evidence));
    }
    return result;
  };
  for (const auto &[key, fact] : state.orders) {
    if (rebound.size() >= maxValueOrders)
      break;
    const auto lesser = endpoints(key.first, fact.domain);
    const auto greater = endpoints(key.second, fact.domain);
    for (const auto &[left, leftEvidence] : lesser) {
      for (const auto &[right, rightEvidence] : greater) {
        if (left == right || rebound.size() >= maxValueOrders)
          continue;
        OrderFact mapped = fact;
        mapped.evidence =
            merged(merged(mapped.evidence, leftEvidence), rightEvidence);
        const auto [entry, inserted] =
            rebound.emplace(std::pair{left, right}, mapped);
        if (!inserted && entry->second.domain == mapped.domain) {
          entry->second.strict = entry->second.strict || mapped.strict;
          entry->second.evidence =
              merged(std::move(entry->second.evidence), mapped.evidence);
        }
      }
    }
  }
  state.orders = std::move(rebound);
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    const MirValueId parameter = block->parameters[index].value;
    ArgumentFacts &facts = inputs[index];
    // The parameter takes a new value on this edge.
    if (facts.integer) {
      addValue(facts.integer->evidence, parameter);
      state.integers[parameter] = std::move(*facts.integer);
    } else {
      state.integers.erase(parameter);
    }
    if (facts.loadedOrigin)
      state.loadedOrigins[parameter] = *facts.loadedOrigin;
    else
      state.loadedOrigins.erase(parameter);
    if (facts.fieldOrigin)
      state.fieldOrigins[parameter] = *facts.fieldOrigin;
    else
      state.fieldOrigins.erase(parameter);
    if (facts.relative) {
      addValue(facts.relative->evidence, parameter);
      state.entryRelativeValues[parameter] = std::move(*facts.relative);
    } else {
      state.entryRelativeValues.erase(parameter);
    }
    if (facts.address) {
      addValue(facts.address->evidence, parameter);
      state.scalarAddressValues[parameter] = std::move(*facts.address);
    } else {
      state.scalarAddressValues.erase(parameter);
    }
  }
}

[[nodiscard]] std::vector<MirForwardDataflowEdge<AbstractState>> outgoingEdges(
    const MirBody &body, const MirBlock &block, BlockTransfer &&transfer,
    const MirPlaceAliasEscapeAnalysis &aliases,
    const MirProgram *program = nullptr, MirBodyAddress address = {}) {
  const MirTerminator &terminator = block.terminator;
  std::vector<MirForwardDataflowEdge<AbstractState>> result;
  const auto append = [&](MirBlockId target,
                          const std::vector<MirOperand> &arguments,
                          std::size_t ordinal, AbstractState state, bool refine,
                          bool branchTaken) {
    if (target == 0 || !state.reachable) {
      return;
    }
    if (refine) {
      refineBranch(body, block, state, branchTaken, program, address);
    }
    if (terminator.kind == MirTerminatorKind::Switch)
      refineSwitchEdge(program, address, body, aliases, block,
                       ordinal == 0 ? std::nullopt
                                    : std::optional<std::size_t>{ordinal - 1},
                       state);
    if (!state.reachable) {
      return;
    }
    bindEdgeArguments(body, target, arguments, state);
    result.push_back(
        {.target = target, .ordinal = ordinal, .state = std::move(state)});
  };
  switch (terminator.kind) {
  case MirTerminatorKind::Goto:
    append(terminator.target, terminator.targetArguments, 0,
           std::move(transfer.output), false, false);
    break;
  case MirTerminatorKind::Branch:
    append(terminator.target, terminator.targetArguments, 0, transfer.output,
           true, true);
    append(terminator.elseTarget, terminator.elseArguments, 1,
           std::move(transfer.output), true, false);
    break;
  case MirTerminatorKind::Switch:
    append(terminator.target, terminator.targetArguments, 0, transfer.output,
           false, false);
    for (std::size_t index = 0; index < terminator.switchTargets.size();
         ++index) {
      const MirSwitchTarget &target = terminator.switchTargets[index];
      append(target.target, target.arguments, index + 1, transfer.output, false,
             false);
    }
    break;
  case MirTerminatorKind::Invoke: {
    // The exceptional edge sees the pre-instruction state. Preserve the
    // existing fallback for an unmatched invoke before refining the normal
    // edge.
    AbstractState failure = transfer.beforeInvoke
                                ? std::move(*transfer.beforeInvoke)
                                : transfer.output;
    AbstractState &success = transfer.output;
    const auto detector =
        std::find_if(block.instructions.begin(), block.instructions.end(),
                     [&](const auto &instruction) {
                       return instruction.id == terminator.invokeInstruction;
                     });
    if (detector != block.instructions.end() &&
        intrinsicBooleanFailureOutcome(detector->intrinsic) &&
        detector->kind == MirInstructionKind::Call && !detector->result &&
        !detector->receiver && detector->info.type == SemanticType::Void &&
        detector->operands.size() == 1 &&
        detector->operands.front().type == SemanticType::Bool) {
      Evidence evidence;
      addInstruction(evidence, detector->id);
      refineCondition(body, block.id, detector->operands.front(), success, true,
                      std::move(evidence), program, address);
    }
    append(terminator.target, terminator.targetArguments, 0, std::move(success),
           false, false);
    append(terminator.elseTarget, terminator.elseArguments, 1,
           std::move(failure), false, false);
    break;
  }
  default:
    break;
  }
  return result;
}

struct InstructionSite {
  const MirBlock *block = nullptr;
  const MirInstruction *instruction = nullptr;
};

[[nodiscard]] InstructionSite definitionSite(const MirBody &body,
                                             MirValueId value) {
  const MirValue *mirValue = body.findValue(value);
  const MirBlock *block =
      mirValue == nullptr ? nullptr : body.findBlock(mirValue->definitionBlock);
  const MirInstruction *instruction = definingInstruction(body, value);
  return {.block = block, .instruction = instruction};
}

[[nodiscard]] std::optional<IntegerFact>
literalOperandFact(const MirBody &body, const MirOperand &operand) {
  if (operand.literal) {
    return literalIntegerFact(*operand.literal, operand.type);
  }
  if (operand.kind != MirOperandKind::Value || operand.value == 0) {
    return std::nullopt;
  }
  const MirInstruction *definition = definingInstruction(body, operand.value);
  if (definition == nullptr ||
      definition->kind != MirInstructionKind::Compute ||
      definition->operation != MirOperation::Literal || !definition->literal) {
    return std::nullopt;
  }
  return literalIntegerFact(*definition->literal, definition->info.type);
}

[[nodiscard]] std::optional<MirPlaceId>
loadedPlace(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
            const MirOperand &operand, std::size_t remaining = 4) {
  if (remaining == 0 || operand.kind != MirOperandKind::Value ||
      operand.value == 0) {
    return std::nullopt;
  }
  const MirInstruction *definition = definingInstruction(body, operand.value);
  if (definition == nullptr) {
    return std::nullopt;
  }
  if (definition->kind == MirInstructionKind::Load &&
      definition->operands.size() == 1 &&
      definition->operands.front().place != 0) {
    return aliases.canonicalPlace(definition->operands.front().place);
  }
  if (definition->kind == MirInstructionKind::Compute &&
      definition->operation == MirOperation::Identity &&
      definition->operands.size() == 1) {
    return loadedPlace(body, aliases, definition->operands.front(),
                       remaining - 1);
  }
  return std::nullopt;
}

[[nodiscard]] bool typeCarriesPlaceIdentity(const SemanticType &type) {
  switch (type.kind) {
  case SemanticType::Reference:
  case SemanticType::RawPointer:
  case SemanticType::UniqueOwner:
  case SemanticType::SharedPointer:
  case SemanticType::Class:
    return true;
  default:
    return false;
  }
}

[[nodiscard]] bool parameterAllowsMutation(const SemanticType &type) {
  return (type.kind == SemanticType::Reference &&
          type.referenceAccess == AccessMode::Mutable) ||
         (type.kind == SemanticType::RawPointer &&
          type.pointerAccess == AccessMode::Mutable);
}

[[nodiscard]] std::optional<std::vector<MirPlaceId>>
operandProtectedPlaces(const MirBody &body, const MirOperand &operand) {
  const bool identityOperand = operand.kind == MirOperandKind::Address ||
                               operand.kind == MirOperandKind::BorrowRead ||
                               operand.kind == MirOperandKind::BorrowWrite ||
                               operand.kind == MirOperandKind::Loan ||
                               typeCarriesPlaceIdentity(operand.type);
  if (!identityOperand) {
    return std::vector<MirPlaceId>{};
  }
  std::vector<MirPlaceId> result;
  const auto retainLoan = [&](MirLoanId id) {
    const auto sources = mirLoanProtectedSources(body, id);
    if (sources.empty())
      return false;
    appendUnique(result, sources);
    return true;
  };
  const MirOperand *source = &operand;
  std::set<MirValueId> visited;
  for (;;) {
    if (source->loan != 0 && !retainLoan(source->loan))
      return std::nullopt;
    if (source->place != 0) {
      const auto *place = body.findPlace(source->place);
      if (place == nullptr)
        return std::nullopt;
      bool protectedReference = place->root == MirPlaceRootKind::Loan;
      if (place->root == MirPlaceRootKind::Loan && !retainLoan(place->loan))
        return std::nullopt;
      for (const auto &loan : body.loans) {
        if (place->root == MirPlaceRootKind::Binding &&
            std::find(loan.carriers.begin(), loan.carriers.end(),
                      place->binding) != loan.carriers.end()) {
          if (!retainLoan(loan.id))
            return std::nullopt;
          protectedReference |=
              !place->projections.empty() &&
              place->projections.front().kind == MirProjectionKind::Dereference;
        }
      }
      // A loan's complete protected sources already bound any projection
      // through that reference. Do not add its pointer spelling as a second,
      // unknown alias root. An actual carrier shell remains a distinct source.
      if (!protectedReference)
        appendUnique(result, std::vector<MirPlaceId>{place->id});
      return result;
    }
    if (source->value == 0)
      return result.empty() ? std::nullopt : std::optional{std::move(result)};
    if (!visited.insert(source->value).second)
      return std::nullopt;
    const auto *definition = definingInstruction(body, source->value);
    if (definition == nullptr)
      return std::nullopt;
    if (definition->loan)
      return retainLoan(*definition->loan) ? std::optional{std::move(result)}
                                           : std::nullopt;
    const bool forwardsSource =
        definition->kind == MirInstructionKind::CallInput ||
        definition->kind == MirInstructionKind::Load ||
        (definition->kind == MirInstructionKind::Compute &&
         definition->operation == MirOperation::Identity);
    if (!forwardsSource || definition->operands.size() != 1)
      return std::nullopt;
    // Staging changes the SSA identity, not its referent. Inspect both the
    // physical source and its stored owner dependency, including for Load.
    source = &definition->operands.front();
  }
}

[[nodiscard]] bool
operandMayAliasPlace(const MirBody &body,
                     const MirPlaceAliasEscapeAnalysis &aliases,
                     const MirOperand &operand, MirPlaceId tracked) {
  const auto sources = operandProtectedPlaces(body, operand);
  return !sources ||
         std::any_of(sources->begin(), sources->end(), [&](MirPlaceId source) {
           return aliases.relation(tracked, source) !=
                  MirAliasRelation::NoAlias;
         });
}

[[nodiscard]] bool
mayMutateTrackedPlace(const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      const MirInstruction &instruction, MirPlaceId tracked,
                      ClosedCallRound *closedCalls) {
  const MirEffectTraits effect = effects(instruction);
  if (inertLifecycleMarker(instruction) ||
      nonMutatingLoanBoundary(body, instruction) ||
      ownerWitnessFormation(body, instruction))
    return false;
  // The same capture invariant used by the value interpreter also bounds
  // loop writes. Code that never received a scalar local's identity cannot
  // change that local, even when its other effects are unknown. This says
  // nothing about a pointer's referent, a field, or a local involved in this
  // instruction. Direct writes are checked separately by the loop client.
  if (closedCalls != nullptr && closedCalls->localCaptures != nullptr &&
      closedCalls->localCaptures->valid) {
    const MirPlace *place = body.findPlace(tracked);
    const auto domain =
        place == nullptr ? std::nullopt : constantIntegerDomain(place->type);
    if (place != nullptr && place->root == MirPlaceRootKind::Binding &&
        place->binding != 0 && place->projections.empty() && domain &&
        domain->width > 8 &&
        !closedCalls->localCaptures->mayBeCapturedBefore(place->binding,
                                                         instruction.id) &&
        !closedCalls->localCaptures->involves(place->binding, instruction.id))
      return false;
  }
  if ((instruction.rawMemoryAccess ||
       instruction.unsafeOperation != UnsafeOperationKind::None) &&
      !inertRawAddressOperation(instruction)) {
    return true;
  }
  if (instruction.kind == MirInstructionKind::Construct) {
    return true;
  }
  if (instruction.kind != MirInstructionKind::Call) {
    return effect.writesUnknownMemory || effect.invokesUserCode ||
           effect.maySynchronize;
  }
  if (closedCalls == nullptr || instruction.intrinsic != IntrinsicKind::None ||
      instruction.synchronization.kind != SynchronizationOperationKind::None) {
    return true;
  }
  const std::optional<MirBodyAddress> target =
      closedCallTarget(closedCalls->program, instruction);
  const auto summary = target ? closedCalls->summaries.find(*target)
                              : closedCalls->summaries.end();
  const std::optional<MirEffectSummary> effects =
      exactMirInvocationSummary(closedCalls->program, body, instruction);
  if (!target || closedCalls->rejected.contains(*target) ||
      summary == closedCalls->summaries.end() || !summary->second.complete ||
      summary->second.hasOpaqueEffects || !effects ||
      effects->traits.writesUnknownMemory || effects->traits.allocates) {
    return true;
  }
  // Invoking exact source code is not itself a write: the complete closed
  // summary bounds every nested exact callee, and target-dependent address
  // arithmetic writes nothing. A by-value input carrying borrowed state, such
  // as a closure capturing a reference, could still let those callees reach
  // caller storage without a mutable reference parameter.
  const auto hidesBorrow = [&](const MirOperand &operand) {
    if (operand.type.kind == SemanticType::Reference ||
        operand.type.kind == SemanticType::RawPointer || operand.literal)
      return false;
    if (const auto *place = body.findPlace(operand.place))
      return place->traits.containsBorrowedState;
    const auto *definition = operand.kind == MirOperandKind::Value
                                 ? definingInstruction(body, operand.value)
                                 : nullptr;
    return definition == nullptr ||
           definition->info.traits.containsBorrowedState;
  };
  if (effects->traits.invokesUserCode &&
      ((instruction.receiver && hidesBorrow(*instruction.receiver)) ||
       std::any_of(instruction.operands.begin(), instruction.operands.end(),
                   hidesBorrow)))
    return true;
  // Runtime effects conservatively carry maySynchronize even for the exact
  // prefix-length/read transfers interpreted by this analysis. Effect
  // closure above is a separate, successful-path proof: explicit atomic
  // operations reject the body, and every unsupported runtime effect marks
  // the summary opaque (including through joins and nested calls). Do not
  // replace that proof by treating every runtime-backed read as unknown.
  if (const auto *place = body.findPlace(tracked);
      place && place->root == MirPlaceRootKind::Symbol &&
      effects->traits.writesPlace)
    return true;
  if (target->kind != MirBodyKind::Function) {
    return true;
  }
  const MirFunctionInstance *function =
      closedCalls->program.findFunctionInstance(target->owner);
  if (function == nullptr ||
      function->parameterTypes.size() != instruction.operands.size()) {
    return true;
  }

  const auto aliasesTracked = [&](const MirOperand &operand) {
    return operandMayAliasPlace(body, aliases, operand, tracked);
  };
  if (instruction.receiver && aliasesTracked(*instruction.receiver) &&
      receiverAllowsMutation(function->receiverMutability) &&
      (effects->traits.writesPlace || effects->receiverEscapes ||
       function->receiverMutability == ReceiverMutability::Consuming)) {
    return true;
  }
  for (std::size_t index = 0; index < instruction.operands.size(); ++index) {
    const bool escapes = index >= effects->argumentsEscape.size() ||
                         effects->argumentsEscape[index];
    if (aliasesTracked(instruction.operands[index]) &&
        parameterAllowsMutation(function->parameterTypes[index]) &&
        (effects->traits.writesPlace || escapes)) {
      return true;
    }
  }
  return false;
}

struct FiniteLoopBound {
  MirPlaceId counter = 0;
  std::uint64_t maximumIterations = 0;
  Evidence evidence;
};

[[nodiscard]] std::optional<AbstractState> stateBeforeInstruction(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const std::vector<AbstractState> &incoming, InstructionSite site,
    ClosedCallRound *closedCalls, MirBodyAddress address);

[[nodiscard]] std::vector<std::optional<FiniteLoopBound>> finiteLoopBounds(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const MirDominanceInfo &dominance, const MirLoopAnalysis &loops,
    const std::vector<AbstractState> &incoming, ClosedCallRound *closedCalls,
    MirBodyAddress address) {
  std::vector<std::optional<FiniteLoopBound>> result(loops.loops.size());
  if (loops.hasIrreducibleControlFlow) {
    return result;
  }
  for (std::size_t loopIndex = 0; loopIndex < loops.loops.size(); ++loopIndex) {
    const MirNaturalLoop &loop = loops.loops[loopIndex];
    const MirBlock *header = body.findBlock(loop.header);
    const MirBlock *condition = nullptr;
    for (const MirBlock &candidate : body.blocks) {
      if (!loop.contains(candidate.id) ||
          candidate.terminator.kind != MirTerminatorKind::Branch ||
          !loop.contains(candidate.terminator.target) ||
          loop.contains(candidate.terminator.elseTarget)) {
        continue;
      }
      if (condition != nullptr) {
        condition = nullptr;
        break;
      }
      condition = &candidate;
    }
    if (header == nullptr || condition == nullptr || loop.latches.size() != 1 ||
        !condition->terminator.value ||
        condition->terminator.value->kind != MirOperandKind::Value ||
        !dominance.dominates(condition->id, loop.latches.front())) {
      continue;
    }
    const MirInstruction *comparison =
        definingInstruction(body, condition->terminator.value->value);
    if (comparison == nullptr ||
        comparison->kind != MirInstructionKind::Compute ||
        comparison->operands.size() != 2) {
      continue;
    }
    MirOperation relation = comparison->operation;
    const MirOperand *variable = &comparison->operands[0];
    const MirOperand *bound = &comparison->operands[1];
    std::optional<MirPlaceId> counter = loadedPlace(body, aliases, *variable);
    if (!counter) {
      variable = &comparison->operands[1];
      bound = &comparison->operands[0];
      counter = loadedPlace(body, aliases, *variable);
      relation = invertedComparison(relation);
    }
    const InstructionSite comparisonSite{.block = condition,
                                         .instruction = comparison};
    const std::optional<AbstractState> beforeComparison =
        stateBeforeInstruction(body, aliases, incoming, comparisonSite,
                               closedCalls, address);
    const std::optional<IntegerFact> boundFact =
        beforeComparison ? integerForOperand(body, *beforeComparison, *bound)
                         : std::nullopt;
    if (!counter || relation != MirOperation::Less || !boundFact ||
        normalizeCheckedInteger(boundFact->lower).negative) {
      continue;
    }
    const MirPlaceEscapeFact *escape = aliases.escape(*counter);
    if (escape != nullptr && escape->escapesBody()) {
      continue;
    }

    std::vector<InstructionSite> insideWrites;
    std::vector<InstructionSite> outsideWrites;
    bool opaque = false;
    for (const MirBlock &block : body.blocks) {
      for (const MirInstruction &instruction : block.instructions) {
        if (loop.contains(block.id) &&
            mayMutateTrackedPlace(body, aliases, instruction, *counter,
                                  closedCalls)) {
          opaque = true;
        }
        if (!instruction.destination ||
            aliases.relation(*counter, *instruction.destination) ==
                MirAliasRelation::NoAlias) {
          continue;
        }
        (loop.contains(block.id) ? insideWrites : outsideWrites)
            .push_back({.block = &block, .instruction = &instruction});
      }
    }
    if (opaque || insideWrites.size() != 1 || outsideWrites.size() != 1) {
      continue;
    }
    const InstructionSite &initialization = outsideWrites.front();
    const InstructionSite &update = insideWrites.front();
    if (initialization.block == nullptr ||
        initialization.instruction == nullptr || update.block == nullptr ||
        update.instruction == nullptr ||
        !dominance.dominates(initialization.block->id, loop.header) ||
        !dominance.dominates(update.block->id, loop.latches.front()) ||
        (initialization.instruction->kind != MirInstructionKind::Initialize &&
         initialization.instruction->kind != MirInstructionKind::Assign) ||
        update.instruction->kind != MirInstructionKind::Assign ||
        initialization.instruction->operands.size() != 1 ||
        update.instruction->operands.size() != 1) {
      continue;
    }
    const std::optional<IntegerFact> initial =
        literalOperandFact(body, initialization.instruction->operands.front());
    const MirOperand &updatedValue = update.instruction->operands.front();
    const MirInstruction *addition =
        updatedValue.kind == MirOperandKind::Value
            ? definingInstruction(body, updatedValue.value)
            : nullptr;
    if (!initial || !singleton(*initial) ||
        normalizeCheckedInteger(initial->lower).negative ||
        initial->domain != boundFact->domain || addition == nullptr ||
        addition->kind != MirInstructionKind::Compute ||
        addition->operation != MirOperation::Add ||
        addition->operands.size() != 2) {
      continue;
    }
    const MirOperand *stepOperand = nullptr;
    if (loadedPlace(body, aliases, addition->operands[0]) == counter) {
      stepOperand = &addition->operands[1];
    } else if (loadedPlace(body, aliases, addition->operands[1]) == counter) {
      stepOperand = &addition->operands[0];
    }
    const std::optional<IntegerFact> step =
        stepOperand == nullptr ? std::nullopt
                               : literalOperandFact(body, *stepOperand);
    if (!step || !singleton(*step) || step->domain != initial->domain ||
        normalizeCheckedInteger(step->lower).negative ||
        step->lower.magnitude == 0) {
      continue;
    }
    const std::uint64_t initialValue = initial->lower.magnitude;
    const std::uint64_t boundValue = boundFact->upper.magnitude;
    const std::uint64_t stepValue = step->lower.magnitude;
    const std::uint64_t distance =
        initialValue >= boundValue ? 0 : boundValue - initialValue;
    const std::uint64_t maximumIterations =
        distance == 0 ? 0 : 1 + (distance - 1) / stepValue;
    Evidence evidence = merged(initial->evidence, boundFact->evidence);
    evidence = merged(std::move(evidence), step->evidence);
    add(evidence, loop.header);
    add(evidence, condition->id);
    add(evidence, loop.latches.front());
    addInstruction(evidence, comparison->id);
    addInstruction(evidence, initialization.instruction->id);
    addInstruction(evidence, addition->id);
    addInstruction(evidence, update.instruction->id);
    addPlace(evidence, *counter);
    result[loopIndex] = FiniteLoopBound{.counter = *counter,
                                        .maximumIterations = maximumIterations,
                                        .evidence = std::move(evidence)};
  }
  return result;
}

[[nodiscard]] std::optional<AbstractState> stateBeforeInstruction(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const std::vector<AbstractState> &incoming, InstructionSite site,
    ClosedCallRound *closedCalls, MirBodyAddress address) {
  if (site.block == nullptr || site.instruction == nullptr ||
      site.block->id == 0 || site.block->id > incoming.size() ||
      !incoming[site.block->id - 1].reachable) {
    return std::nullopt;
  }
  AbstractState state = incoming[site.block->id - 1];
  for (const MirInstruction &instruction : site.block->instructions) {
    if (instruction.id == site.instruction->id) {
      return state;
    }
    applyInstruction(body, aliases, *site.block, instruction, state, nullptr,
                     closedCalls, address);
  }
  return std::nullopt;
}

[[nodiscard]] PlaceThresholds recurrenceThresholds(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const MirDominanceInfo &dominance, const MirLoopAnalysis &loops,
    const std::vector<AbstractState> &incoming, ClosedCallRound *closedCalls,
    MirBodyAddress address) {
  PlaceThresholds result;
  if (loops.hasIrreducibleControlFlow) {
    return result;
  }
  const std::vector<std::optional<FiniteLoopBound>> bounds = finiteLoopBounds(
      body, aliases, dominance, loops, incoming, closedCalls, address);
  for (const MirBlock &block : body.blocks) {
    for (const MirInstruction &assignment : block.instructions) {
      if (assignment.kind != MirInstructionKind::Assign ||
          !assignment.destination || assignment.operands.size() != 1) {
        continue;
      }
      const MirPlaceId destination =
          aliases.canonicalPlace(*assignment.destination);
      if (destination == 0 || result.contains(destination)) {
        continue;
      }
      const MirPlace *place = body.findPlace(destination);
      const std::optional<CheckedIntegerDomain> domain =
          place == nullptr ? std::nullopt : constantIntegerDomain(place->type);
      const MirOperand &source = assignment.operands.front();
      const InstructionSite addition = source.kind == MirOperandKind::Value
                                           ? definitionSite(body, source.value)
                                           : InstructionSite{};
      if (!domain || addition.instruction == nullptr ||
          addition.instruction->kind != MirInstructionKind::Compute ||
          addition.instruction->operation != MirOperation::Add ||
          addition.instruction->operands.size() != 2) {
        continue;
      }
      const MirOperand *deltaOperand = nullptr;
      if (loadedPlace(body, aliases, addition.instruction->operands[0]) ==
          std::optional<MirPlaceId>{destination}) {
        deltaOperand = &addition.instruction->operands[1];
      } else if (loadedPlace(body, aliases,
                             addition.instruction->operands[1]) ==
                 std::optional<MirPlaceId>{destination}) {
        deltaOperand = &addition.instruction->operands[0];
      }
      if (deltaOperand == nullptr) {
        continue;
      }

      std::optional<std::size_t> innerLoop;
      for (std::size_t index = 0; index < loops.loops.size(); ++index) {
        if (loops.loops[index].contains(block.id) && bounds[index] &&
            (!innerLoop ||
             loops.loops[index].depth > loops.loops[*innerLoop].depth)) {
          innerLoop = index;
        }
      }
      if (!innerLoop) {
        continue;
      }
      std::vector<std::size_t> containingLoops;
      bool exact = true;
      std::uint64_t iterations = 1;
      for (std::optional<std::size_t> index = innerLoop; index;
           index = loops.loops[*index].parent) {
        if (!bounds[*index] || loops.loops[*index].latches.size() != 1 ||
            (bounds[*index]->maximumIterations != 0 &&
             iterations > std::numeric_limits<std::uint64_t>::max() /
                              bounds[*index]->maximumIterations)) {
          exact = false;
          break;
        }
        iterations *= bounds[*index]->maximumIterations;
        containingLoops.push_back(*index);
      }
      if (!exact || containingLoops.empty()) {
        continue;
      }
      const MirNaturalLoop &outer = loops.loops[containingLoops.back()];
      const MirPlaceEscapeFact *escape = aliases.escape(destination);
      if (escape != nullptr && escape->escapesBody()) {
        continue;
      }

      InstructionSite initialization;
      bool invalidWrites = false;
      for (const MirBlock &candidateBlock : body.blocks) {
        for (const MirInstruction &candidate : candidateBlock.instructions) {
          if (outer.contains(candidateBlock.id) &&
              mayMutateTrackedPlace(body, aliases, candidate, destination,
                                    closedCalls)) {
            invalidWrites = true;
          }
          if (!candidate.destination ||
              aliases.relation(destination, *candidate.destination) ==
                  MirAliasRelation::NoAlias) {
            continue;
          }
          if (candidate.id == assignment.id) {
            continue;
          }
          if (outer.contains(candidateBlock.id) ||
              initialization.instruction != nullptr ||
              (candidate.kind != MirInstructionKind::Initialize &&
               candidate.kind != MirInstructionKind::Assign) ||
              candidate.operands.size() != 1 ||
              !dominance.dominates(candidateBlock.id, outer.header)) {
            invalidWrites = true;
            continue;
          }
          initialization = {.block = &candidateBlock,
                            .instruction = &candidate};
        }
      }
      if (invalidWrites || initialization.instruction == nullptr) {
        continue;
      }
      const std::optional<IntegerFact> initial = literalOperandFact(
          body, initialization.instruction->operands.front());
      const std::optional<AbstractState> beforeAddition =
          stateBeforeInstruction(body, aliases, incoming, addition, closedCalls,
                                 address);
      const std::optional<IntegerFact> delta =
          beforeAddition
              ? integerForOperand(body, *beforeAddition, *deltaOperand)
              : std::nullopt;
      if (!initial || !singleton(*initial) || initial->domain != *domain ||
          !delta || delta->domain != *domain ||
          !checkedIntegerFits(CheckedIntegerValue{.magnitude = iterations},
                              *domain)) {
        continue;
      }
      const CheckedIntegerValue zero;
      const CheckedIntegerValue lowerDelta =
          compare(delta->lower, zero) < 0 ? delta->lower : zero;
      const CheckedIntegerValue upperDelta =
          compare(delta->upper, zero) > 0 ? delta->upper : zero;
      const CheckedIntegerValue count{.magnitude = iterations};
      const std::optional<CheckedIntegerValue> lowerContribution =
          evaluatedValue(evaluateCheckedIntegerBinary(
              CheckedIntegerOperation::Multiply, lowerDelta, count, *domain));
      const std::optional<CheckedIntegerValue> upperContribution =
          evaluatedValue(evaluateCheckedIntegerBinary(
              CheckedIntegerOperation::Multiply, upperDelta, count, *domain));
      const std::optional<CheckedIntegerValue> lower =
          lowerContribution ? evaluatedValue(evaluateCheckedIntegerBinary(
                                  CheckedIntegerOperation::Add, initial->lower,
                                  *lowerContribution, *domain))
                            : std::nullopt;
      const std::optional<CheckedIntegerValue> upper =
          upperContribution ? evaluatedValue(evaluateCheckedIntegerBinary(
                                  CheckedIntegerOperation::Add, initial->upper,
                                  *upperContribution, *domain))
                            : std::nullopt;
      if (!lower || !upper || compare(*lower, *upper) > 0) {
        continue;
      }
      Evidence evidence = merged(initial->evidence, delta->evidence);
      add(evidence, initialization.block->id);
      add(evidence, block.id);
      addInstruction(evidence, initialization.instruction->id);
      addInstruction(evidence, addition.instruction->id);
      addInstruction(evidence, assignment.id);
      addPlace(evidence, destination);
      for (const std::size_t index : containingLoops) {
        evidence = merged(std::move(evidence), bounds[index]->evidence);
      }
      result[destination] =
          IntegerFact{.domain = *domain,
                      .lower = *lower,
                      .upper = *upper,
                      .wideningEnvelope = std::pair{*lower, *upper},
                      .evidence = std::move(evidence)};
    }
  }
  return result;
}

[[nodiscard]] std::vector<AbstractState>
solveStatesOnce(const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
                const PlaceThresholds *thresholds = nullptr,
                const AbstractState *entryState = nullptr,
                ClosedCallRound *closedCalls = nullptr,
                MirBodyAddress address = {},
                const std::vector<bool> *wideningBlocks = nullptr) {
  AbstractState entry = entryState == nullptr ? AbstractState{} : *entryState;
  entry.reachable = true;
  MirForwardDataflowResult<AbstractState> solved = runMirForwardDataflow(
      body, std::move(entry),
      [&](const MirBlock &block, const AbstractState &incoming) {
        return outgoingEdges(
            body, block,
            transferBlock(body, aliases, block, incoming, thresholds,
                          closedCalls, address),
            aliases, closedCalls ? &closedCalls->program : nullptr, address);
      },
      [&](AbstractState &target, const AbstractState &incoming,
          MirDataflowMergeContext context) {
        // Every cycle of a reducible body passes through its header, so
        // widening there bounds every ascending chain. Facts inside the loop
        // are recomputed from that header state rather than widened again.
        const bool widen =
            context.widen &&
            (wideningBlocks == nullptr || context.edge.target == 0 ||
             context.edge.target > wideningBlocks->size() ||
             (*wideningBlocks)[context.edge.target - 1]);
        return mergeInto(target, incoming, widen);
      });
  if (!solved.converged()) {
    return {};
  }
  // Adopt the solved states instead of copying every block's maps while the
  // solver's own copy is still alive; the solver result is not reused.
  std::vector<AbstractState> incoming(body.blocks.size());
  for (std::size_t index = 0; index < solved.incoming.size(); ++index) {
    if (solved.incoming[index]) {
      incoming[index] = std::move(*solved.incoming[index]);
    }
  }
  return incoming;
}

// These inputs depend only on the body of the immutable program being
// analyzed. Context updates and proof replay still solve their own fact states.
struct SafetyControlFlow {
  explicit SafetyControlFlow(const MirBody &body)
      : dominance(computeMirDominance(body)),
        loops(dominance ? analyzeMirLoops(body, *dominance)
                        : MirLoopAnalysis{}) {
    if (dominance && !loops.hasIrreducibleControlFlow) {
      headers.assign(body.blocks.size(), false);
      for (const MirNaturalLoop &loop : loops.loops)
        if (loop.header != 0 && loop.header <= headers.size())
          headers[loop.header - 1] = true;
    }
  }

  std::optional<MirDominanceInfo> dominance;
  MirLoopAnalysis loops;
  std::vector<bool> headers;
};

struct SafetyBodyInputs {
  SafetyBodyInputs(const MirProgram &program, MirBodyAddress address,
                   const MirBody &body)
      : aliases(analyzeMirPlaceAliasEscape(program, address)), flow(body) {}

  MirPlaceAliasEscapeAnalysis aliases;
  SafetyControlFlow flow;
  std::optional<MirLocalCaptureAnalysis> captures;
};

using SafetyBodyInputCache =
    std::map<MirBodyAddress, std::optional<SafetyBodyInputs>,
             MirBodyAddressLess>;

[[nodiscard]] std::vector<AbstractState> solveStates(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const SafetyControlFlow &flow, const AbstractState *entryState = nullptr,
    ClosedCallRound *closedCalls = nullptr, MirBodyAddress address = {}) {
  const auto *wideningBlocks = flow.headers.empty() ? nullptr : &flow.headers;
  std::vector<AbstractState> initial = solveStatesOnce(
      body, aliases, nullptr, entryState, closedCalls, address, wideningBlocks);
  if (initial.empty()) {
    return {};
  }
  if (!flow.dominance) {
    return initial;
  }
  const PlaceThresholds thresholds =
      recurrenceThresholds(body, aliases, *flow.dominance, flow.loops, initial,
                           closedCalls, address);
  if (thresholds.empty()) {
    return initial;
  }
  return solveStatesOnce(body, aliases, &thresholds, entryState, closedCalls,
                         address, wideningBlocks);
}

[[nodiscard]] std::optional<std::size_t>
originFor(const MirInstruction &instruction, DefinedFailureOutcome outcome) {
  std::optional<std::size_t> result;
  for (std::size_t origin = 0;
       origin < instruction.definedFailure.localOrigins.size(); ++origin) {
    const auto &outcomes =
        instruction.definedFailure.localOrigins[origin].outcomes;
    if (std::find(outcomes.begin(), outcomes.end(), outcome) !=
        outcomes.end()) {
      if (result) {
        return std::nullopt;
      }
      result = origin;
    }
  }
  return result;
}

[[nodiscard]] std::optional<DefinedFailureOutcome>
uniqueOutcomeForCode(const MirInstruction &instruction,
                     DefinedFailureCode code) {
  std::optional<DefinedFailureOutcome> result;
  for (const DefinedFailureOrigin &origin :
       instruction.definedFailure.localOrigins) {
    for (const DefinedFailureOutcome outcome : origin.outcomes) {
      if (outcome.code != code) {
        continue;
      }
      if (result) {
        return std::nullopt;
      }
      result = outcome;
    }
  }
  return result;
}

void appendProof(MirSafetyAnalysis &analysis, MirBodyAddress address,
                 const MirBlock &block, const MirInstruction &instruction,
                 MirSafetyCheckFamily family, DefinedFailureOutcome outcome,
                 Evidence evidence) {
  const std::optional<std::size_t> origin = originFor(instruction, outcome);
  if (!origin) {
    return;
  }
  add(evidence, block.id);
  EvidenceIds ids = std::move(evidence).release();
  analysis.proofs.push_back(
      {.body = address,
       .block = block.id,
       .instruction = instruction.id,
       .discharge = {.family = family, .origin = *origin, .outcome = outcome},
       .relatedBlocks = std::move(ids.blocks),
       .relatedInstructions = std::move(ids.instructions),
       .relatedValues = std::move(ids.values),
       .relatedPlaces = std::move(ids.places)});
}

// appendProof needs a unique local failure origin. Contextual collection still
// transfers every instruction to discover calls, even if no proof can be
// emitted.
[[nodiscard]] auto proofEnd(const MirBlock &block) {
  return std::find_if(block.instructions.rbegin(), block.instructions.rend(),
                      [](const MirInstruction &instruction) {
                        return !instruction.tombstone &&
                               !instruction.definedFailure.localOrigins.empty();
                      })
      .base();
}

[[nodiscard]] bool hasProofSites(const MirBody &body) {
  return std::any_of(body.blocks.begin(), body.blocks.end(),
                     [](const MirBlock &block) {
                       return proofEnd(block) != block.instructions.begin();
                     });
}

void collectInstructionProofs(MirBodyAddress address, const MirBody &body,
                              const MirPlaceAliasEscapeAnalysis &aliases,
                              const MirProgram *program, const MirBlock &block,
                              const MirInstruction &instruction,
                              const AbstractState &state,
                              MirSafetyAnalysis &analysis) {
  if (instruction.kind == MirInstructionKind::Call &&
      instruction.intrinsic == IntrinsicKind::StorageBoundsCheck &&
      instruction.operands.size() == 2) {
    const std::optional<IntegerFact> index =
        integerForOperand(body, state, instruction.operands[0]);
    const std::optional<IntegerFact> length =
        integerForOperand(body, state, instruction.operands[1]);
    const std::optional<DefinedFailureOutcome> outcome =
        uniqueOutcomeForCode(instruction, DefinedFailureCode::IndexOutOfBounds);
    if (index && length && outcome && within(*index, *length)) {
      appendProof(analysis, address, block, instruction,
                  MirSafetyCheckFamily::Bounds, *outcome,
                  merged(index->evidence, length->evidence));
    } else if (outcome &&
               instruction.operands[0].type == SemanticType::UInt64) {
      // An unsigned index is never negative, so `index < length` from
      // a dominating comparison is the whole check.
      if (std::optional<Evidence> ordered = strictlyOrdered(
              body, state, instruction.operands[0], instruction.operands[1])) {
        appendProof(analysis, address, block, instruction,
                    MirSafetyCheckFamily::Bounds, *outcome,
                    std::move(*ordered));
      }
    }
  }
  const FixedArrayIndex fixed = fixedArrayIndex(body, state, instruction);
  if (fixed.index && fixed.parentsProven &&
      fixedArrayDimensionWithin(*fixed.index, fixed.length)) {
    Evidence evidence = fixed.index->evidence;
    addPlace(evidence, fixed.arrayPlace);
    addPlace(evidence, fixed.elementPlace);
    appendProof(analysis, address, block, instruction,
                MirSafetyCheckFamily::Bounds,
                {.code = DefinedFailureCode::IndexOutOfBounds,
                 .detail = DefinedFailureDetail::FixedArray},
                std::move(evidence));
  }

  if (instruction.kind == MirInstructionKind::Compute ||
      instruction.kind == MirInstructionKind::Assign ||
      instruction.kind == MirInstructionKind::Modify) {
    const std::optional<IntegerFact> result =
        instruction.kind == MirInstructionKind::Compute
            ? computeIntegerFact(body, state, instruction)
            : compoundIntegerFact(body, program, address, aliases, state,
                                  instruction);
    DefinedFailureDetail detail = DefinedFailureDetail::None;
    if (instruction.operation == MirOperation::Add ||
        instruction.operation == MirOperation::AddAssign) {
      detail = DefinedFailureDetail::Addition;
    } else if (instruction.operation == MirOperation::Subtract ||
               instruction.operation == MirOperation::SubtractAssign) {
      detail = DefinedFailureDetail::Subtraction;
    } else if (instruction.operation == MirOperation::Multiply ||
               instruction.operation == MirOperation::MultiplyAssign) {
      detail = DefinedFailureDetail::Multiplication;
    } else if (instruction.operation == MirOperation::Negate) {
      detail = DefinedFailureDetail::Negation;
    }
    if (result && detail != DefinedFailureDetail::None) {
      appendProof(
          analysis, address, block, instruction,
          MirSafetyCheckFamily::ArithmeticOverflow,
          {.code = DefinedFailureCode::IntegerOverflow, .detail = detail},
          result->evidence);
    }
    if (result && instruction.operation == MirOperation::Remainder) {
      appendProof(analysis, address, block, instruction,
                  MirSafetyCheckFamily::ArithmeticDomain,
                  {.code = DefinedFailureCode::ModuloByZero,
                   .detail = DefinedFailureDetail::IntegerModulo},
                  result->evidence);
    }
  }
}

void collectProofs(MirBodyAddress address, const MirBody &body,
                   const MirPlaceAliasEscapeAnalysis &aliases,
                   const std::vector<AbstractState> &incoming,
                   MirSafetyAnalysis &analysis,
                   ClosedCallRound *closedCalls = nullptr) {
  const MirProgram *program = closedCalls ? &closedCalls->program : nullptr;
  for (const MirBlock &block : body.blocks) {
    if (block.id == 0 || block.id > incoming.size() ||
        !incoming[block.id - 1].reachable)
      continue;
    const auto end = closedCalls ? block.instructions.end() : proofEnd(block);
    if (end == block.instructions.begin())
      continue;
    AbstractState state = incoming[block.id - 1];
    for (auto it = block.instructions.begin(); it != end; ++it) {
      if (it->tombstone)
        continue;
      if (!it->definedFailure.localOrigins.empty())
        collectInstructionProofs(address, body, aliases, program, block, *it,
                                 state, analysis);
      applyInstruction(body, aliases, block, *it, state, nullptr, closedCalls,
                       address);
    }
  }
}

[[nodiscard]] bool proofLess(const MirSafetyProof &left,
                             const MirSafetyProof &right) {
  return std::tuple{left.block,
                    left.instruction,
                    static_cast<std::size_t>(left.discharge.family),
                    left.discharge.origin,
                    static_cast<std::size_t>(left.discharge.outcome.code),
                    static_cast<std::size_t>(left.discharge.outcome.detail),
                    left.relatedBlocks,
                    left.relatedInstructions,
                    left.relatedValues,
                    left.relatedPlaces} <
         std::tuple{right.block,
                    right.instruction,
                    static_cast<std::size_t>(right.discharge.family),
                    right.discharge.origin,
                    static_cast<std::size_t>(right.discharge.outcome.code),
                    static_cast<std::size_t>(right.discharge.outcome.detail),
                    right.relatedBlocks,
                    right.relatedInstructions,
                    right.relatedValues,
                    right.relatedPlaces};
}

[[nodiscard]] MirPlaceId rootForBinding(const MirBody &body,
                                        HirBindingId binding) {
  const MirPlace *best = nullptr;
  for (const MirPlace &place : body.places) {
    if (place.root != MirPlaceRootKind::Binding || place.binding != binding ||
        !std::all_of(place.projections.begin(), place.projections.end(),
                     [](const MirPlaceProjection &projection) {
                       return transparentRootProjection(projection.kind);
                     })) {
      continue;
    }
    if (best == nullptr ||
        place.projections.size() < best->projections.size()) {
      best = &place;
    }
  }
  return best == nullptr ? 0 : best->id;
}

[[nodiscard]] MirPlaceId thisRoot(const MirBody &body) {
  const auto found = std::find_if(
      body.places.begin(), body.places.end(), [](const MirPlace &place) {
        return place.root == MirPlaceRootKind::This &&
               std::all_of(place.projections.begin(), place.projections.end(),
                           [](const MirPlaceProjection &projection) {
                             return transparentRootProjection(projection.kind);
                           });
      });
  return found == body.places.end() ? 0 : found->id;
}

[[nodiscard]] std::optional<IndexedAggregateAccess>
indexedAggregateAccess(const MirProgram *program, const MirBody &body,
                       const MirPlaceAliasEscapeAnalysis &aliases,
                       MirPlaceId placeId) {
  const MirPlace *place = body.findPlace(placeId);
  if (program == nullptr || place == nullptr) {
    return std::nullopt;
  }

  const auto directIndex =
      std::find_if(place->projections.begin(), place->projections.end(),
                   [](const MirPlaceProjection &projection) {
                     return projection.kind == MirProjectionKind::Index ||
                            projection.kind == MirProjectionKind::RawIndex;
                   });
  if (directIndex != place->projections.end()) {
    if (!std::all_of(place->projections.begin(), directIndex,
                     [](const MirPlaceProjection &projection) {
                       return transparentRootProjection(projection.kind);
                     })) {
      return std::nullopt;
    }
    FieldPath field;
    for (auto projection = std::next(directIndex);
         projection != place->projections.end(); ++projection) {
      if (projection->kind != MirProjectionKind::Field ||
          projection->field == 0) {
        return std::nullopt;
      }
      field.push_back(projection->field);
    }
    const MirPlaceId root = aggregateRoot(body, aliases, placeId);
    return root == 0 ? std::nullopt
                     : std::optional<IndexedAggregateAccess>{
                           {.root = root, .field = std::move(field)}};
  }

  // Source-defined owners use general raw lifetime operations. No private
  // prefix-container accessor supplies an implicit element-value summary.
  return std::nullopt;
}

void sanitizeObject(const MirProgram &, const SemanticType &type,
                    ObjectFact &object) {
  const SemanticType &valueType =
      type.kind == SemanticType::Reference && type.arguments.size() == 1
          ? type.arguments.front()
          : type;
  if (valueType.kind != SemanticType::Array) {
    object.elements.reset();
    object.elementIntegers.clear();
  }
}
[[nodiscard]] bool mergeObject(ObjectFact &target, const ObjectFact &incoming,
                               bool widen) {
  const ObjectFact before = target;
  const auto empty = [](const ObjectFact &object, const PrefixField &path) {
    const auto end = object.integers.find(path.end);
    return end != object.integers.end() && singleton(end->second) &&
           !end->second.lower.negative && end->second.lower.magnitude == 0;
  };
  for (auto entry = target.prefixes.begin(); entry != target.prefixes.end();) {
    if (empty(incoming, entry->first)) {
      ++entry;
      continue;
    }
    const auto found = incoming.prefixes.find(entry->first);
    if (found == incoming.prefixes.end() ||
        found->second.domain != entry->second.domain) {
      entry = target.prefixes.erase(entry);
      continue;
    }
    entry->second = empty(before, entry->first)
                        ? found->second
                        : joinedInteger(entry->second, found->second, widen);
    ++entry;
  }
  for (const auto &[path, fact] : incoming.prefixes)
    if (!target.prefixes.contains(path) && empty(before, path) &&
        target.prefixes.size() < 64)
      target.prefixes.emplace(path, fact);
  joinIntegers(target.integers, incoming.integers, widen);
  joinIntegers(target.scalarPointees, incoming.scalarPointees, widen);
  joinOptionalInteger(target.elements, incoming.elements, widen);
  joinIntegers(target.elementIntegers, incoming.elementIntegers, widen);
  return target != before;
}

template <typename T, typename Merge>
bool mergeObserved(ObservedFact<T> &target, const ObservedFact<T> &incoming,
                   Merge merge) {
  if (!incoming.observed) {
    return false;
  }
  if (!target.observed) {
    target = incoming;
    return true;
  }
  const ObservedFact<T> before = target;
  if (!target.fact || !incoming.fact) {
    target.fact.reset();
  } else {
    merge(*target.fact, *incoming.fact);
  }
  return target != before;
}

[[nodiscard]] bool mergeContext(ClosedCallContext &target,
                                const ClosedCallContext &incoming, bool widen) {
  if (!incoming.reached) {
    return false;
  }
  if (!target.reached) {
    target = incoming;
    return true;
  }
  const ClosedCallContext before = target;
  mergeObserved(target.receiver, incoming.receiver,
                [widen](ObjectFact &left, const ObjectFact &right) {
                  (void)mergeObject(left, right, widen);
                });
  const std::size_t argumentCount =
      std::max(target.arguments.size(), incoming.arguments.size());
  target.arguments.resize(argumentCount,
                          ObservedFact<IntegerFact>{.observed = true});
  target.argumentObjects.resize(argumentCount,
                                ObservedFact<ObjectFact>{.observed = true});
  for (std::size_t index = 0; index < argumentCount; ++index) {
    const ObservedFact<IntegerFact> incomingInteger =
        index < incoming.arguments.size()
            ? incoming.arguments[index]
            : ObservedFact<IntegerFact>{.observed = true};
    const ObservedFact<ObjectFact> incomingObject =
        index < incoming.argumentObjects.size()
            ? incoming.argumentObjects[index]
            : ObservedFact<ObjectFact>{.observed = true};
    mergeObserved(target.arguments[index], incomingInteger,
                  [widen](IntegerFact &left, const IntegerFact &right) {
                    left = joinedInteger(left, right, widen);
                  });
    mergeObserved(target.argumentObjects[index], incomingObject,
                  [widen](ObjectFact &left, const ObjectFact &right) {
                    (void)mergeObject(left, right, widen);
                  });
  }
  return target != before;
}

[[nodiscard]] std::vector<HirBindingId>
parameterBindings(const MirProgram &program, MirBodyAddress address) {
  const std::vector<HirBindingId> *declared = nullptr;
  if (address.kind == MirBodyKind::Function) {
    const MirFunctionInstance *function =
        program.findFunctionInstance(address.owner);
    if (function)
      declared = &function->parameterBindings;
  } else if (address.kind == MirBodyKind::Constructor) {
    const MirConstructorInstance *constructor =
        program.findConstructorInstance(address.owner);
    if (constructor)
      declared = &constructor->parameterBindings;
  }
  const auto *body = findMirBody(program, address);
  if (!declared || !body)
    return {};
  // MIR preserves one source binding for a concrete pack, while invocation
  // types and operands are flattened. Translate that binding through its
  // verified pack shape, including an empty pack, before matching ordinals.
  // parameterOrdinal still requires exact per-element projected types.
  std::vector<HirBindingId> result;
  for (const auto binding : *declared) {
    const auto *place = body->findPlace(rootForBinding(*body, binding));
    if (place && place->type.kind == SemanticType::TypePack) {
      if (!place->type.concretePack)
        return {};
      result.insert(result.end(), place->type.arguments.size(), binding);
    } else {
      result.push_back(binding);
    }
  }
  return result;
}

[[nodiscard]] std::vector<SemanticType>
parameterTypes(const MirProgram &program, MirBodyAddress address) {
  if (address.kind == MirBodyKind::Function) {
    const MirFunctionInstance *function =
        program.findFunctionInstance(address.owner);
    return function == nullptr ? std::vector<SemanticType>{}
                               : function->parameterTypes;
  }
  if (address.kind == MirBodyKind::Constructor) {
    const MirConstructorInstance *constructor =
        program.findConstructorInstance(address.owner);
    return constructor == nullptr ? std::vector<SemanticType>{}
                                  : constructor->parameterTypes;
  }
  return {};
}

[[nodiscard]] AbstractState
entryStateForContext(const MirProgram &program, MirBodyAddress address,
                     const MirBody &body,
                     const MirPlaceAliasEscapeAnalysis &aliases,
                     const ClosedCallContext &context) {
  AbstractState entry;
  entry.reachable = true;
  const std::vector<HirBindingId> bindings =
      parameterBindings(program, address);
  const auto types = parameterTypes(program, address);
  const auto roots = parameterPlaces(program, address, body);
  // A function may name the initial pointer value in an ordinary owned field
  // of its receiver or checked-reference parameter. Do not seed constructor
  // receivers (not initialized yet), local objects, stored references, unions,
  // raw dereferences or capability backing paths. Exact writes retire the
  // field relation; it is never recreated from a later arbitrary load.
  if (address.kind == MirBodyKind::Function) {
    std::size_t remaining = 1024;
    const auto seed = [&](const auto &self, MirPlaceId root,
                          const SemanticType &type, FieldPath path) -> void {
      if (!remaining || path.size() > 32)
        return;
      --remaining;
      if (type.kind == SemanticType::RawPointer && type.arguments.size() == 1) {
        const auto *live =
            liveOwnedPathType(&program, address, body, root, path);
        if (!path.empty() && live && *live == type)
          entry.fieldAddresses.emplace(
              FieldOrigin{root, path},
              ScalarAddress{.kind = AddressOriginKind::EntryPointerField,
                            .place = root,
                            .field = path,
                            .fieldPointee = type.arguments.front()});
        return;
      }
      if (type.kind != SemanticType::Class)
        return;
      const auto record = std::find_if(
          program.classInstances().begin(), program.classInstances().end(),
          [&](const auto &candidate) { return candidate.type == type; });
      if (record == program.classInstances().end() ||
          record->kind == ClassKind::Union ||
          record->compilerCapability != CompilerCapabilityTypeKind::None)
        return;
      for (const auto &field : record->declaredFields) {
        auto nested = path;
        nested.push_back(field.symbol);
        self(self, root, field.type, std::move(nested));
      }
    };
    if (const auto *type = implicitReceiverType(&program, address))
      seed(seed, aliases.canonicalPlace(thisRoot(body)), *type, {});
    for (std::size_t index = 0; index < bindings.size() && index < types.size();
         ++index)
      if (types[index].kind == SemanticType::Reference &&
          types[index].arguments.size() == 1)
        if (const auto root = roots[index])
          seed(seed, aliases.canonicalPlace(root),
               types[index].arguments.front(), {});
  }
  for (std::size_t index = 0; index < bindings.size() && index < types.size();
       ++index) {
    if (types[index].kind != SemanticType::RawPointer ||
        types[index].arguments.size() != 1)
      continue;
    const auto root = roots[index];
    const auto *place = body.findPlace(root);
    if (place && place->type == types[index])
      entry.scalarAddressPlaces[aliases.canonicalPlace(root)] =
          ScalarAddress{.kind = AddressOriginKind::EntryPointer, .place = root};
  }
  for (std::size_t index = 0;
       index < bindings.size() && index < context.arguments.size(); ++index) {
    const MirPlaceId root = roots[index];
    if (root == 0) {
      continue;
    }
    if (context.arguments[index].observed && context.arguments[index].fact) {
      IntegerFact fact = *context.arguments[index].fact;
      stabilize(fact);
      entry.integerPlaces[aliases.canonicalPlace(root)] =
          rebased(std::move(fact), 0, 0, 0, root);
    }
    if (index < context.argumentObjects.size() &&
        context.argumentObjects[index].observed &&
        context.argumentObjects[index].fact) {
      ObjectFact object = *context.argumentObjects[index].fact;
      if (index < types.size()) {
        sanitizeObject(program, types[index], object);
      }
      stabilize(object);
      seedObjectFact(body, aliases, root, object, entry);
    }
  }
  if (context.receiver.observed && context.receiver.fact) {
    const MirPlaceId root = thisRoot(body);
    ObjectFact object = *context.receiver.fact;
    if (address.kind == MirBodyKind::Function) {
      const MirFunctionInstance *function =
          program.findFunctionInstance(address.owner);
      const MirClassInstance *owner =
          function && function->owner
              ? program.findClassInstance(*function->owner)
              : nullptr;
      if (owner != nullptr) {
        sanitizeObject(program, owner->type, object);
      }
    }
    stabilize(object);
    seedObjectFact(body, aliases, root, object, entry);
  }
  // Contexts describe memory at the current input's pointer-field value, not
  // the field's own storage. Entry identities are generated above from typed
  // owned paths; no arbitrary load recreates an identity after a write.
  for (const auto &[field, pointer] : entry.fieldAddresses) {
    const auto object = entry.objects.find(field.root);
    if (object == entry.objects.end())
      continue;
    for (const auto &[path, fact] : object->second.scalarPointees) {
      if (path.pointer != field.path)
        continue;
      const auto cell = projectPointee(&program, body, pointer, path.subobject);
      const auto *type = cell ? addressPointeeType(body, *cell) : nullptr;
      if (type && constantIntegerDomain(*type) == fact.domain)
        publishConstructedScalar(entry, addressKey(*cell),
                                 ConstructedScalar{rebased(fact)});
    }
  }
  // Identity with an entry field does not require a known numerical envelope.
  // Seed from the same typed owned-path profile even when one calling context
  // has an unknown/overflowing value. No raw pointee or stored reference is
  // traversed, and large/deep records conservatively omit excess paths.
  if (address.kind == MirBodyKind::Function) {
    std::size_t remaining = 1024;
    const auto seed = [&](const auto &self, const SemanticType &type,
                          FieldPath path) -> void {
      if (!remaining || path.size() > 32)
        return;
      --remaining;
      if (const auto domain = constantIntegerDomain(type)) {
        if (!path.empty() && liveScalarPath(&program, address, body, 0, path))
          entry.entryRelativeFields.emplace(
              path, EntryRelativeField{
                        .field = path, .domain = *domain, .offset = {}});
        return;
      }
      if (type.kind != SemanticType::Class)
        return;
      const auto record = std::find_if(
          program.classInstances().begin(), program.classInstances().end(),
          [&](const auto &candidate) { return candidate.type == type; });
      if (record == program.classInstances().end() ||
          record->kind == ClassKind::Union ||
          record->compilerCapability != CompilerCapabilityTypeKind::None)
        return;
      for (const auto &field : record->declaredFields) {
        auto nested = path;
        nested.push_back(field.symbol);
        self(self, field.type, std::move(nested));
      }
    };
    if (const auto *type = implicitReceiverType(&program, address))
      seed(seed, *type, {});
  }
  return entry;
}

[[nodiscard]] ObservedFact<ObjectFact>
objectAtExits(const MirProgram &program, const MirBody &body,
              const MirPlaceAliasEscapeAnalysis &aliases,
              const std::vector<AbstractState> &exits, MirPlaceId root,
              const SemanticType &type) {
  ObservedFact<ObjectFact> result;
  result.observed = true;
  for (const AbstractState &state : exits) {
    std::optional<ObjectFact> object =
        extractObjectFact(body, aliases, root, state);
    if (object) {
      sanitizeObject(program, type, *object);
    }
    if (!result.fact) {
      if (!object) {
        result.fact.reset();
        return result;
      }
      result.fact = std::move(*object);
      continue;
    }
    if (!object) {
      result.fact.reset();
      return result;
    }
    (void)mergeObject(*result.fact, *object, false);
  }
  return result;
}

[[nodiscard]] FieldPath prefixedFieldPath(SymbolId field,
                                          const FieldPath &suffix = {}) {
  FieldPath result;
  result.reserve(suffix.size() + 1);
  result.push_back(field);
  result.insert(result.end(), suffix.begin(), suffix.end());
  return result;
}

[[nodiscard]] ObservedFact<ObjectFact> fieldInitializersAtExits(
    const MirBody &body, const MirPlaceAliasEscapeAnalysis &aliases,
    const MirClassInstance &owner, const std::vector<AbstractState> &exits) {
  ObservedFact<ObjectFact> result{.observed = true};
  for (const AbstractState &state : exits) {
    ObjectFact object;
    for (const MirClassFieldInfo &field : owner.declaredFields) {
      const MirPlaceId fieldRoot = rootForBinding(body, field.field);
      if (fieldRoot == 0) {
        continue;
      }
      const MirPlaceId root = aliases.canonicalPlace(fieldRoot);
      if (const auto integer = state.integerPlaces.find(root);
          integer != state.integerPlaces.end()) {
        object.integers.insert_or_assign(FieldPath{field.symbol},
                                         integer->second);
      }
      if (const std::optional<ObjectFact> nested =
              extractObjectFact(body, aliases, root, state)) {
        for (const auto &[path, fact] : nested->integers) {
          object.integers.insert_or_assign(
              prefixedFieldPath(field.symbol, path), fact);
        }
      }
    }
    if (!result.fact) {
      result.fact = std::move(object);
    } else {
      (void)mergeObject(*result.fact, object, false);
    }
  }
  return result;
}

// Exports what callers may learn from a returned (or constructed) payload
// carrier's alternative: the receiver and checked reference postconditions of
// the exits that can produce each alternative, and a boolean result computed
// from an input carrier's alternative. An exit whose carrier is unknown
// contributes to every alternative; disagreeing exits export nothing.
void exportTagSummary(const MirProgram &program, MirBodyAddress address,
                      const MirBody &body,
                      const MirPlaceAliasEscapeAnalysis &aliases,
                      const MirFunctionInstance *function,
                      const MirClassInstance *constructorOwner,
                      const std::vector<AbstractState> &exits,
                      const std::vector<std::optional<MirOperand>> &values,
                      const std::vector<HirBindingId> &bindings,
                      const std::vector<SemanticType> &types,
                      ClosedCallSummary &summary) {
  const MirPlaceId receiverRoot = aliases.canonicalPlace(thisRoot(body));
  const bool member = function && function->owner;
  std::vector<std::pair<std::size_t, MirPlaceId>> references;
  for (std::size_t index = 0; index < bindings.size() && index < types.size();
       ++index)
    if (types[index].kind == SemanticType::Reference)
      if (const auto root = rootForBinding(body, bindings[index]))
        references.emplace_back(index, aliases.canonicalPlace(root));
  const auto exported =
      [&](const FieldOrigin &carrier) -> std::optional<InputField> {
    if (member && carrier.root == receiverRoot)
      return InputField{std::nullopt, carrier.path};
    for (const auto &[index, root] : references)
      if (carrier.root == root)
        return InputField{index, carrier.path};
    return std::nullopt;
  };

  const SemanticType *carrierType =
      constructorOwner ? &constructorOwner->type : &body.returnType;
  if (carrierType->kind == SemanticType::Class ||
      carrierType->kind == SemanticType::Enum) {
    std::optional<FieldPath> path;
    bool consistent = true;
    std::vector<std::optional<TagAlternatives>> carriers(exits.size());
    for (std::size_t index = 0; index < exits.size(); ++index) {
      if (constructorOwner) {
        if (const auto found =
                exits[index].placeAlternatives.find(receiverRoot);
            found != exits[index].placeAlternatives.end())
          carriers[index] = found->second;
      } else if (index < values.size() && values[index]) {
        carriers[index] =
            operandAlternatives(body, aliases, exits[index], *values[index]);
      }
      if (!carriers[index])
        continue;
      if (path && *path != carriers[index]->path)
        consistent = false;
      path = carriers[index]->path;
    }
    const auto *sum = path && consistent
                          ? payloadAtPath(&program, *carrierType, *path)
                          : nullptr;
    if (sum) {
      std::map<std::size_t, std::vector<AbstractState>> alternativeExits;
      for (std::size_t index = 0; index < exits.size(); ++index) {
        if (!carriers[index]) {
          for (const auto &variant : sum->variants)
            alternativeExits[variant.variantIndex].push_back(exits[index]);
          continue;
        }
        for (const auto &[variant, facts] : carriers[index]->facts) {
          AbstractState state = exits[index];
          for (const auto &[origin, fact] : facts)
            publishFieldFact(body, state, origin, fact);
          alternativeExits[variant].push_back(std::move(state));
        }
      }
      InputAlternatives result{.path = *path};
      for (const auto &[variant, states] : alternativeExits) {
        auto &fields = result.facts[variant];
        const auto collect = [&](std::optional<std::size_t> parameter,
                                 const ObservedFact<ObjectFact> &object) {
          if (!object.fact)
            return;
          for (const auto &[field, fact] : object.fact->integers)
            if (fields.size() < maxTagFacts)
              fields.emplace(InputField{parameter, field}, fact);
        };
        if (member)
          if (const auto *owner = program.findClassInstance(*function->owner))
            collect(std::nullopt, objectAtExits(program, body, aliases, states,
                                                receiverRoot, owner->type));
        for (const auto &[index, root] : references)
          collect(index, objectAtExits(program, body, aliases, states, root,
                                       types[index]));
      }
      summary.resultAlternatives = std::move(result);
    }
  }

  if (constructorOwner || body.returnType != SemanticType::Bool)
    return;
  std::optional<InputField> carrier;
  std::map<std::size_t, std::optional<bool>> results;
  for (std::size_t index = 0; index < exits.size(); ++index) {
    const AbstractState &exit = exits[index];
    if (index >= values.size() || !values[index] ||
        values[index]->kind != MirOperandKind::Value)
      return;
    const MirValueId value = values[index]->value;
    std::optional<FieldOrigin> origin;
    // Absent: this exit cannot run for that alternative. Empty: unknown.
    std::map<std::size_t, std::optional<bool>> exitResults;
    if (const auto predicate = exit.tagPredicates.find(value);
        predicate != exit.tagPredicates.end()) {
      origin = predicate->second.carrier;
      const auto *sum = carrierPayload(&program, address, body, *origin);
      if (!sum)
        return;
      const auto known = exit.placeAlternatives.find(origin->root);
      for (const auto &variant : sum->variants) {
        if (known != exit.placeAlternatives.end() &&
            known->second.path == origin->path &&
            !known->second.facts.contains(variant.variantIndex))
          continue;
        const auto result =
            predicate->second.results.find(variant.variantIndex);
        exitResults[variant.variantIndex] =
            result == predicate->second.results.end()
                ? std::nullopt
                : std::optional<bool>{result->second};
      }
    } else {
      const auto *definition = definingInstruction(body, value);
      const bool *literal =
          definition && definition->kind == MirInstructionKind::Compute &&
                  definition->operation == MirOperation::Literal &&
                  definition->literal
              ? std::get_if<bool>(&*definition->literal)
              : nullptr;
      if (!literal)
        return;
      for (const auto &[root, alternatives] : exit.placeAlternatives) {
        const FieldOrigin candidate{.root = root, .path = alternatives.path};
        if (!exported(candidate))
          continue;
        if (origin)
          return;
        origin = candidate;
        for (const auto &[variant, facts] : alternatives.facts) {
          (void)facts;
          exitResults[variant] = *literal;
        }
      }
    }
    if (!origin)
      return;
    const auto input = exported(*origin);
    if (!input || (carrier && *carrier != *input))
      return;
    carrier = input;
    for (const auto &[variant, result] : exitResults) {
      const auto [slot, inserted] = results.try_emplace(variant, result);
      if (!inserted && slot->second != result)
        slot->second.reset();
    }
  }
  if (!carrier)
    return;
  InputTagPredicate predicate{.carrier = *carrier};
  for (const auto &[variant, result] : results)
    if (result)
      predicate.results.emplace(variant, *result);
  if (!predicate.results.empty())
    summary.resultPredicate = std::move(predicate);
}

struct ContextualBodyResult {
  ClosedCallSummary summary;
  MirSafetyAnalysis safety;
};

// All-path noninterference over invocation-local allocation provenance. Typed
// passive records transport tokens; tokens are not memory or ownership facts.
[[nodiscard]] FreshStorageProfile
freshStorageProfile(const MirProgram &program, MirBodyAddress address,
                    const MirBody &body, const SafetyControlFlow &flow,
                    const ClosedCallRound &round) {
  FreshStorageProfile result;
  const auto *function = address.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(address.owner)
                             : nullptr;
  const auto *constructor = address.kind == MirBodyKind::Constructor
                                ? program.findConstructorInstance(address.owner)
                                : nullptr;
  if ((!function && !constructor) || body.blocks.size() > 96 ||
      body.instructionCount() > 512)
    return result;
  const auto *receiverClass = function && function->owner
                                  ? program.findClassInstance(*function->owner)
                                  : nullptr;
  if (function && function->owner &&
      (!receiverClass || receiverClass->cOpaqueHandle ||
       receiverClass->compilerCapability != CompilerCapabilityTypeKind::None ||
       receiverClass->unionLayout || receiverClass->abstract ||
       receiverClass->polymorphic || !receiverClass->bases.empty() ||
       !receiverClass->structuralBases.empty()))
    return {};
  const auto bindings = parameterBindings(program, address);
  const auto types = parameterTypes(program, address);
  if (bindings.size() != types.size())
    return result;
  const auto recordFor =
      [&](const SemanticType &type) -> const MirClassInstance * {
    const MirClassInstance *record =
        findClass(program, type, MirClassTypeMatch::Unique);
    return record;
  };
  const auto passiveType = [&](auto &&, const SemanticType &type,
                               unsigned) -> bool {
    std::size_t remaining = 128;
    const auto visit = [&](auto &&self, const SemanticType &type,
                           unsigned depth) -> bool {
      if (depth > 8 || !remaining)
        return false;
      --remaining;
      if (const auto *sum = program.findPayloadEnum(type)) {
        if (sum->traits.containsBorrowedState || sum->requiresActiveCleanup ||
            sum->variants.size() > 16)
          return false;
        std::set<SymbolId> symbols;
        for (const auto &variant : sum->variants) {
          if (variant.payloadTypes.size() != variant.payloadSymbols.size() ||
              variant.payloadTypes.size() > 16)
            return false;
          for (std::size_t i = 0; i < variant.payloadTypes.size(); ++i)
            if (!variant.payloadSymbols[i] ||
                !symbols.insert(variant.payloadSymbols[i]).second ||
                !self(self, variant.payloadTypes[i], depth + 1))
              return false;
        }
        return true;
      }
      if (isMirScalarValueType(&program, type))
        return true;
      if (type.kind != SemanticType::Class)
        return false;
      const auto *record = recordFor(type);
      if (!record || record->destructor || record->cOpaqueHandle ||
          record->destructorStatus != SpecialMemberStatus::Generated ||
          record->compilerCapability != CompilerCapabilityTypeKind::None ||
          record->traits.containsBorrowedState || record->unionLayout ||
          record->polymorphic || record->abstract || !record->bases.empty() ||
          !record->structuralBases.empty() ||
          record->declaredFields.size() > 16 ||
          !isMirStructuralValueType(program, type,
                                    MirStructuralValueOperation::Drop))
        return false;
      std::set<SymbolId> symbols;
      for (const auto &field : record->declaredFields)
        if (!field.symbol || !symbols.insert(field.symbol).second ||
            !self(self, field.type, depth + 1))
          return false;
      return true;
    };
    return visit(visit, type, 0);
  };
  const auto passiveRecord =
      [&](const SemanticType &type) -> const MirClassInstance * {
    return type.kind == SemanticType::Class && passiveType(passiveType, type, 0)
               ? recordFor(type)
               : nullptr;
  };
  const MirClassInstance *constructed =
      constructor ? program.findClassInstance(constructor->owner) : nullptr;
  if (constructor) {
    if (!constructed || !passiveRecord(constructed->type))
      return {};
    const auto initializer = round.summaries.find(
        {.kind = MirBodyKind::FieldInitializers, .owner = constructor->owner});
    if (initializer == round.summaries.end() || !initializer->second.complete ||
        initializer->second.hasOpaqueEffects ||
        initializer->second.mayWriteGlobals ||
        round.rejected.contains(
            MirBodyAddress{.kind = MirBodyKind::FieldInitializers,
                           .owner = constructor->owner}))
      return {};
  }
  const auto passiveTemporary = [&](const MirPlace &place) {
    return place.root == MirPlaceRootKind::Temporary &&
           place.projections.empty() && !place.foreignStorage &&
           !place.traits.containsBorrowedState &&
           passiveType(passiveType, place.type, 0);
  };
  const auto temporaryCopy = [&](const MirInstruction &instruction) {
    const auto *destination = instruction.destination
                                  ? body.findPlace(*instruction.destination)
                                  : nullptr;
    return destination && passiveTemporary(*destination) &&
           instruction.kind == MirInstructionKind::CallInput &&
           isMirStructuralValueTransfer(program, instruction);
  };
  // Materialized scalar control-flow values have no storage provenance to
  // publish. Their complete instruction effects are still checked below.
  const auto scalarTemporaryStore = [&](const MirInstruction &instruction) {
    const auto *place = instruction.destination
                            ? body.findPlace(*instruction.destination)
                            : nullptr;
    return place && passiveTemporary(*place) &&
           (constantIntegerDomain(place->type) ||
            place->type == SemanticType::Bool || floatingScalar(place->type)) &&
           (instruction.kind == MirInstructionKind::Initialize ||
            instruction.kind == MirInstructionKind::Assign);
  };
  const auto &dominance = flow.dominance;
  if (!dominance || !flow.loops.loops.empty() ||
      flow.loops.hasIrreducibleControlFlow)
    return result;
  using Origins = FreshPointerOrigins;
  std::map<HirBindingId, std::vector<InstructionSite>> stores;
  std::map<FieldPath, InstructionSite> receiverStores;
  const auto ownedBinding = [&](const MirPlace &place) {
    if (place.root != MirPlaceRootKind::Binding || !place.binding ||
        !place.projections.empty() || place.foreignStorage ||
        place.traits.containsBorrowedState)
      return false;
    const auto *root = body.findPlace(rootForBinding(body, place.binding));
    if (!root || !root->projections.empty() || root->foreignStorage ||
        root->type != place.type || root->type.kind == SemanticType::Reference)
      return false;
    for (const auto &view : body.places)
      if (view.root == MirPlaceRootKind::Binding &&
          view.binding == place.binding && view.projections.empty() &&
          (view.type != place.type || view.foreignStorage ||
           view.traits.containsBorrowedState))
        return false;
    for (std::size_t index = 0; index < bindings.size(); ++index)
      if (bindings[index] == place.binding && types[index] != place.type)
        return false;
    return true;
  };

  const auto ownFields =
      [&](const MirPlace &place) -> std::optional<FieldPath> {
    FieldPath path;
    for (const auto &projection : place.projections) {
      if (projection.kind != MirProjectionKind::Field || !projection.field)
        return std::nullopt;
      path.push_back(projection.field);
    }
    return path;
  };
  // An incoming checked reference is not local storage. Preserve its formal
  // identity and permit only the exact outer dereference followed by fields.
  const auto referenceInput =
      [&](const MirPlace &place) -> std::optional<InputField> {
    if (place.root != MirPlaceRootKind::Binding || place.foreignStorage ||
        place.projections.empty() ||
        place.projections.front().kind != MirProjectionKind::Dereference)
      return std::nullopt;
    for (std::size_t index = 0; index < bindings.size(); ++index) {
      if (bindings[index] != place.binding ||
          types[index].kind != SemanticType::Reference ||
          types[index].arguments.size() != 1)
        continue;
      const auto *root = body.findPlace(rootForBinding(body, place.binding));
      if (!root || root->type != types[index] || root->foreignStorage ||
          !root->projections.empty())
        return std::nullopt;
      const SemanticType *type = &types[index].arguments.front();
      FieldPath path;
      for (std::size_t i = 1; i < place.projections.size(); ++i) {
        const auto &projection = place.projections[i];
        if (projection.kind != MirProjectionKind::Field || !projection.field)
          return std::nullopt;
        type = ordinaryFieldType(&program, type, projection.field);
        if (!type)
          return std::nullopt;
        path.push_back(projection.field);
      }
      return *type == place.type ? std::optional<InputField>{{index, path}}
                                 : std::nullopt;
    }
    return std::nullopt;
  };
  for (const auto &block : body.blocks)
    if (dominance->isReachable(block.id))
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || !instruction.destination ||
            instruction.kind == MirInstructionKind::Drop ||
            temporaryCopy(instruction) || scalarTemporaryStore(instruction) ||
            initializesReturnedReferenceCarrier(program, body, instruction))
          continue;
        const auto *place = body.findPlace(*instruction.destination);
        if (!place)
          return {};
        if ((constructor || (function && function->receiverMutability ==
                                             ReceiverMutability::Mutable)) &&
            place->root == MirPlaceRootKind::This) {
          const auto path = ownFields(*place);
          if (!path || path->size() != 1 ||
              !receiverStores
                   .emplace(*path, InstructionSite{&block, &instruction})
                   .second)
            return {};
          if (!constructor)
            result.receiverWrites.insert(*path);
        } else {
          if (place->root != MirPlaceRootKind::Binding || !place->binding)
            return {};
          stores[place->binding].push_back(
              InstructionSite{&block, &instruction});
        }
      }
  const auto sourceProfile =
      [&](const MirInstruction &instruction) -> const FreshStorageProfile * {
    if ((instruction.kind != MirInstructionKind::Call &&
         instruction.kind != MirInstructionKind::Construct) ||
        instruction.destination ||
        (instruction.kind == MirInstructionKind::Call &&
         instruction.constructorTarget) ||
        (instruction.kind == MirInstructionKind::Construct &&
         instruction.functionTarget) ||
        instruction.dispatch != CallDispatch::Static ||
        instruction.lambdaTarget || instruction.nativeCallbackAdapter ||
        instruction.threadTaskAdapter || instruction.callableBoundary ||
        instruction.intrinsic != IntrinsicKind::None)
      return nullptr;
    const auto target = closedCallTarget(program, instruction);
    if (target) {
      const auto *callee = target->kind == MirBodyKind::Function
                               ? program.findFunctionInstance(target->owner)
                               : nullptr;
      if ((callee && callee->owner.has_value()) !=
          instruction.receiver.has_value())
        return nullptr;
      // Once is also the verified consumption marker of an ordinary static
      // consuming member; it does not imply a dynamic callable adapter.
      const auto *owner = callee && callee->owner
                              ? program.findClassInstance(*callee->owner)
                              : nullptr;
      if (instruction.callableInvocation &&
          (target->kind != MirBodyKind::Function || !callee || !owner ||
           !instruction.receiver || instruction.receiver->type != owner->type ||
           callee->receiverMutability != ReceiverMutability::Consuming ||
           *instruction.callableInvocation !=
               CallableInvocationCapability::Once))
        return nullptr;
    }
    const auto found =
        target ? round.summaries.find(*target) : round.summaries.end();
    return found != round.summaries.end() && found->second.complete &&
                   !round.rejected.contains(*target) &&
                   found->second.freshStorage.supported
               ? &found->second.freshStorage
               : nullptr;
  };
  const auto operation = [&](const MirInstruction &instruction) {
    if (instruction.kind != MirInstructionKind::Call || instruction.receiver ||
        instruction.dispatch != CallDispatch::Static ||
        instruction.intrinsic != IntrinsicKind::None ||
        instruction.lambdaTarget || instruction.nativeCallbackAdapter ||
        instruction.threadTaskAdapter || instruction.callableBoundary ||
        instruction.callableInvocation || !instruction.functionTarget)
      return ProcessMemoryRuntimeOperation::None;
    const auto *target =
        program.findFunctionInstance(*instruction.functionTarget);
    return target ? target->processMemoryOperation
                  : ProcessMemoryRuntimeOperation::None;
  };
  const auto allocate = [](ProcessMemoryRuntimeOperation op) {
    return op == ProcessMemoryRuntimeOperation::PosixMalloc ||
           op == ProcessMemoryRuntimeOperation::AlignedAllocate ||
           op == ProcessMemoryRuntimeOperation::PosixAllocate;
  };
  // The constant byte provider has the native provider's storage contract:
  // its allocation is fresh storage and its release retires its one address.
  const auto constantStorage = [](const MirInstruction &instruction,
                                  IntrinsicKind intrinsic) {
    return instruction.kind == MirInstructionKind::Call &&
           instruction.intrinsic == intrinsic && !instruction.receiver &&
           !instruction.destination &&
           instruction.operands.size() ==
               (intrinsic == IntrinsicKind::ConstantAllocate ? 2U : 1U);
  };
  const auto precedes = [&](InstructionSite first, InstructionSite second) {
    if (first.block != second.block)
      return dominance->dominates(first.block->id, second.block->id);
    for (const auto &instruction : first.block->instructions) {
      if (&instruction == second.instruction)
        return false;
      if (&instruction == first.instruction)
        return true;
    }
    return false;
  };
  // Mutating source members publish only their explicit own-field footprint.
  // Resolve checked receiver identities, never raw-pointer address guesses.
  struct ReceiverMutation {
    MirPlaceId root;
    FieldPath path;
    InstructionSite site;
    const FreshStorageProfile *profile;
    std::optional<std::size_t> parameter;
  };
  std::vector<ReceiverMutation> receiverMutations;
  const auto mutationWrites = [](const ReceiverMutation &mutation) {
    std::vector<FieldPath> paths;
    if (!mutation.parameter)
      paths.assign(mutation.profile->receiverWrites.begin(),
                   mutation.profile->receiverWrites.end());
    else
      for (const auto &written : mutation.profile->parameterWrites)
        if (written.parameter == mutation.parameter)
          paths.push_back(written.field);
    return paths;
  };
  const auto receiverPlace = [&](auto &&self, const MirOperand &operand,
                                 unsigned depth) -> const MirPlace * {
    if (depth > 16)
      return nullptr;
    if (operand.value) {
      const auto *producer = definingInstruction(body, operand.value);
      if (!producer || producer->operands.size() != 1 ||
          producer->destination || producer->rawMemoryAccess ||
          (producer->kind != MirInstructionKind::CallInput &&
           producer->kind != MirInstructionKind::Load))
        return nullptr;
      return self(self, producer->operands.front(), depth + 1);
    }
    const auto *place = body.findPlace(operand.place);
    if (place && place->root == MirPlaceRootKind::Loan) {
      // A projected loan view needs a composed path; never discard it.
      if (!place->projections.empty())
        return nullptr;
      const auto *loan = body.findLoan(place->loan);
      place = loan ? body.findPlace(loan->source) : nullptr;
    }
    if (place && referenceInput(*place))
      return place;
    return place && !place->foreignStorage && ownFields(*place) &&
                   (place->root == MirPlaceRootKind::This ||
                    (place->root == MirPlaceRootKind::Binding &&
                     body.findPlace(rootForBinding(body, place->binding)) &&
                     ownedBinding(*body.findPlace(
                         rootForBinding(body, place->binding)))))
               ? place
               : nullptr;
  };
  for (const auto &block : body.blocks)
    if (dominance->isReachable(block.id))
      for (const auto &instruction : block.instructions)
        if (const auto *profile = sourceProfile(instruction)) {
          std::set<std::optional<std::size_t>> inputs;
          if (!profile->receiverWrites.empty())
            inputs.insert(std::nullopt);
          for (const auto &written : profile->parameterWrites)
            inputs.insert(written.parameter);
          for (const auto parameter : inputs) {
            const auto *argument =
                parameter
                    ? (*parameter < instruction.operands.size()
                           ? &instruction.operands[*parameter]
                           : nullptr)
                    : (instruction.receiver ? &*instruction.receiver : nullptr);
            const auto *place =
                argument ? receiverPlace(receiverPlace, *argument, 0) : nullptr;
            if (!place || place->root == MirPlaceRootKind::This)
              return {}; // Nested receiver effects remain separate.
            const auto incoming = referenceInput(*place);
            if (incoming &&
                (!parameterAllowsMutation(types[*incoming->parameter]) ||
                 receiverClass ||
                 std::count_if(types.begin(), types.end(),
                               [](const SemanticType &type) {
                                 return type.kind == SemanticType::Reference;
                               }) != 1))
              return {}; // Distinct formal roots do not establish non-aliasing.
            ReceiverMutation mutation{rootForBinding(body, place->binding),
                                      incoming ? incoming->field
                                               : *ownFields(*place),
                                      {&block, &instruction},
                                      profile,
                                      parameter};
            if (incoming)
              for (const auto &written : mutationWrites(mutation)) {
                auto path = incoming->field;
                path.insert(path.end(), written.begin(), written.end());
                result.parameterWrites.insert(
                    {incoming->parameter, std::move(path)});
              }
            receiverMutations.push_back(std::move(mutation));
          }
        }
  // The capture owner already verifies the complete SSA use chain into the
  // sealed status role. Here only locate that role's exact private int32 slot.
  std::set<MirInstructionId> privateStatusCalls, privateStatusAddresses;
  const auto statusAddress = [&](auto &&self, const MirOperand &operand,
                                 InstructionSite use, unsigned depth)
      -> std::optional<std::pair<MirInstructionId, HirBindingId>> {
    if (depth > 16 || !operand.value ||
        operand.type.kind != SemanticType::RawPointer ||
        operand.type.pointerAccess != AccessMode::Mutable ||
        operand.type.arguments.size() != 1 ||
        operand.type.arguments.front().kind != SemanticType::Int32)
      return std::nullopt;
    const auto site = definitionSite(body, operand.value);
    if (!site.instruction || !precedes(site, use))
      return std::nullopt;
    const auto &producer = *site.instruction;
    if (producer.info.type != operand.type || producer.destination ||
        producer.operands.size() != 1 || producer.rawMemoryAccess ||
        producer.unsafeOperation != UnsafeOperationKind::None)
      return std::nullopt;
    if (producer.kind == MirInstructionKind::CallInput &&
        producer.info.type == producer.operands.front().type)
      return self(self, producer.operands.front(), site, depth + 1);
    if (producer.kind != MirInstructionKind::Compute ||
        producer.operation != MirOperation::AddressOf)
      return std::nullopt;
    const auto *place = body.findPlace(producer.operands.front().place);
    if (!place || !ownedBinding(*place) ||
        place->type.kind != SemanticType::Int32 ||
        std::find(bindings.begin(), bindings.end(), place->binding) !=
            bindings.end() ||
        !round.localCaptures || !round.localCaptures->valid)
      return std::nullopt;
    return std::pair{producer.id, place->binding};
  };
  for (const auto &block : body.blocks)
    if (dominance->isReachable(block.id))
      for (const auto &instruction : block.instructions)
        if (!instruction.tombstone &&
            operation(instruction) ==
                ProcessMemoryRuntimeOperation::PosixAllocate &&
            instruction.operands.size() == 3) {
          const auto origin =
              statusAddress(statusAddress, instruction.operands[2],
                            InstructionSite{&block, &instruction}, 0);
          if (origin && !round.localCaptures->mayBeCapturedBefore(
                            origin->second, instruction.id)) {
            privateStatusCalls.insert(instruction.id);
            privateStatusAddresses.insert(origin->first);
          }
        }
  const auto pointerPaths =
      [&](const SemanticType &type) -> std::optional<std::vector<FieldPath>> {
    if (!passiveType(passiveType, type, 0))
      return std::nullopt;
    std::vector<FieldPath> paths;
    const auto collect = [&](auto &&self, const SemanticType &current,
                             FieldPath path) -> bool {
      if (path.size() > 8 || paths.size() > 32)
        return false;
      if (current.kind == SemanticType::RawPointer ||
          current.kind == SemanticType::NullPtr) {
        paths.push_back(std::move(path));
        return paths.size() <= 32;
      }
      if (const auto *sum = program.findPayloadEnum(current)) {
        for (const auto &variant : sum->variants)
          for (std::size_t i = 0; i < variant.payloadTypes.size(); ++i) {
            auto next = path;
            next.push_back(variant.payloadSymbols[i]);
            if (!self(self, variant.payloadTypes[i], std::move(next)))
              return false;
          }
      } else if (const auto *record = passiveRecord(current)) {
        for (const auto &field : record->declaredFields) {
          auto next = path;
          next.push_back(field.symbol);
          if (!self(self, field.type, std::move(next)))
            return false;
        }
      }
      return true;
    };
    if (!collect(collect, type, {}))
      return std::nullopt;
    return paths;
  };
  const auto pointerField = [&](const SemanticType &type,
                                const FieldPath &path) {
    const auto paths = pointerPaths(type);
    if (paths)
      return std::find(paths->begin(), paths->end(), path) != paths->end();
    if (path.empty())
      return false;
    const auto *record = recordFor(type);
    if (!record || record->cOpaqueHandle || record->unionLayout ||
        record->polymorphic || record->abstract || !record->bases.empty() ||
        !record->structuralBases.empty() ||
        record->traits.containsBorrowedState ||
        record->compilerCapability != CompilerCapabilityTypeKind::None)
      return false;
    for (const auto &field : record->declaredFields)
      if (field.symbol == path.front()) {
        const auto nested = pointerPaths(field.type);
        const FieldPath rest(path.begin() + 1, path.end());
        return nested &&
               std::find(nested->begin(), nested->end(), rest) != nested->end();
      }
    return false;
  };
  const auto receiverPointerField = [&](const FieldPath &path) {
    if (!receiverClass || path.empty())
      return false;
    for (const auto &field : receiverClass->declaredFields)
      if (field.symbol == path.front())
        return pointerField(field.type,
                            FieldPath(path.begin() + 1, path.end()));
    return false;
  };
  const auto origins = [&](auto &&self, const MirOperand &operand,
                           FieldPath path, InstructionSite use,
                           unsigned depth) -> std::optional<Origins> {
    if (depth > 32)
      return std::nullopt;
    if (operand.value && operand.type.kind == SemanticType::Reference &&
        operand.type.arguments.size() == 1) {
      const auto site = definitionSite(body, operand.value);
      const auto *producer = site.instruction;
      if (!producer || !precedes(site, use) ||
          producer->kind != MirInstructionKind::CallInput ||
          producer->info.type != operand.type || producer->destination ||
          producer->receiver || producer->rawMemoryAccess ||
          producer->operands.size() != 1 ||
          (producer->callInputKind != HirCallInputKind::ReadBorrow &&
           producer->callInputKind != HirCallInputKind::MutableBorrow) ||
          (producer->operands.front().type != operand.type.arguments.front() &&
           producer->operands.front().type != operand.type) ||
          (producer->operands.front().kind != MirOperandKind::BorrowRead &&
           producer->operands.front().kind != MirOperandKind::BorrowWrite &&
           producer->operands.front().kind != MirOperandKind::Loan))
        return std::nullopt;
      return self(self, producer->operands.front(), std::move(path), site,
                  depth + 1);
    }
    if (!operand.value && operand.type.kind == SemanticType::Reference &&
        operand.type.arguments.size() == 1 &&
        (operand.kind == MirOperandKind::BorrowRead ||
         operand.kind == MirOperandKind::BorrowWrite ||
         operand.kind == MirOperandKind::Loan)) {
      const auto *place = body.findPlace(operand.place);
      if (!place || place->type != operand.type.arguments.front())
        return std::nullopt;
      // Borrow staging carries the formal reference type while the existing
      // source place remains typed as its referent. Query that exact place.
      auto referent = operand;
      referent.type = place->type;
      return self(self, referent, std::move(path), use, depth + 1);
    }
    if (!pointerField(operand.type, path))
      return std::nullopt;
    if (path.empty() && operand.literal &&
        std::holds_alternative<std::nullptr_t>(*operand.literal))
      return Origins{};
    if (operand.value) {
      const auto site = definitionSite(body, operand.value);
      if (!site.instruction || !precedes(site, use))
        return std::nullopt;
      const auto &producer = *site.instruction;
      if (producer.info.type != operand.type)
        return std::nullopt;
      // Payload symbols are validated against the exact concrete enum. An
      // inactive alternative contributes no address, not an unknown address;
      // verified extraction still owns tag/lifetime checking.
      if (producer.operation == MirOperation::PayloadConstruct &&
          producer.enumVariant) {
        const auto *sum = program.findPayloadEnum(producer.info.type);
        if (!sum || path.empty())
          return std::nullopt;
        for (const auto &variant : sum->variants)
          if (variant.variantIndex == *producer.enumVariant) {
            if (producer.operands.size() != variant.payloadTypes.size())
              return std::nullopt;
            for (std::size_t i = 0; i < variant.payloadSymbols.size(); ++i)
              if (variant.payloadSymbols[i] == path.front()) {
                if (producer.operands[i].type != variant.payloadTypes[i])
                  return std::nullopt;
                path.erase(path.begin());
                return self(self, producer.operands[i], std::move(path), site,
                            depth + 1);
              }
            return Origins{};
          }
        return std::nullopt;
      }
      if (isMirStructuralPayloadExtraction(program, producer) &&
          producer.enumVariant && producer.payloadIndex) {
        const auto *sum =
            program.findPayloadEnum(mirInstructionEnumType(producer));
        if (!sum || producer.operands.front().type != sum->type)
          return std::nullopt;
        for (const auto &variant : sum->variants)
          if (variant.variantIndex == *producer.enumVariant &&
              *producer.payloadIndex < variant.payloadTypes.size()) {
            if (producer.info.type !=
                variant.payloadTypes[*producer.payloadIndex])
              return std::nullopt;
            path.insert(path.begin(),
                        variant.payloadSymbols[*producer.payloadIndex]);
            return self(self, producer.operands.front(), std::move(path), site,
                        depth + 1);
          }
        return std::nullopt;
      }

      if (path.empty() && producer.kind == MirInstructionKind::Compute &&
          producer.operation == MirOperation::Literal && producer.literal &&
          std::holds_alternative<std::nullptr_t>(*producer.literal))
        return Origins{};
      if (path.empty() &&
          ((producer.kind == MirInstructionKind::Compute &&
            producer.operation == MirOperation::Convert) ||
           (producer.kind == MirInstructionKind::CallInput &&
            producer.callInputKind == HirCallInputKind::Value &&
            !producer.destination && !producer.receiver)) &&
          producer.operands.size() == 1 &&
          producer.operands.front().type.kind == SemanticType::NullPtr &&
          producer.info.type.kind == SemanticType::RawPointer)
        return self(self, producer.operands.front(), {}, site, depth + 1);
      if (path.empty() &&
          (constantStorage(producer, IntrinsicKind::ConstantAllocate) ||
           (allocate(operation(producer)) &&
            (operation(producer) !=
                 ProcessMemoryRuntimeOperation::PosixAllocate ||
             privateStatusCalls.contains(producer.id)))))
        return Origins{{.input = std::nullopt, .calls = {producer.id}}};
      if (const auto *profile = sourceProfile(producer)) {
        const auto output = profile->pointerResults.find(path);
        if (output == profile->pointerResults.end())
          return std::nullopt;
        Origins mapped;
        for (const auto &origin : output->second) {
          if (origin.input) {
            const MirOperand *argument =
                origin.input->parameter
                    ? (*origin.input->parameter < producer.operands.size()
                           ? &producer.operands[*origin.input->parameter]
                           : nullptr)
                    : (producer.receiver ? &*producer.receiver : nullptr);
            if (!argument)
              return std::nullopt;
            const auto input =
                self(self, *argument, origin.input->field, site, depth + 1);
            if (!input)
              return std::nullopt;
            mapped.insert(input->begin(), input->end());
          } else {
            if (origin.calls.empty() || origin.calls.size() >= 32)
              return std::nullopt;
            auto rebased = origin;
            rebased.calls.insert(rebased.calls.begin(), producer.id);
            mapped.insert(std::move(rebased));
          }
          if (mapped.size() > 32)
            return std::nullopt;
        }
        return mapped;
      }
      if ((!producer.destination || temporaryCopy(producer)) &&
          producer.operands.size() == 1 &&
          producer.info.type == producer.operands.front().type &&
          (producer.kind == MirInstructionKind::Load ||
           producer.kind == MirInstructionKind::CallInput ||
           producer.kind == MirInstructionKind::Move ||
           (producer.kind == MirInstructionKind::Compute &&
            producer.operation == MirOperation::Identity)))
        return self(self, producer.operands.front(), std::move(path), site,
                    depth + 1);
      return std::nullopt;
    }
    const auto *place = body.findPlace(operand.place);
    if (place && place->root == MirPlaceRootKind::This) {
      const auto projection = ownFields(*place);
      if (!projection)
        return std::nullopt;
      path.insert(path.begin(), projection->begin(), projection->end());
      if (!receiverPointerField(path))
        return std::nullopt;
      if (!path.empty())
        if (const auto store = receiverStores.find(FieldPath{path.front()});
            store != receiverStores.end()) {
          if (precedes(store->second, use)) {
            if (store->second.instruction->operands.size() != 1)
              return std::nullopt;
            return self(self, store->second.instruction->operands.front(),
                        FieldPath(path.begin() + 1, path.end()), store->second,
                        depth + 1);
          }
          if (store->second.instruction != use.instruction &&
              !precedes(use, store->second))
            return std::nullopt;
        }
      return Origins{
          {.input = InputField{std::nullopt, std::move(path)}, .calls = {}}};
    }
    const auto formal = place ? referenceInput(*place) : std::nullopt;
    if (!place || place->root != MirPlaceRootKind::Binding ||
        (!formal && place->traits.containsBorrowedState))
      return std::nullopt;
    const auto projection =
        formal ? std::optional<FieldPath>{formal->field} : ownFields(*place);
    if (!projection)
      return std::nullopt;
    path.insert(path.begin(), projection->begin(), projection->end());
    const auto rootId = rootForBinding(body, place->binding);
    const auto *root = body.findPlace(rootId);
    if (!root || (!formal && !ownedBinding(*root)) ||
        !pointerField(formal ? types[*formal->parameter].arguments.front()
                             : root->type,
                      path))
      return std::nullopt;
    const ReceiverMutation *latest = nullptr;
    std::vector<std::pair<const ReceiverMutation *, FieldPath>> alternatives;
    FieldPath latestPath;
    for (const auto &mutation : receiverMutations) {
      if (mutation.root != rootId || mutation.path.size() > path.size() ||
          !std::equal(mutation.path.begin(), mutation.path.end(), path.begin()))
        continue;
      const FieldPath relative(path.begin() + mutation.path.size(), path.end());
      const auto writes = mutationWrites(mutation);
      const bool affected = std::any_of(
          writes.begin(), writes.end(), [&](const FieldPath &written) {
            return written.size() <= relative.size() &&
                   std::equal(written.begin(), written.end(), relative.begin());
          });
      if (!affected || mutation.site.instruction == use.instruction ||
          precedes(use, mutation.site))
        continue;
      if (formal) {
        alternatives.emplace_back(&mutation, relative);
        continue; // Entry/new union, never choose a conditional store.
      }
      if (!precedes(mutation.site, use))
        return std::nullopt; // A conditional publication cannot replace entry.
      if (!latest || precedes(latest->site, mutation.site)) {
        latest = &mutation;
        latestPath = relative;
      } else if (!precedes(mutation.site, latest->site))
        return std::nullopt;
    }
    if (latest)
      alternatives.emplace_back(latest, latestPath);
    Origins published;
    for (const auto &[event, eventPath] : alternatives) {
      const Origins *output = nullptr;
      if (event->parameter) {
        const auto found = event->profile->parameterPointerResults.find(
            InputField{event->parameter, eventPath});
        if (found != event->profile->parameterPointerResults.end())
          output = &found->second;
      } else {
        const auto found =
            event->profile->receiverPointerResults.find(eventPath);
        if (found != event->profile->receiverPointerResults.end())
          output = &found->second;
      }
      if (!output)
        return std::nullopt;
      Origins mapped;
      for (const auto &origin : *output) {
        if (origin.input) {
          const auto &call = *event->site.instruction;
          const MirOperand *argument =
              origin.input->parameter
                  ? (*origin.input->parameter < call.operands.size()
                         ? &call.operands[*origin.input->parameter]
                         : nullptr)
                  : (call.receiver ? &*call.receiver : nullptr);
          if (!argument)
            return std::nullopt;
          const auto prior = self(self, *argument, origin.input->field,
                                  event->site, depth + 1);
          if (!prior)
            return std::nullopt;
          mapped.insert(prior->begin(), prior->end());
        } else {
          if (origin.calls.empty() || origin.calls.size() >= 32)
            return std::nullopt;
          auto rebased = origin;
          rebased.calls.insert(rebased.calls.begin(),
                               event->site.instruction->id);
          mapped.insert(std::move(rebased));
        }
        if (mapped.size() > 32)
          return std::nullopt;
      }
      // A later local whole-value assignment is not described by this call.
      if (const auto found = stores.find(root->binding); found != stores.end())
        for (const auto store : found->second)
          if (!precedes(store, event->site))
            return std::nullopt;
      published.insert(mapped.begin(), mapped.end());
      if (published.size() > 32)
        return std::nullopt;
    }
    if (latest)
      return published;
    if (formal) {
      published.insert(
          {.input = InputField{formal->parameter, path}, .calls = {}});
      return published.size() <= 32
                 ? std::optional<Origins>{std::move(published)}
                 : std::nullopt;
    }
    Origins joined;
    bool known = false;
    // A pointer parameter may still carry its entry value on a path. Keep
    // that obligation even when a later store replaces it on another path.
    for (std::size_t index = 0; index < bindings.size(); ++index)
      if (bindings[index] == root->binding && types[index] == root->type) {
        joined.insert({.input = InputField{index, path}, .calls = {}});
        known = true;
      }
    if (const auto found = stores.find(root->binding); found != stores.end()) {
      const bool pointerJoin =
          root->type.kind == SemanticType::RawPointer && path.empty();
      if (!pointerJoin &&
          (found->second.size() != 1 || !precedes(found->second.front(), use)))
        return std::nullopt;
      // This is an overapproximation over every explicit store, not a
      // selected-path effect summary. Unknown/old origins poison the union.
      // Verified initialization plus the closed effect profile rules out an
      // unlisted write; no address equality or disjointness is inferred.
      for (const auto store : found->second) {
        if (store.instruction->operands.size() != 1)
          return std::nullopt;
        const auto values = self(self, store.instruction->operands.front(),
                                 path, store, depth + 1);
        if (!values)
          return std::nullopt;
        joined.insert(values->begin(), values->end());
        if (joined.size() > 32)
          return std::nullopt;
        known = true;
      }
    }
    return known ? std::optional<Origins>(std::move(joined)) : std::nullopt;
  };
  Origins released;
  // The body is acyclic here. One origin may be released on mutually
  // exclusive paths, such as the constant and native provider branches, but a
  // release site that can reach another would retire the origin twice.
  std::map<FreshPointerOrigin, std::vector<MirBlockId>> releaseBlocks;
  const auto reaches = [&](MirBlockId from, MirBlockId to) {
    std::vector<MirBlockId> pending{from};
    std::set<MirBlockId> visited;
    while (!pending.empty()) {
      const MirBlockId current = pending.back();
      pending.pop_back();
      if (current == to)
        return true;
      const auto *block = body.findBlock(current);
      if (!block || !visited.insert(current).second)
        continue;
      const auto &terminator = block->terminator;
      switch (terminator.kind) {
      case MirTerminatorKind::Switch:
        for (const auto &target : terminator.switchTargets)
          pending.push_back(target.target);
        [[fallthrough]];
      case MirTerminatorKind::Goto:
      case MirTerminatorKind::ContinueFailure:
      case MirTerminatorKind::Suspend:
      case MirTerminatorKind::ResumeDispatch:
      case MirTerminatorKind::SuspendReturn:
        pending.push_back(terminator.target);
        break;
      case MirTerminatorKind::Branch:
      case MirTerminatorKind::Invoke:
        pending.push_back(terminator.target);
        pending.push_back(terminator.elseTarget);
        break;
      default:
        break;
      }
    }
    return false;
  };
  const auto releaseOnce = [&](const FreshPointerOrigin &origin,
                               MirBlockId block) {
    auto &blocks = releaseBlocks[origin];
    for (const MirBlockId prior : blocks)
      if (prior == block || reaches(prior, block) || reaches(block, prior))
        return false;
    blocks.push_back(block);
    released.insert(origin);
    return true;
  };
  bool observedReturn = false;
  for (const auto &block : body.blocks) {
    if (!dominance->isReachable(block.id))
      continue;
    if (!block.parameters.empty())
      return {};
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone || inertLifecycleMarker(instruction))
        continue;
      const InstructionSite site{&block, &instruction};
      const auto effect = effects(program, body, instruction);
      if (independentLayoutQuery(instruction, effect))
        continue;
      if (initializesReturnedReferenceCarrier(program, body, instruction))
        continue;
      const auto terminal =
          intrinsicTerminalFailureOutcome(instruction.intrinsic);
      if (terminal && instruction.intrinsic != IntrinsicKind::Panic &&
          instruction.kind == MirInstructionKind::Call &&
          instruction.info.type == SemanticType::Void &&
          instruction.operands.empty() && !instruction.result &&
          !instruction.destination && !instruction.receiver &&
          !instruction.functionTarget && !instruction.constructorTarget &&
          !instruction.lambdaTarget && !instruction.bodyTarget &&
          !instruction.nativeCallbackAdapter &&
          !instruction.threadTaskAdapter && !instruction.callableBoundary &&
          !instruction.callableInvocation && !instruction.rawMemoryAccess &&
          instruction.unsafeOperation == UnsafeOperationKind::None &&
          instruction.definedFailure.localOrigins.size() == 1 &&
          instruction.definedFailure.localOrigins.front().outcomes.size() ==
              1 &&
          instruction.definedFailure.localOrigins.front().outcomes.front() ==
              *terminal &&
          !effect.readsPlace && !effect.writesPlace &&
          !effect.readsUnknownMemory && !effect.writesUnknownMemory &&
          !effect.invokesRuntime && !effect.invokesUserCode &&
          !effect.allocates && !effect.maySynchronize)
        continue;
      if (instruction.kind == MirInstructionKind::Call ||
          instruction.kind == MirInstructionKind::Construct) {
        const auto op = operation(instruction);
        if (op == ProcessMemoryRuntimeOperation::PosixAllocate &&
            !privateStatusCalls.contains(instruction.id))
          return {};
        std::set<InputField> obligations;
        if (op == ProcessMemoryRuntimeOperation::PosixRelease ||
            op == ProcessMemoryRuntimeOperation::AlignedRelease ||
            constantStorage(instruction, IntrinsicKind::ConstantRelease))
          obligations.insert(InputField{0, {}});
        else if (allocate(op) ||
                 constantStorage(instruction,
                                 IntrinsicKind::ConstantAllocate) ||
                 op == ProcessMemoryRuntimeOperation::NativeSizeMax ||
                 // The sealed effect contract inspects address bits only;
                 // it neither reads pointed storage nor publishes captures.
                 op == ProcessMemoryRuntimeOperation::AddressIsAligned ||
                 op == ProcessMemoryRuntimeOperation::PosixPointerSize ||
                 op == ProcessMemoryRuntimeOperation::PosixOutOfMemoryStatus ||
                 op == ProcessMemoryRuntimeOperation::
                           PosixInvalidArgumentStatus) {
        } else if (const auto *profile = sourceProfile(instruction))
          obligations = profile->releasedParameters;
        else
          return {};
        for (const auto &input : obligations) {
          const MirOperand *argument =
              input.parameter
                  ? (*input.parameter < instruction.operands.size()
                         ? &instruction.operands[*input.parameter]
                         : nullptr)
                  : (instruction.receiver ? &*instruction.receiver : nullptr);
          if (!argument)
            return {};
          const auto values = origins(origins, *argument, input.field, site, 0);
          if (!values)
            return {};
          for (const auto &value : *values) {
            if (!releaseOnce(value, block.id))
              return {};
            if (value.input)
              result.releasedParameters.insert(*value.input);
          }
        }
        continue;
      }
      if (privateStatusAddresses.contains(instruction.id))
        continue;
      const bool passiveTransfer =
          isMirStructuralValueTransfer(program, instruction) ||
          isMirStructuralPayloadExtraction(program, instruction);
      bool privateTransfer = false;
      if (passiveTransfer && instruction.operands.size() == 1 &&
          instruction.operands.front().place) {
        const auto *source = body.findPlace(instruction.operands.front().place);
        const bool consumedReceiverField =
            source && function && receiverClass &&
            function->receiverMutability == ReceiverMutability::Consuming &&
            source->root == MirPlaceRootKind::This && !source->foreignStorage &&
            !source->traits.containsBorrowedState &&
            passiveType(passiveType, receiverClass->type, 0) &&
            ownFields(*source) && !ownFields(*source)->empty();
        // A generated move retires only this consumed shell's exact field.
        // Caller input invalidation and returned pointer obligations remain.
        privateTransfer =
            source && (ownedBinding(*source) || consumedReceiverField);
      }
      if (isMirStructuralPayloadExtraction(program, instruction) &&
          !privateTransfer)
        return {};
      if (instruction.rawMemoryAccess ||
          instruction.unsafeOperation != UnsafeOperationKind::None ||
          effect.writesUnknownMemory || effect.readsUnknownMemory ||
          effect.invokesUserCode || effect.invokesRuntime ||
          effect.maySynchronize ||
          instruction.operation == MirOperation::AddressOf)
        return {};
      if (instruction.destination) {
        const auto *place = body.findPlace(*instruction.destination);
        if (!place || place->traits.containsBorrowedState)
          return {};
        const bool receiverField =
            (constructor || (function && function->receiverMutability ==
                                             ReceiverMutability::Mutable)) &&
            place->root == MirPlaceRootKind::This && ownFields(*place) &&
            ownFields(*place)->size() == 1 &&
            passiveType(passiveType, place->type, 0);
        const bool local =
            ownedBinding(*place) && passiveType(passiveType, place->type, 0);
        const bool temporary =
            passiveTemporary(*place) &&
            (temporaryCopy(instruction) || scalarTemporaryStore(instruction) ||
             isMirStructuralValueDrop(program, instruction));
        if (!receiverField && !local && !temporary)
          return {};
      } else if (effect.writesPlace && !privateTransfer)
        return {};
      if (instruction.kind == MirInstructionKind::Drop &&
          !isMirStructuralValueDrop(program, instruction))
        return {};
    }
    const bool returning =
        block.terminator.kind == MirTerminatorKind::Return ||
        (constructor && block.terminator.kind == MirTerminatorKind::Exit);
    if (!returning)
      continue;
    if (!constructor)
      for (const auto &written : result.receiverWrites) {
        const auto store = receiverStores.find(written);
        if (store == receiverStores.end() ||
            !precedes(store->second, InstructionSite{&block, nullptr}) ||
            store->second.instruction->operands.size() != 1)
          return {};
        const auto &value = store->second.instruction->operands.front();
        const auto fieldPaths = pointerPaths(value.type);
        if (!fieldPaths)
          return {};
        for (const auto &path : *fieldPaths) {
          const auto values = origins(origins, value, path, store->second, 0);
          if (!values)
            return {};
          auto full = written;
          full.insert(full.end(), path.begin(), path.end());
          const auto [slot, inserted] =
              result.receiverPointerResults.emplace(std::move(full), *values);
          if (!inserted && slot->second != *values)
            return {};
        }
      }
    for (const auto &written : result.parameterWrites) {
      const auto parameter = *written.parameter;
      const auto root = rootForBinding(body, bindings[parameter]);
      const auto view = std::find_if(
          body.places.begin(), body.places.end(), [&](const MirPlace &place) {
            const auto input = referenceInput(place);
            return input && input->parameter == written.parameter &&
                   input->field.empty();
          });
      if (!root || view == body.places.end())
        return {};
      const auto *fieldType = &types[parameter].arguments.front();
      for (auto field : written.field)
        fieldType = ordinaryFieldType(&program, fieldType, field);
      if (!fieldType)
        return {};
      const auto paths = pointerPaths(*fieldType);
      if (!paths)
        return {};
      for (const auto &suffix : *paths) {
        auto path = written.field;
        path.insert(path.end(), suffix.begin(), suffix.end());
        MirOperand operand;
        operand.kind = MirOperandKind::Copy;
        operand.place = view->id;
        operand.type = view->type;
        const auto values =
            origins(origins, operand, path, {&block, nullptr}, 0);
        if (!values)
          return {};
        auto &joined = result.parameterPointerResults[{parameter, path}];
        joined.insert(values->begin(), values->end());
        if (joined.size() > 32)
          return {};
      }
    }
    const auto outputType = constructor ? constructed->type : body.returnType;
    const auto outputPaths = pointerPaths(outputType);
    if (!outputPaths && outputType.kind != SemanticType::Void &&
        outputType.kind != SemanticType::Reference)
      return {};
    // Reference outputs retain their existing loan/escape contracts. They do
    // not acquire an allocation token from this noninterference profile.
    const auto paths = outputPaths.value_or(std::vector<FieldPath>{});
    std::map<FieldPath, Origins> fields;
    for (const auto &path : paths) {
      std::optional<Origins> values;
      if (constructor) {
        const auto store = receiverStores.find(FieldPath{path.front()});
        if (store != receiverStores.end() &&
            precedes(store->second, InstructionSite{&block, nullptr}) &&
            store->second.instruction->operands.size() == 1)
          values = origins(origins, store->second.instruction->operands.front(),
                           FieldPath(path.begin() + 1, path.end()),
                           store->second, 0);
      } else if (block.terminator.value)
        values = origins(origins, *block.terminator.value, path,
                         InstructionSite{&block, nullptr}, 0);
      if (values)
        fields.emplace(path, std::move(*values));
    }
    if (!observedReturn)
      result.pointerResults = std::move(fields);
    else
      for (auto it = result.pointerResults.begin();
           it != result.pointerResults.end();) {
        const auto incoming = fields.find(it->first);
        if (incoming == fields.end())
          it = result.pointerResults.erase(it);
        else {
          it->second.insert(incoming->second.begin(), incoming->second.end());
          if (it->second.size() > 32)
            it = result.pointerResults.erase(it);
          else
            ++it;
        }
      }
    observedReturn = true;
  }
  for (auto it = result.pointerResults.begin();
       it != result.pointerResults.end();)
    if (std::any_of(
            it->second.begin(), it->second.end(),
            [&](const auto &origin) { return released.contains(origin); }))
      it = result.pointerResults.erase(it);
    else
      ++it;
  for (const auto &[path, values] : result.receiverPointerResults) {
    (void)path;
    if (std::any_of(values.begin(), values.end(), [&](const auto &origin) {
          return released.contains(origin);
        }))
      return {};
  }
  for (const auto &[input, values] : result.parameterPointerResults) {
    (void)input;
    if (std::any_of(values.begin(), values.end(), [&](const auto &origin) {
          return released.contains(origin);
        }))
      return {};
  }
  result.supported = true;
  return result;
}

struct ScalarStoreProfile {
  bool supported = false;
  bool processMemoryEffects = false;
  std::optional<unsigned> width;
  bool floating = false;
};

[[nodiscard]] std::optional<InputAddress>
exportedInputAddress(const MirProgram &program, MirBodyAddress address,
                     const MirBody &body, const ScalarAddressKey &pointer) {
  if (pointer.observation ||
      (pointer.kind != AddressOriginKind::EntryPointer &&
       pointer.kind != AddressOriginKind::EntryPointerField))
    return std::nullopt;
  const auto *origin = body.findPlace(pointer.place);
  if (pointer.kind == AddressOriginKind::EntryPointerField &&
      implicitReceiverType(&program, address) &&
      (!pointer.place || (origin && origin->root == MirPlaceRootKind::This &&
                          origin->projections.empty())))
    return InputAddress{std::nullopt, pointer.field, pointer.elementOffset,
                        pointer.index, pointer.subobject};
  if (!origin || origin->root != MirPlaceRootKind::Binding ||
      !origin->projections.empty())
    return std::nullopt;
  const auto bindings = parameterBindings(program, address);
  const auto types = parameterTypes(program, address);
  for (std::size_t index = 0; index < bindings.size() && index < types.size();
       ++index)
    if (bindings[index] == origin->binding && types[index] == origin->type)
      return InputAddress{index, pointer.field, pointer.elementOffset,
                          pointer.index, pointer.subobject};
  return std::nullopt;
}

// Field origins use canonical aggregate roots, which may be checked-reference
// dereferences rather than the raw binding place used by address relays.
[[nodiscard]] std::optional<InputField> relocationInputField(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, const FieldOrigin &field) {
  FieldOrigin exported = field;
  if (field.root) {
    const auto owner = ownedRootPath(body, aliases, field.root);
    if (!owner)
      return std::nullopt;
    exported.root = owner->root;
    exported.path = owner->path;
    exported.path.insert(exported.path.end(), field.path.begin(),
                         field.path.end());
  }
  if (implicitReceiverType(&program, address) &&
      exported.root == aliases.canonicalPlace(thisRoot(body)))
    return InputField{std::nullopt, exported.path};
  const auto bindings = parameterBindings(program, address);
  const auto types = parameterTypes(program, address);
  for (std::size_t index = 0; index < bindings.size() && index < types.size();
       ++index)
    if (types[index].kind == SemanticType::Reference)
      if (const auto root = rootForBinding(body, bindings[index]);
          root && exported.root == aliases.canonicalPlace(root))
        return InputField{index, exported.path};
  return std::nullopt;
}

// An input scalar identity is stronger than matching interval endpoints. This
// restricted relay follows immutable staging back to one formal/owned field.
[[nodiscard]] std::optional<InputField> relocationScalarInput(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases, MirOperand operand) {
  if (operand.type != SemanticType::UInt64)
    return std::nullopt;
  if (const auto parameter =
          readonlyIntegerParameter(&program, address, body, operand))
    return InputField{parameter, {}};
  std::set<MirValueId> seen;
  while (operand.kind == MirOperandKind::Value &&
         seen.insert(operand.value).second) {
    const auto *definition = definingInstruction(body, operand.value);
    if (!definition || definition->operands.size() != 1 ||
        definition->destination || definition->receiver ||
        definition->rawMemoryAccess || !definition->lifecycle.empty() ||
        definition->intrinsic != IntrinsicKind::None ||
        (definition->kind != MirInstructionKind::Load &&
         definition->kind != MirInstructionKind::CallInput &&
         !(definition->kind == MirInstructionKind::Compute &&
           definition->operation == MirOperation::Identity)))
      return std::nullopt;
    operand = definition->operands.front();
  }
  if (operand.kind != MirOperandKind::Copy)
    return std::nullopt;
  const auto field =
      fieldOriginForPlace(&program, address, body, aliases, operand.place);
  if (!field)
    return std::nullopt;
  return relocationInputField(program, address, body, aliases, *field);
}

// Deliberately small successful-transfer summary. One acyclic typed bitwise
// relocation, with no allocation/user mutation, is forwarded independently of
// ordinary effect closure. Endpoint publication is validated separately; raw
// relocation itself never turns capacity into initialized coverage.
[[nodiscard]] std::optional<RelocatedPrefixSummary> summarizeRelocatedPrefix(
    const MirProgram &program, MirBodyAddress address, const MirBody &body,
    const MirPlaceAliasEscapeAnalysis &aliases,
    const std::vector<AbstractState> &incoming, const SafetyControlFlow &flow,
    ClosedCallRound &round) {
  if (address.kind != MirBodyKind::Function || body.blocks.size() > 96)
    return std::nullopt;
  const auto &dominance = flow.dominance;
  if (!dominance || !flow.loops.loops.empty() ||
      flow.loops.hasIrreducibleControlFlow)
    return std::nullopt;
  const auto precedes = [&](InstructionSite left, InstructionSite right) {
    if (left.block != right.block)
      return dominance->dominates(left.block->id, right.block->id);
    for (const auto &instruction : left.block->instructions) {
      if (&instruction == right.instruction)
        return false;
      if (&instruction == left.instruction)
        return true;
    }
    return false;
  };
  std::optional<RelocatedPrefixSummary> result;
  InstructionSite transfer;
  std::vector<InstructionSite> stores;
  std::vector<MirBlockId> exits;
  const auto exportField =
      [&](const FieldOrigin &field) -> std::optional<InputField> {
    return relocationInputField(program, address, body, aliases, field);
  };
  for (const auto &block : body.blocks) {
    if (!block.id || block.id > incoming.size() ||
        !incoming[block.id - 1].reachable)
      continue;
    if (block.terminator.kind == MirTerminatorKind::Return)
      exits.push_back(block.id);
    for (const auto &instruction : block.instructions) {
      const auto effect = effects(program, body, instruction);
      std::optional<RelocatedPrefixSummary> selected;
      const InstructionSite site{&block, &instruction};
      if (instruction.intrinsic == IntrinsicKind::ObjectRelocateRange &&
          mir_detail::objectRelocate(program, instruction)) {
        const auto &element =
            instruction.parameterTypes.front().arguments.front();
        const auto domain = constantIntegerDomain(element);
        // Non-byte integer payloads cannot be used as backing bytes. Scalar
        // only initially; user-defined moves and aggregate field claims fail
        // closed.
        if (!domain || domain->width <= 8 ||
            mirTypeRelocationKind(program, element) != RelocationKind::Bitwise)
          return std::nullopt;
        auto before = stateBeforeInstruction(body, aliases, incoming, site,
                                             &round, address);
        if (!before)
          return std::nullopt;
        const auto destination =
            scalarAddressForOperand(body, *before, instruction.operands[0]);
        const auto source =
            scalarAddressForOperand(body, *before, instruction.operands[1]);
        const auto count = relocationScalarInput(
            program, address, body, aliases, instruction.operands[2]);
        if (!destination || !source || !count)
          return std::nullopt;
        const auto to = exportedInputAddress(program, address, body,
                                             addressKey(*destination));
        const auto from =
            exportedInputAddress(program, address, body, addressKey(*source));
        if (!to || !from)
          return std::nullopt;
        selected =
            RelocatedPrefixSummary{*from, *to, *count, std::nullopt, *domain};
      } else if (const auto target = closedCallTarget(program, instruction)) {
        const auto found = round.summaries.find(*target);

        if (found != round.summaries.end() && found->second.complete &&
            found->second.relocatedPrefix) {
          auto before = stateBeforeInstruction(body, aliases, incoming, site,
                                               &round, address);
          if (!before)
            return std::nullopt;
          const auto &prior = *found->second.relocatedPrefix;
          const auto mapAddress =
              [&](const InputAddress &input) -> std::optional<InputAddress> {
            const auto value = inputAddressForCall(
                program, address, body, aliases, *before, instruction, input);
            return value ? exportedInputAddress(program, address, body,
                                                addressKey(*value))
                         : std::nullopt;
          };
          const auto mapField =
              [&](const InputField &input) -> std::optional<InputField> {
            if (input.parameter && input.field.empty()) {
              if (*input.parameter >= instruction.operands.size())
                return std::nullopt;
              return relocationScalarInput(
                  program, address, body, aliases,
                  instruction.operands[*input.parameter]);
            }
            const auto *operand =
                input.parameter
                    ? (*input.parameter < instruction.operands.size()
                           ? &instruction.operands[*input.parameter]
                           : nullptr)
                    : (instruction.receiver ? &*instruction.receiver : nullptr);
            if (!operand)
              return std::nullopt;
            const auto root =
                objectOriginForOperand(body, aliases, *before, *operand);
            const auto field = normalizedFieldOrigin(
                program, address, body, aliases, root, input.field);
            return field ? exportField(*field) : std::nullopt;
          };
          const auto from = mapAddress(prior.source),
                     to = mapAddress(prior.destination);
          const auto count = mapField(prior.count);
          const auto endpoint = prior.destinationEnd
                                    ? mapField(*prior.destinationEnd)
                                    : std::nullopt;
          if (!from || !to || !count || (prior.destinationEnd && !endpoint))
            return std::nullopt;
          selected = RelocatedPrefixSummary{*from, *to, *count, endpoint,
                                            prior.domain};
        } else if (found != round.summaries.end() && found->second.complete &&
                   !found->second.hasOpaqueEffects &&
                   !found->second.mayWriteGlobals &&
                   found->second.scalarStoresOnly &&
                   !found->second.scalarStoreWidth &&
                   !found->second.floatingScalarStores) {
          continue;
        } else if (!inertLifecycleMarker(instruction) &&
                   (effect.writesPlace || effect.writesUnknownMemory ||
                    effect.invokesUserCode || effect.invokesRuntime ||
                    effect.movesValue || effect.dropsValue || effect.allocates))
          return std::nullopt;
      }
      if (selected) {
        if (result || selected->source == selected->destination ||
            selected->source.index || selected->destination.index ||
            selected->source.elementOffset ||
            selected->destination.elementOffset ||
            !selected->source.subobject.empty() ||
            !selected->destination.subobject.empty())
          return std::nullopt;
        result = std::move(selected);
        transfer = site;
        continue;
      }
      if (inertLifecycleMarker(instruction) ||
          nonMutatingLoanBoundary(body, instruction) ||
          inertRawAddressOperation(instruction))
        continue;
      if (instruction.kind == MirInstructionKind::Assign &&
          instruction.destination && instruction.operands.size() == 1 &&
          instruction.lifecycle.empty() && !instruction.rawMemoryAccess &&
          instruction.unsafeOperation == UnsafeOperationKind::None &&
          (instruction.operation == MirOperation::Assign ||
           instruction.operation == MirOperation::None) &&
          body.findPlace(*instruction.destination)->type ==
              SemanticType::UInt64) {
        stores.push_back(site);
        continue;
      }
      if (instruction.rawMemoryAccess ||
          instruction.unsafeOperation != UnsafeOperationKind::None ||
          effect.writesUnknownMemory || effect.maySynchronize ||
          effect.invokesUserCode || effect.invokesRuntime || effect.allocates ||
          effect.movesValue || effect.dropsValue || effect.writesPlace)
        return std::nullopt;
    }
  }
  if (!result || exits.empty())
    return std::nullopt;
  for (const auto exit : exits) {
    if (dominance->dominates(transfer.block->id, exit))
      continue;
    // Zero-count forwarding may return without touching either address. Only
    // the exact readonly count formal may justify this alternate exit.
    if (!result->count.parameter || !result->count.field.empty())
      return std::nullopt;
    const auto bindings = parameterBindings(program, address);
    if (*result->count.parameter >= bindings.size())
      return std::nullopt;
    const auto countRoot =
        rootForBinding(body, bindings[*result->count.parameter]);
    const auto count = integerForPlace(body, incoming[exit - 1], countRoot);
    if (!count || !singleton(*count) || count->lower.negative ||
        count->lower.magnitude)
      return std::nullopt;
  }
  if (result->destinationEnd)
    return stores.empty() ? result : std::nullopt;
  if (stores.empty())
    return result;
  // A count passed by value is a range length, not an initialized endpoint.
  if (result->count.field.empty() || result->source.field.empty() ||
      result->destination.field.empty() ||
      result->source.parameter != result->count.parameter || stores.size() != 2)
    return std::nullopt;
  bool retired = false;
  InstructionSite publication, retirement;
  for (const auto site : stores) {
    if (!precedes(transfer, site))
      return std::nullopt;
    for (const auto exit : exits)
      if (!dominance->dominates(site.block->id, exit))
        return std::nullopt;
    const auto field = fieldOriginForPlace(&program, address, body, aliases,
                                           *site.instruction->destination);
    const auto output = field ? exportField(*field) : std::nullopt;
    if (!output) {
      return std::nullopt;
    }
    const auto copied = relocationScalarInput(
        program, address, body, aliases, site.instruction->operands.front());
    if (copied && *copied == result->count &&
        output->parameter == result->destination.parameter &&
        *output != result->count && !result->destinationEnd) {
      result->destinationEnd = output;
      publication = site;
    } else {
      auto before = stateBeforeInstruction(body, aliases, incoming, site,
                                           &round, address);
      const auto value =
          before ? integerForOperand(body, *before,
                                     site.instruction->operands.front())
                 : std::nullopt;
      if (*output != result->count || !value || !singleton(*value) ||
          value->lower.negative || value->lower.magnitude != 0 || retired)
        return std::nullopt;
      retired = true;
      retirement = site;
    }
  }
  return retired && result->destinationEnd && precedes(publication, retirement)
             ? result
             : std::nullopt;
}

[[nodiscard]] ScalarStoreProfile
scalarStoreProfile(const MirProgram &program, MirBodyAddress address,
                   const MirBody &body, const ClosedCallRound &round) {
  // Construction bodies initialize their own vacant receiver; that is not a
  // store to live memory. Their other effects follow the ordinary profile.
  const bool construction = address.kind == MirBodyKind::Constructor ||
                            address.kind == MirBodyKind::FieldInitializers;
  if (address.kind != MirBodyKind::Function && !construction)
    return {};
  ScalarStoreProfile result{.supported = true};
  const auto addWidth = [&](unsigned width) {
    if (width <= 8 || (result.width && *result.width != width))
      return false;
    result.width = width;
    return true;
  };
  const auto closedProfile = [&](MirBodyAddress target) {
    const auto callee = round.summaries.find(target);
    if (round.rejected.contains(target) || callee == round.summaries.end() ||
        !callee->second.complete || !callee->second.scalarStoresOnly ||
        (callee->second.scalarStoreWidth &&
         !addWidth(*callee->second.scalarStoreWidth)))
      return false;
    result.processMemoryEffects |= callee->second.processMemoryEffects;
    result.floating = result.floating || callee->second.floatingScalarStores;
    return true;
  };
  if (address.kind == MirBodyKind::Constructor)
    if (const auto *constructor =
            program.findConstructorInstance(address.owner))
      if (const MirBodyAddress initializers{.kind =
                                                MirBodyKind::FieldInitializers,
                                            .owner = constructor->owner};
          findMirBody(program, initializers) && !closedProfile(initializers))
        return {};

  const auto vacantReceiverField = [&](const MirInstruction &instruction) {
    if (!construction || instruction.kind != MirInstructionKind::Initialize)
      return false;
    const auto *destination = instruction.destination
                                  ? body.findPlace(*instruction.destination)
                                  : nullptr;
    const auto effect = effects(program, body, instruction);
    return destination && destination->root == MirPlaceRootKind::This &&
           !destination->projections.empty() &&
           std::all_of(destination->projections.begin(),
                       destination->projections.end(),
                       [](const MirPlaceProjection &projection) {
                         return projection.kind == MirProjectionKind::Field;
                       }) &&
           std::all_of(
               instruction.lifecycle.begin(), instruction.lifecycle.end(),
               [](const MirLifecycleEvent &event) {
                 return event.kind == MirLifecycleEventKind::Initialize ||
                        event.kind == MirLifecycleEventKind::Reparent;
               }) &&
           !instruction.rawMemoryAccess &&
           instruction.unsafeOperation == UnsafeOperationKind::None &&
           !effect.writesUnknownMemory && !effect.invokesUserCode &&
           !effect.invokesRuntime && !effect.maySynchronize;
  };
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (instruction.tombstone || inertLifecycleMarker(instruction) ||
          nonMutatingLoanBoundary(body, instruction) ||
          ownerWitnessFormation(body, instruction) ||
          inertRawAddressOperation(instruction) ||
          initializesReferenceCarrier(body, instruction) ||
          isMirStructuralFinalAddressConstruction(program, instruction) ||
          vacantReceiverField(instruction))
        continue;
      if (const auto constructor =
              closedObjectConstructTarget(program, instruction)) {
        if (!closedProfile(*constructor))
          return {};
        continue;
      }
      if (scalarResultMove(&program, instruction, body)) {
        const auto *source = body.findPlace(instruction.operands.front().place);
        if (source && source->root == MirPlaceRootKind::Binding &&
            source->projections.empty())
          continue;
      }
      if (isMirStructuralValueTransfer(program, instruction)) {
        const auto &operand = instruction.operands.front();
        const auto *source = body.findPlace(operand.place);
        const auto *destination = instruction.destination
                                      ? body.findPlace(*instruction.destination)
                                      : nullptr;
        const bool localDestination =
            !instruction.destination ||
            (destination &&
             (destination->root == MirPlaceRootKind::Binding ||
              destination->root == MirPlaceRootKind::Temporary) &&
             destination->projections.empty() &&
             !destination->traits.containsBorrowedState);
        if (localDestination &&
            (operand.kind != MirOperandKind::Move ||
             (source && !source->traits.containsBorrowedState &&
              ((source->root == MirPlaceRootKind::Binding &&
                source->projections.empty()) ||
               independentValueParameter(&program, address, *source)))))
          continue;
      }
      if (isMirStructuralValueDrop(program, instruction)) {
        const auto *destination = instruction.destination
                                      ? body.findPlace(*instruction.destination)
                                      : nullptr;
        if (destination && !destination->traits.containsBorrowedState &&
            (((destination->root == MirPlaceRootKind::Binding ||
               destination->root == MirPlaceRootKind::Temporary) &&
              destination->projections.empty()) ||
             independentValueParameter(&program, address, *destination)))
          continue;
      }
      const auto effect = effects(program, body, instruction);
      if (const auto width = processScalarWriteWidth(&program, instruction)) {
        if (*width && !addWidth(*width))
          return {};
        result.processMemoryEffects = true;
        continue;
      }
      if (instruction.kind == MirInstructionKind::Call &&
          instruction.intrinsic == IntrinsicKind::None) {
        const auto target = closedCallTarget(program, instruction);
        const auto callee =
            target ? round.summaries.find(*target) : round.summaries.end();
        if (instruction.rawMemoryAccess || !target ||
            round.rejected.contains(*target) ||
            callee == round.summaries.end() || !callee->second.complete ||
            !callee->second.scalarStoresOnly || effect.maySynchronize ||
            (callee->second.scalarStoreWidth &&
             !addWidth(*callee->second.scalarStoreWidth)))
          return {};
        result.processMemoryEffects |= callee->second.processMemoryEffects;
        result.floating =
            result.floating || callee->second.floatingScalarStores;
        continue;
      }
      if (instruction.rawMemoryAccess ||
          instruction.unsafeOperation != UnsafeOperationKind::None ||
          effect.writesUnknownMemory || effect.maySynchronize ||
          effect.invokesUserCode || effect.allocates ||
          instruction.kind == MirInstructionKind::Construct)
        return {};
      const auto *destination = instruction.destination
                                    ? body.findPlace(*instruction.destination)
                                    : nullptr;
      const auto domain =
          destination ? constantIntegerDomain(destination->type) : std::nullopt;
      const bool floating = destination && floatingScalar(destination->type);
      const bool independentScalar =
          destination && isMirScalarValueType(&program, destination->type) &&
          (destination->root == MirPlaceRootKind::Binding ||
           destination->root == MirPlaceRootKind::Temporary) &&
          destination->projections.empty() &&
          !destination->traits.containsBorrowedState;
      if (independentScalar &&
          (instruction.kind == MirInstructionKind::Initialize ||
           instruction.kind == MirInstructionKind::Assign))
        continue;
      if (instruction.kind == MirInstructionKind::Assign && domain &&
          instruction.lifecycle.empty() && !effect.invokesRuntime &&
          !effect.movesValue && !effect.dropsValue && addWidth(domain->width))
        continue;
      if (instruction.kind == MirInstructionKind::Assign && floating &&
          instruction.lifecycle.empty() && !effect.invokesRuntime &&
          !effect.movesValue && !effect.dropsValue) {
        result.floating = true;
        continue;
      }
      if (effect.writesPlace || effect.movesValue || effect.dropsValue)
        return {};
    }
  return result;
}

// This describes mutation locations, independently of pointer capture/return
// summaries. A prepared owning receiver has private shell storage even when
// its fields contain addresses; none of those addresses may be followed here.
[[nodiscard]] bool receiverLocalWriteProfile(const MirProgram &program,
                                             MirBodyAddress address,
                                             const MirBody &body) {
  const auto *function = address.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(address.owner)
                             : nullptr;
  if (!function || !function->owner ||
      function->receiverMutability != ReceiverMutability::Consuming)
    return false;
  const auto ownedStorage = [&](MirPlaceId id) {
    const auto *place = body.findPlace(id);
    if (!place || place->foreignStorage || place->capture ||
        place->traits.containsBorrowedState ||
        place->type.kind == SemanticType::Reference ||
        !std::all_of(place->projections.begin(), place->projections.end(),
                     [](const MirPlaceProjection &projection) {
                       return projection.kind == MirProjectionKind::Field;
                     }))
      return false;
    if (place->root == MirPlaceRootKind::This)
      return true;
    return (place->root == MirPlaceRootKind::Binding ||
            place->root == MirPlaceRootKind::Temporary) &&
           (!place->initiallyAvailable ||
            independentValueParameter(&program, address, *place));
  };
  std::size_t budget = 256;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions) {
      if (!budget)
        return false;
      --budget;
      if (instruction.tombstone || inertLifecycleMarker(instruction) ||
          nonMutatingLoanBoundary(body, instruction))
        continue;
      const auto effect = effects(program, body, instruction);
      if (instruction.rawMemoryAccess ||
          instruction.unsafeOperation != UnsafeOperationKind::None ||
          effect.writesUnknownMemory || effect.invokesUserCode ||
          effect.maySynchronize || effect.allocates)
        return false;
      if (!effect.writesPlace && !effect.movesValue && !effect.dropsValue)
        continue;
      const bool passive =
          isMirStructuralValueTransfer(program, instruction) ||
          isMirStructuralValueDrop(program, instruction) ||
          isMirStructuralPayloadExtraction(program, instruction) ||
          scalarResultMove(&program, instruction, body) ||
          ((instruction.kind == MirInstructionKind::Initialize ||
            instruction.kind == MirInstructionKind::Assign) &&
           instruction.operands.size() == 1 && instruction.destination &&
           !effect.invokesRuntime &&
           std::all_of(
               instruction.lifecycle.begin(), instruction.lifecycle.end(),
               [](const MirLifecycleEvent &event) {
                 return event.kind == MirLifecycleEventKind::Initialize ||
                        event.kind == MirLifecycleEventKind::Reparent;
               }));
      if (!passive ||
          (instruction.destination && !ownedStorage(*instruction.destination)))
        return false;
      bool writeLocated = instruction.destination.has_value();
      for (const auto &operand : instruction.operands)
        if (operand.kind == MirOperandKind::Move) {
          if (!ownedStorage(operand.place))
            return false;
          writeLocated = true;
        }
      if (!writeLocated)
        return false;
    }
  return true;
}

[[nodiscard]] ContextualBodyResult
analyzeContextualBody(const MirProgram &program, MirBodyAddress address,
                      const ClosedCallContext &context,
                      std::optional<SafetyBodyInputs> &bodyInputs,
                      ClosedCallRound &round) {
  ContextualBodyResult result;
  const MirBody *body = findMirBody(program, address);
  if (body == nullptr || !context.reached) {
    return result;
  }
  if (!bodyInputs)
    bodyInputs.emplace(program, address, *body);
  auto &inputs = *bodyInputs;
  const auto &aliases = inputs.aliases;
  // Capture facts depend only on the program, so one analysis per body
  // serves every context.
  if (round.captures != nullptr) {
    if (!inputs.captures)
      inputs.captures =
          analyzeMirLocalCaptures(program, address, *round.captures);
    round.localCaptures = &*inputs.captures;
  }
  struct ResetCaptures {
    ClosedCallRound &round;
    ~ResetCaptures() { round.localCaptures = nullptr; }
  } resetCaptures{round};
  AbstractState entry =
      entryStateForContext(program, address, *body, aliases, context);
  std::optional<ObjectFact> initialFields;
  const MirClassInstance *constructorOwner = nullptr;
  if (address.kind == MirBodyKind::Constructor) {
    const MirConstructorInstance *constructor =
        program.findConstructorInstance(address.owner);
    constructorOwner = constructor == nullptr
                           ? nullptr
                           : program.findClassInstance(constructor->owner);
    if (constructorOwner != nullptr) {
      const MirBodyAddress initializerAddress{
          .kind = MirBodyKind::FieldInitializers,
          .owner = constructorOwner->id};
      const auto initializers = round.summaries.find(initializerAddress);
      if (initializers == round.summaries.end() ||
          !initializers->second.complete) {
        round.incompleteBodies.insert(address);
      } else {
        if (initializers->second.mayWriteGlobals) {
          entry.mayWriteGlobals = true;
          killGlobalAliases(*body, entry);
        }
        if (initializers->second.hasOpaqueEffects) {
          if (initializers->second.liveMemoryBarrier ==
              LiveMemoryBarrier::VacantStructuralConstruction)
            preserveLiveScalarFactsForConstruction(&program, address, *body,
                                                   entry);
          else if (processStorageBarrier(
                       initializers->second.liveMemoryBarrier))
            preserveProcessStorageScalars(
                &program, address, *body, entry,
                initializers->second.liveMemoryBarrier);
          else
            killUnknownMemory(*body, entry);
          entry.hasOpaqueEffects = true;
        }
        entry.liveMemoryBarrier = std::max(
            entry.liveMemoryBarrier, initializers->second.liveMemoryBarrier);
        if (initializers->second.constructed.observed) {
          initialFields = initializers->second.constructed.fact;
          const MirPlaceId root = thisRoot(*body);
          if (initialFields) {
            seedObjectFact(*body, aliases, root, *initialFields, entry);
          }
        }
      }
    }
  }
  const std::vector<AbstractState> incoming =
      solveStates(*body, aliases, inputs.flow, &entry, &round, address);
  if (incoming.empty()) {
    return result;
  }
  collectProofs(address, *body, aliases, incoming, result.safety, &round);
  std::sort(result.safety.proofs.begin(), result.safety.proofs.end(),
            proofLess);
  result.safety.proofs.erase(
      std::unique(result.safety.proofs.begin(), result.safety.proofs.end()),
      result.safety.proofs.end());

  std::vector<AbstractState> exits;
  std::vector<std::optional<MirOperand>> exitValues;
  std::vector<std::optional<IntegerFact>> returnFacts;
  std::vector<std::optional<FieldPath>> returnFields;
  std::vector<std::optional<InputAddress>> returnPointers;
  std::vector<std::optional<InputAddress>> returnBorrows;
  std::vector<std::optional<ObjectFact>> returnObjects;
  for (const MirBlock &block : body->blocks) {
    const bool successfulExit =
        block.terminator.kind == MirTerminatorKind::Return ||
        ((address.kind == MirBodyKind::FieldInitializers ||
          address.kind == MirBodyKind::Constructor) &&
         block.terminator.kind == MirTerminatorKind::Exit);
    if (block.id == 0 || block.id > incoming.size() ||
        !incoming[block.id - 1].reachable || !successfulExit) {
      continue;
    }
    BlockTransfer transferred =
        transferBlock(*body, aliases, block, incoming[block.id - 1], nullptr,
                      &round, address);
    if (!transferred.output.reachable) {
      continue;
    }
    if (block.terminator.kind == MirTerminatorKind::Return &&
        block.terminator.value) {
      std::optional<IntegerFact> fact =
          integerForOperand(*body, transferred.output, *block.terminator.value);
      if (!fact && block.terminator.value->kind == MirOperandKind::Loan &&
          body->returnType.kind == SemanticType::Reference &&
          body->returnType.arguments.size() == 1)
        if (const auto pointer = transferred.output.borrowedAddresses.find(
                block.terminator.value->loan);
            pointer != transferred.output.borrowedAddresses.end())
          fact = integerAtAddress(*body, transferred.output, pointer->second,
                                  body->returnType.arguments.front(), &program,
                                  address);
      returnFacts.push_back(std::move(fact));
      std::optional<FieldPath> returnedField;
      const auto field =
          transferred.output.fieldOrigins.find(block.terminator.value->value);
      if (field != transferred.output.fieldOrigins.end()) {
        const auto *root = body->findPlace(field->second.root);
        if (field->second.root == 0 ||
            (root && root->root == MirPlaceRootKind::This &&
             root->projections.empty()))
          returnedField = field->second.path;
      }
      returnFields.push_back(std::move(returnedField));
      std::optional<InputAddress> returnedPointer;
      auto pointer = scalarAddressForOperand(*body, transferred.output,
                                             *block.terminator.value);
      const bool borrowed =
          block.terminator.value->kind == MirOperandKind::Loan;
      if (borrowed)
        if (const auto found = transferred.output.borrowedAddresses.find(
                block.terminator.value->loan);
            found != transferred.output.borrowedAddresses.end())
          pointer = found->second;
      if (pointer)
        returnedPointer =
            exportedInputAddress(program, address, *body, addressKey(*pointer));
      returnPointers.push_back(borrowed ? std::nullopt : returnedPointer);
      returnBorrows.push_back(borrowed ? returnedPointer : std::nullopt);
      if (body->returnType.kind == SemanticType::Class) {
        auto object = objectForOperand(*body, aliases, transferred.output,
                                       *block.terminator.value);
        if (object)
          sanitizeObject(program, body->returnType, *object);
        returnObjects.push_back(std::move(object));
      }
    }
    exitValues.push_back(block.terminator.kind == MirTerminatorKind::Return
                             ? block.terminator.value
                             : std::nullopt);
    exits.push_back(std::move(transferred.output));
  }
  if (exits.empty() || round.incompleteBodies.contains(address)) {
    return result;
  }
  result.summary.complete = true;
  result.summary.freshStorage =
      freshStorageProfile(program, address, *body, inputs.flow, round);

  result.summary.relocatedPrefix = summarizeRelocatedPrefix(
      program, address, *body, aliases, incoming, inputs.flow, round);
  const auto scalarStores = scalarStoreProfile(program, address, *body, round);
  result.summary.scalarStoresOnly = scalarStores.supported;
  result.summary.receiverLocalWritesOnly =
      receiverLocalWriteProfile(program, address, *body);
  result.summary.processMemoryEffects = scalarStores.processMemoryEffects;
  result.summary.scalarStoreWidth = scalarStores.width;
  result.summary.floatingScalarStores = scalarStores.floating;
  result.summary.hasOpaqueEffects =
      std::any_of(exits.begin(), exits.end(), [](const AbstractState &state) {
        return state.hasOpaqueEffects;
      });
  result.summary.mayWriteGlobals =
      std::any_of(exits.begin(), exits.end(), [](const AbstractState &state) {
        return state.mayWriteGlobals;
      });
  for (const auto &state : exits)
    result.summary.liveMemoryBarrier =
        std::max(result.summary.liveMemoryBarrier, state.liveMemoryBarrier);

  if (result.summary.hasOpaqueEffects &&
      result.summary.freshStorage.supported &&
      result.summary.freshStorage.releasedParameters.empty())
    result.summary.liveMemoryBarrier = LiveMemoryBarrier::FreshStorage;

  const auto *function = address.kind == MirBodyKind::Function
                             ? program.findFunctionInstance(address.owner)
                             : nullptr;
  auto initialized = exits.front().constructedScalars;
  for (std::size_t index = 1; index < exits.size(); ++index)
    joinConstructed(initialized, exits[index].constructedScalars, false);
  for (auto &[pointer, value] : initialized) {
    // These local storage identities justify only transfers inside this body.
    // The caller independently captures surviving pre-call live fields.
    value.disjointFields.clear();
    if (const auto input =
            exportedInputAddress(program, address, *body, pointer))
      result.summary.constructedParameters.emplace(*input, value);
  }
  if (address.kind == MirBodyKind::Function) {
    auto pointers = exits.front().fieldAddresses;
    for (std::size_t index = 1; index < exits.size(); ++index)
      joinScalarAddresses(pointers, exits[index].fieldAddresses);
    for (const auto &[field, pointer] : pointers) {
      const auto output = exportedInputAddress(
          program, address, *body,
          ScalarAddressKey{AddressOriginKind::EntryPointerField, field.root,
                           field.path, 0, std::nullopt});
      const auto input =
          exportedInputAddress(program, address, *body, addressKey(pointer));
      if (output && input && result.summary.pointerFieldValues.size() < 64)
        result.summary.pointerFieldValues.emplace(
            InputField{output->parameter, output->field}, *input);
    }
  }
  if (!returnPointers.empty() && returnPointers.size() == exits.size() &&
      returnPointers.front() &&
      std::all_of(returnPointers.begin(), returnPointers.end(),
                  [&](const auto &candidate) {
                    return candidate == returnPointers.front();
                  })) {
    result.summary.returnedPointer = returnPointers.front();
    result.summary.localPointerWritesOnly =
        onlyLocalPointerAssignments(program, address);
  }
  if (!returnBorrows.empty() && returnBorrows.size() == exits.size() &&
      returnBorrows.front() &&
      std::all_of(returnBorrows.begin(), returnBorrows.end(),
                  [&](const auto &candidate) {
                    return candidate == returnBorrows.front();
                  }))
    result.summary.returnedBorrow = returnBorrows.front();
  if (function && function->owner) {
    result.summary.receiverUpdates = exits.front().entryRelativeFields;
    for (std::size_t index = 1; index < exits.size(); ++index)
      joinEntryRelative(result.summary.receiverUpdates,
                        exits[index].entryRelativeFields);
  }
  if (function && function->owner &&
      !receiverAllowsMutation(function->receiverMutability) &&
      !result.summary.hasOpaqueEffects && !returnFields.empty() &&
      returnFields.size() == exits.size()) {
    result.summary.receiverResultField.observed = true;
    const auto &origin = returnFields.front();
    if (origin &&
        std::all_of(returnFields.begin(), returnFields.end(),
                    [&](const auto &candidate) { return candidate == origin; }))
      result.summary.receiverResultField.fact = *origin;
  }

  if (!returnFacts.empty()) {
    result.summary.result.observed = true;
    for (const std::optional<IntegerFact> &fact : returnFacts) {
      if (!fact) {
        result.summary.result.fact.reset();
        break;
      }
      result.summary.result.fact =
          result.summary.result.fact
              ? std::optional<IntegerFact>{joinedInteger(
                    *result.summary.result.fact, *fact, false)}
              : fact;
    }
  }
  if (!returnObjects.empty()) {
    result.summary.constructed.observed = true;
    for (const auto &object : returnObjects) {
      if (!object) {
        result.summary.constructed.fact.reset();
        break;
      }
      if (!result.summary.constructed.fact)
        result.summary.constructed.fact = *object;
      else
        (void)mergeObject(*result.summary.constructed.fact, *object, false);
    }
  }

  const std::vector<HirBindingId> bindings =
      parameterBindings(program, address);
  const std::vector<SemanticType> types = parameterTypes(program, address);
  result.summary.argumentObjects.resize(bindings.size());
  for (std::size_t index = 0; index < bindings.size(); ++index) {
    if (index >= types.size() || types[index].kind != SemanticType::Reference ||
        index >= context.argumentObjects.size() ||
        !context.argumentObjects[index].observed) {
      continue;
    }
    const MirPlaceId root = rootForBinding(*body, bindings[index]);
    if (root != 0 && index < types.size()) {
      result.summary.argumentObjects[index] =
          objectAtExits(program, *body, aliases, exits, root, types[index]);
    }
  }
  if (context.receiver.observed) {
    const MirFunctionInstance *function =
        address.kind == MirBodyKind::Function
            ? program.findFunctionInstance(address.owner)
            : nullptr;
    const MirClassInstance *owner =
        function && function->owner
            ? program.findClassInstance(*function->owner)
            : nullptr;
    const MirPlaceId root = thisRoot(*body);
    if (owner != nullptr) {
      result.summary.receiver =
          objectAtExits(program, *body, aliases, exits, root, owner->type);
    }
  }
  if (address.kind == MirBodyKind::FieldInitializers) {
    const MirClassInstance *owner = program.findClassInstance(address.owner);
    if (owner != nullptr) {
      result.summary.constructed =
          fieldInitializersAtExits(*body, aliases, *owner, exits);
    }
  } else if (address.kind == MirBodyKind::Constructor) {
    const MirPlaceId root = thisRoot(*body);
    if (constructorOwner != nullptr) {
      result.summary.constructed = objectAtExits(program, *body, aliases, exits,
                                                 root, constructorOwner->type);
    }
  }
  exportTagSummary(program, address, *body, aliases, function,
                   address.kind == MirBodyKind::Constructor ? constructorOwner
                                                            : nullptr,
                   exits, exitValues, bindings, types, result.summary);
  return result;
}

[[nodiscard]] std::set<MirBodyAddress, MirBodyAddressLess>
rejectedClosedCallBodies(const MirProgram &program) {
  std::set<MirBodyAddress, MirBodyAddressLess> rejected;
  std::map<MirBodyAddress, std::vector<MirBodyAddress>, MirBodyAddressLess>
      graph;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(program)) {
    if (address.kind != MirBodyKind::Function &&
        address.kind != MirBodyKind::Constructor) {
      continue;
    }
    if (address.kind == MirBodyKind::Function) {
      const MirFunctionInstance *function =
          program.findFunctionInstance(address.owner);
      if (function == nullptr ||
          function->definitionKind != MirDefinitionKind::Source ||
          function->linkage != LanguageLinkage::Gti ||
          function->virtualMethod || function->pureVirtual) {
        rejected.insert(address);
      }
    }
    const MirBody *body = findMirBody(program, address);
    if (body == nullptr) {
      rejected.insert(address);
      continue;
    }
    for (const MirBlock &block : body->blocks) {
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.synchronization.kind !=
                SynchronizationOperationKind::None ||
            instruction.nativeCallbackAdapter ||
            instruction.threadTaskAdapter) {
          rejected.insert(address);
        }
        if (const std::optional<MirBodyAddress> target =
                closedCallTarget(program, instruction)) {
          graph[address].push_back(*target);
        } else if (instruction.constructorTarget) {
          const MirConstructorInstance *target =
              program.findConstructorInstance(*instruction.constructorTarget);
          if (instruction.dispatch == CallDispatch::Static &&
              !instruction.nativeCallbackAdapter &&
              !instruction.threadTaskAdapter && !instruction.lambdaTarget &&
              target != nullptr &&
              target->definitionKind == MirDefinitionKind::Source) {
            graph[address].push_back({.kind = MirBodyKind::Constructor,
                                      .owner = *instruction.constructorTarget});
          }
        }
      }
    }
  }
  for (const MirNativeCallbackAdapter &adapter :
       program.nativeCallbackAdapters()) {
    rejected.insert({.kind = MirBodyKind::Function, .owner = adapter.target});
  }
  for (const MirThreadTaskAdapter &adapter : program.threadTaskAdapters()) {
    if (adapter.functionTarget) {
      rejected.insert(
          {.kind = MirBodyKind::Function, .owner = *adapter.functionTarget});
    }
  }

  std::map<MirBodyAddress, int, MirBodyAddressLess> color;
  std::vector<MirBodyAddress> stack;
  const auto visit = [&](const auto &self, MirBodyAddress address) -> void {
    color[address] = 1;
    stack.push_back(address);
    for (const MirBodyAddress target : graph[address]) {
      if (color[target] == 0) {
        self(self, target);
      } else if (color[target] == 1) {
        const auto first = std::find(stack.begin(), stack.end(), target);
        rejected.insert(first, stack.end());
      }
    }
    stack.pop_back();
    color[address] = 2;
  };
  for (const auto &[address, edges] : graph) {
    (void)edges;
    if (color[address] == 0) {
      visit(visit, address);
    }
  }
  return rejected;
}

// The context of a body entered with inputs the analysis does not see:
// reached, with an observed receiver and arguments that carry no fact.
[[nodiscard]] ClosedCallContext unknownEntryContext() {
  return {.reached = true, .receiver = {.observed = true}};
}

// The exact closed body one instruction enters, if any.
[[nodiscard]] std::optional<MirBodyAddress>
closedEntryTarget(const MirProgram &program,
                  const MirInstruction &instruction) {
  if (instruction.tombstone)
    return std::nullopt;
  if (auto target = closedCallTarget(program, instruction))
    return target;
  return closedObjectConstructTarget(program, instruction);
}

// Gives every closed callee of `body` the unknown-entry context. Calls made
// by a body that the contextual analysis never enters with its true inputs
// cannot contribute derived contexts, so their callees must assume any
// input. Built from the call instructions alone, this yields the same
// contexts for the source and optimized forms of one program.
template <typename Merge>
void enterClosedCalleesUnknown(const MirProgram &program, const MirBody &body,
                               Merge merge) {
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      if (const auto target = closedEntryTarget(program, instruction))
        merge(*target);
}

// Bodies the contextual analysis never enters through a closed call with a
// derived context: lambda bodies (entered through a closure value),
// destructors (entered by drops, scope exits and failure cleanup), and
// bodies it rejects (virtual and pure-virtual methods, native callback and
// thread-task targets, bodies with synchronization operations, recursive
// cycles, non-source and non-GTI-linkage functions).
[[nodiscard]] bool lacksClosedEntryContext(
    MirBodyAddress address,
    const std::set<MirBodyAddress, MirBodyAddressLess> &rejected) {
  return address.kind == MirBodyKind::Lambda ||
         address.kind == MirBodyKind::Destructor || rejected.contains(address);
}

[[nodiscard]] std::map<MirBodyAddress, ClosedCallContext, MirBodyAddressLess>
rootClosedCallContexts(
    const MirProgram &program,
    const std::set<MirBodyAddress, MirBodyAddressLess> &rejected) {
  std::map<MirBodyAddress, ClosedCallContext, MirBodyAddressLess> result;
  const ClosedCallContext unknown = unknownEntryContext();
  const auto enterUnknown = [&](MirBodyAddress target) {
    if (findMirBody(program, target) != nullptr)
      (void)mergeContext(result[target], unknown, false);
  };
  for (const MirBodyAddress address : enumerateMirBodyAddresses(program)) {
    bool root = address.kind == MirBodyKind::Module ||
                address.kind == MirBodyKind::FieldInitializers ||
                address.kind == MirBodyKind::StaticFieldInitializers ||
                address.kind == MirBodyKind::ThreadLocalInitializer ||
                address.kind == MirBodyKind::HostedStartup;
    if (address.kind == MirBodyKind::Function) {
      const MirFunctionInstance *function =
          program.findFunctionInstance(address.owner);
      root =
          function != nullptr && function->entryKind != ProgramEntryKind::None;
    }
    if (root) {
      result[address].reached = true;
    }
    const MirBody *body = findMirBody(program, address);
    if (body == nullptr)
      continue;
    // Draft RFC 0015: an async body is entered by scheduler resumes, and frame
    // lowering rewrites its control flow after every MIR pass.
    if (body->async || lacksClosedEntryContext(address, rejected))
      enterClosedCalleesUnknown(program, *body, enterUnknown);
    // A body named other than as the exact target of a closed call is
    // entered with inputs no closed call context describes: a function
    // item formed into a function pointer or erased callable, a base
    // constructor run in place by InitializeBase, or a construction or call
    // the closed-call vocabulary does not admit.
    for (const MirBlock &block : body->blocks)
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        const std::optional<MirBodyAddress> closed =
            closedEntryTarget(program, instruction);
        const auto enterIfOpen = [&](MirBodyAddress target) {
          if (closed != target)
            enterUnknown(target);
        };
        // Forming a function item value enters nothing; a call through
        // that value names its target itself.
        if (instruction.functionTarget &&
            !(instruction.kind == MirInstructionKind::Compute &&
              instruction.operation == MirOperation::FunctionItem))
          enterIfOpen({.kind = MirBodyKind::Function,
                       .owner = *instruction.functionTarget});
        if (instruction.functionPointerFunctionTarget)
          enterIfOpen({.kind = MirBodyKind::Function,
                       .owner = *instruction.functionPointerFunctionTarget});
        if (instruction.constructorTarget)
          enterIfOpen({.kind = MirBodyKind::Constructor,
                       .owner = *instruction.constructorTarget});
      }
  }
  return result;
}

[[nodiscard]] MirSafetyAnalysis
analyzeBodyLocalSafety(const MirBody &body, MirBodyAddress address,
                       const MirPlaceAliasEscapeAnalysis &aliases,
                       const SafetyControlFlow &flow) {
  MirSafetyAnalysis result;
  const std::vector<AbstractState> incoming = solveStates(body, aliases, flow);
  if (incoming.empty()) {
    return result;
  }
  collectProofs(address, body, aliases, incoming, result);
  std::sort(result.proofs.begin(), result.proofs.end(), proofLess);
  result.proofs.erase(std::unique(result.proofs.begin(), result.proofs.end()),
                      result.proofs.end());
  return result;
}

} // namespace

const MirSafetyProof *
MirSafetyAnalysis::find(MirInstructionId instruction,
                        MirSafetyDischarge discharge) const {
  const auto found = std::find_if(
      proofs.begin(), proofs.end(), [&](const MirSafetyProof &proof) {
        return proof.instruction == instruction && proof.discharge == discharge;
      });
  return found == proofs.end() ? nullptr : &*found;
}

const MirClosedCallBodyAnalysis *
MirClosedCallSafetyAnalysis::find(MirBodyAddress body) const {
  const auto found =
      std::find_if(bodies.begin(), bodies.end(),
                   [&](const auto &analysis) { return analysis.body == body; });
  return found == bodies.end() ? nullptr : &*found;
}

// The longest chain of calls below each body, leaving out calls that close a
// cycle.
static std::map<MirBodyAddress, std::size_t, MirBodyAddressLess>
closedCallHeights(
    const std::vector<MirBodyAddress> &addresses,
    const std::map<MirBodyAddress, std::set<MirBodyAddress, MirBodyAddressLess>,
                   MirBodyAddressLess> &callers) {
  std::map<MirBodyAddress, std::vector<MirBodyAddress>, MirBodyAddressLess>
      callees;
  for (const auto &[callee, rows] : callers)
    for (const auto caller : rows)
      callees[caller].push_back(callee);
  std::map<MirBodyAddress, std::size_t, MirBodyAddressLess> heights;
  std::set<MirBodyAddress, MirBodyAddressLess> entered;
  std::vector<std::pair<MirBodyAddress, std::size_t>> stack;
  for (const auto root : addresses) {
    if (entered.insert(root).second)
      stack.emplace_back(root, 0);
    while (!stack.empty()) {
      const auto address = stack.back().first;
      const auto &below = callees[address];
      if (const auto next = stack.back().second++; next < below.size()) {
        if (entered.insert(below[next]).second)
          stack.emplace_back(below[next], 0);
        continue;
      }
      std::size_t height = 0;
      for (const auto callee : below)
        if (const auto found = heights.find(callee); found != heights.end())
          height = std::max(height, found->second + 1);
      heights.emplace(address, height);
      stack.pop_back();
    }
  }
  return heights;
}

MirClosedCallSafetyAnalysis
analyzeMirClosedCallSafetyChecks(const MirProgram &program) {
  const PhaseTimeScope timeScope("mir-safety-analysis");
  constexpr std::size_t kMaximumBodyAnalyses = 32;
  // Let ordinary storage wrappers finish propagating allocation and
  // relocation summaries before metering large bodies more tightly. Their
  // initial analysis includes the transitive standard-library bodies.
  constexpr std::size_t kUnmeteredInstructions = 32 * 1024;
  constexpr std::size_t kMeteredInstructions = 1024;
  constexpr std::size_t kWidenAfterContextUpdates = 4;
  constexpr std::size_t kMaximumContextUpdates = 8;

  const std::vector<MirBodyAddress> addresses =
      enumerateMirBodyAddresses(program);
  for (const MirBodyAddress address : addresses) {
    const MirBody *body = findMirBody(program, address);
    if (body == nullptr || !verifyMirOptimizationVocabulary(*body).valid()) {
      return {};
    }
  }
  std::set<MirBodyAddress, MirBodyAddressLess> rejected =
      rejectedClosedCallBodies(program);
  std::map<MirBodyAddress, std::size_t, MirBodyAddressLess> contextUpdates;
  std::map<MirBodyAddress, ClosedCallContext, MirBodyAddressLess> contexts =
      rootClosedCallContexts(program, rejected);
  std::map<MirBodyAddress, ClosedCallSummary, MirBodyAddressLess> summaries;
  std::map<MirBodyAddress, MirSafetyAnalysis, MirBodyAddressLess>
      contextualSafety;
  std::map<MirBodyAddress, std::set<MirBodyAddress, MirBodyAddressLess>,
           MirBodyAddressLess>
      dependents;
  for (const auto address : addresses) {
    for (const auto &block : findMirBody(program, address)->blocks)
      for (const auto &instruction : block.instructions)
        if (const auto target = closedCallTarget(program, instruction))
          dependents[*target].insert(address);
        else if (const auto constructor =
                     closedObjectConstructTarget(program, instruction))
          dependents[*constructor].insert(address);
    if (address.kind == MirBodyKind::Constructor) {
      const auto *constructor = program.findConstructorInstance(address.owner);
      if (constructor)
        dependents[{.kind = MirBodyKind::FieldInitializers,
                    .owner = constructor->owner}]
            .insert(address);
    }
  }
  const auto heights = closedCallHeights(addresses, dependents);

  // The waiting bodies, the ones that call nothing else first.
  std::map<std::size_t, std::vector<MirBodyAddress>> work;
  std::set<MirBodyAddress, MirBodyAddressLess> pending, changedContexts;
  std::map<MirBodyAddress, std::size_t, MirBodyAddressLess> analyses;
  const auto enqueue = [&](MirBodyAddress address) {
    const auto context = contexts.find(address);
    if (!rejected.contains(address) && context != contexts.end() &&
        context->second.reached && pending.insert(address).second)
      work[heights.at(address)].push_back(address);
  };
  for (const auto &[address, context] : contexts) {
    (void)context;
    enqueue(address);
  }

  const MirProgramCaptureSummaries captureSummaries =
      deriveMirProgramCaptureSummaries(program);
  const SafetyClasses classes(program);
  const SafetyClassesScope classesScope(classes);
  const unsigned workers =
      addresses.size() < 64
          ? 1u
          : std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
  const auto forEach = [&](std::size_t count, const auto &process) {
    if (workers == 1 || count < 4) {
      for (std::size_t i = 0; i < count; ++i)
        process(i);
      return;
    }
    MirBodyWorkers::run(
        static_cast<unsigned>(std::min<std::size_t>(workers, count)), count,
        nullptr, MirBodyWorkers::Input::Detached,
        [&](std::size_t i, MirCarrierAnalysis *) {
          const SafetyClassesScope scope(classes);
          process(i);
        });
  };

  SafetyBodyInputCache bodyInputs;
  MirClosedCallSafetyAnalysis result;
  struct Step {
    MirBodyAddress address;
    ClosedCallContext context;
    std::optional<SafetyBodyInputs> *inputs = nullptr;
    std::vector<std::pair<MirBodyAddress, ClosedCallContext>> discovered;
    ContextualBodyResult body;
  };
  // A round analyzes waiting bodies against the facts the last one left, so the
  // bodies of a round are independent and their order does not matter. What
  // they found is then published in order. A body waits for the ones below it:
  // otherwise it is analyzed again as each of their summaries arrives.
  std::map<MirBodyAddress, std::size_t, MirBodyAddressLess> instructions;
  for (const auto address : addresses)
    for (const auto &block : findMirBody(program, address)->blocks)
      instructions[address] += block.instructions.size() + 1;
  std::size_t analyzed = 0;
  const auto maximumAnalyses = [&](MirBodyAddress address) {
    return analyzed < kUnmeteredInstructions
               ? kMaximumBodyAnalyses
               : std::clamp<std::size_t>(
                     kMeteredInstructions /
                         std::max<std::size_t>(instructions[address], 1),
                     2, kMaximumBodyAnalyses);
  };
  while (!work.empty()) {
    std::vector<Step> steps;
    const auto waiting = std::move(work.extract(work.begin()).mapped());
    for (const auto address : waiting) {
      pending.erase(address);
      if (rejected.contains(address))
        continue;
      const bool updatedContext = changedContexts.erase(address) != 0;
      // Count coalesced context changes only when the callee consumes them.
      // A growing program must not exhaust a global round budget merely to
      // propagate fixed facts along a longer, otherwise ordinary source chain.
      if (analyses[address] >= maximumAnalyses(address) ||
          (updatedContext &&
           ++contextUpdates[address] > kMaximumContextUpdates)) {
        rejected.insert(address);
        contexts.erase(address);
        summaries.erase(address);
        contextualSafety.erase(address);
        for (const auto caller : dependents[address])
          enqueue(caller);
        // Its callees' contexts came only from the inputs analyzed so far,
        // which need not cover the inputs it is now left to run with.
        if (const MirBody *rejectedBody = findMirBody(program, address))
          enterClosedCalleesUnknown(
              program, *rejectedBody, [&](MirBodyAddress target) {
                if (!rejected.contains(target) &&
                    mergeContext(contexts[target], unknownEntryContext(),
                                 false)) {
                  changedContexts.insert(target);
                  enqueue(target);
                }
              });
        continue;
      }
      result.iterations = std::max(result.iterations, ++analyses[address]);
      analyzed += instructions[address];
      steps.push_back({.address = address, .inputs = &bodyInputs[address]});
    }
    std::erase_if(steps, [&](const Step &step) {
      return rejected.contains(step.address);
    });
    for (Step &step : steps)
      step.context = contexts.at(step.address);

    forEach(steps.size(), [&](std::size_t i) {
      Step &step = steps[i];
      ClosedCallRound round{.program = program,
                            .summaries = summaries,
                            .rejected = rejected,
                            .captures = &captureSummaries};
      step.body = analyzeContextualBody(program, step.address, step.context,
                                        *step.inputs, round);
      step.discovered = std::move(round.discovered);
    });

    for (Step &step : steps) {
      const auto address = step.address;
      auto &body = step.body;
      contextualSafety.insert_or_assign(address, std::move(body.safety));
      const auto previous = summaries.find(address);
      const bool changed =
          body.summary.complete
              ? previous == summaries.end() || previous->second != body.summary
              : previous != summaries.end();
      if (body.summary.complete)
        summaries.insert_or_assign(address, std::move(body.summary));
      else
        summaries.erase(address);
      if (changed)
        for (const auto caller : dependents[address])
          enqueue(caller);

      std::stable_sort(step.discovered.begin(), step.discovered.end(),
                       [](const auto &left, const auto &right) {
                         return MirBodyAddressLess{}(left.first, right.first);
                       });
      for (const auto &[target, context] : step.discovered)
        if (!rejected.contains(target) &&
            mergeContext(contexts[target], context,
                         contextUpdates[target] >= kWidenAfterContextUpdates)) {
          changedContexts.insert(target);
          enqueue(target);
        }
    }
  }
  result.converged = true;

  // What each body proves alone.
  std::vector<MirSafetyAnalysis> local(addresses.size());
  std::vector<std::optional<SafetyBodyInputs> *> inputs(addresses.size());
  for (std::size_t i = 0; i < addresses.size(); ++i)
    if (hasProofSites(*findMirBody(program, addresses[i])))
      inputs[i] = &bodyInputs[addresses[i]];
  forEach(addresses.size(), [&](std::size_t i) {
    if (!inputs[i])
      return;
    const auto &body = *findMirBody(program, addresses[i]);
    auto &input = *inputs[i];
    if (!input)
      input.emplace(program, addresses[i], body);
    local[i] =
        analyzeBodyLocalSafety(body, addresses[i], input->aliases, input->flow);
  });
  result.bodies.reserve(addresses.size());
  for (std::size_t i = 0; i < addresses.size(); ++i) {
    const MirBodyAddress address = addresses[i];
    MirClosedCallBodyAnalysis body;
    body.body = address;
    body.safety = std::move(local[i]);
    if (const auto context = contexts.find(address);
        context != contexts.end()) {
      body.reached = context->second.reached;
    }
    const auto summary = summaries.find(address);
    body.closed = result.converged && !rejected.contains(address) &&
                  summary != summaries.end() && summary->second.complete &&
                  !summary->second.hasOpaqueEffects;
    if (result.converged) {
      if (const auto contextual = contextualSafety.find(address);
          contextual != contextualSafety.end()) {
        body.safety.proofs.insert(body.safety.proofs.end(),
                                  contextual->second.proofs.begin(),
                                  contextual->second.proofs.end());
      }
    }
    if (body.closed) {
      if (summary->second.result.observed && summary->second.result.fact) {
        const IntegerFact &interval = *summary->second.result.fact;
        body.returnInterval =
            MirClosedCallIntegerInterval{.domain = interval.domain,
                                         .lower = interval.lower,
                                         .upper = interval.upper};
      }
    }
    std::sort(body.safety.proofs.begin(), body.safety.proofs.end(), proofLess);
    body.safety.proofs.erase(
        std::unique(body.safety.proofs.begin(), body.safety.proofs.end()),
        body.safety.proofs.end());
    result.bodies.push_back(std::move(body));
  }
  return result;
}

MirSafetyAnalysis analyzeMirSafetyChecks(const MirProgram &program,
                                         MirBodyAddress address) {
  const MirClosedCallSafetyAnalysis analysis =
      analyzeMirClosedCallSafetyChecks(program);
  const MirClosedCallBodyAnalysis *body = analysis.find(address);
  return body == nullptr ? MirSafetyAnalysis{} : body->safety;
}

MirSafetyAnalysis
analyzeMirSafetyChecks(const MirProgram &program, MirBodyAddress address,
                       const MirPlaceAliasEscapeAnalysis &aliases) {
  const MirBody *body = findMirBody(program, address);
  if (body == nullptr || !verifyMirOptimizationVocabulary(*body).valid() ||
      !hasProofSites(*body))
    return {};
  return analyzeBodyLocalSafety(*body, address, aliases,
                                SafetyControlFlow(*body));
}

} // namespace lang
