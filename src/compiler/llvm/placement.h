#pragma once

#include "gti/mir.h"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string_view>

namespace lang::native_llvm {

// Class-containing aggregates carry object identity, not LLVM SSA snapshots.
[[nodiscard]] inline bool addressValue(const SemanticType &type) {
  return type.kind == SemanticType::Class ||
         (type.kind == SemanticType::Array && type.arguments.size() == 1 &&
          addressValue(type.arguments[0]));
}

[[nodiscard]] inline bool addressValue(const MirProgram &program,
                                       const SemanticType &type) {
  return type.kind == SemanticType::Class ||
         (type.kind == SemanticType::Enum && program.findPayloadEnum(type)) ||
         type.kind == SemanticType::Lambda ||
         (type.kind == SemanticType::Array && type.arguments.size() == 1 &&
          addressValue(program, type.arguments[0]));
}

// A unique owner's pointee: a complete object type, or a polymorphic class
// view (possibly an interface or abstract class) whose complete object the
// owner's dispatch descriptor identifies. Either way the owner is one handle.
// A place that always denotes a complete object of its class: a whole
// binding, value or hidden temporary, a field, array or pack element, any
// place of a class nothing in the sealed program derives from, or any place of
// a payload enum. Replacing such an object cannot change the dynamic type of
// an enclosing object.
[[nodiscard]] bool completeObjectPlace(const MirProgram &program,
                                       const MirPlace &place);

[[nodiscard]] bool uniqueOwnerPointee(const MirProgram &program,
                                      const SemanticType &pointee);

// A complete exclusion query: Unknown carries the same static reason as the
// throwing API, and must never be read as an exclusion proof.
struct HierarchyStorageOutcome {
  enum class Kind { Contains, Passive, Excludes, Unknown };
  Kind kind = Kind::Unknown;
  std::string_view reason;

  [[nodiscard]] bool contains() const {
    return kind == Kind::Contains || kind == Kind::Passive;
  }
  [[nodiscard]] bool needsTransfer() const { return kind == Kind::Contains; }
  [[nodiscard]] bool known() const { return kind != Kind::Unknown; }
  bool operator==(const HierarchyStorageOutcome &) const = default;
};

// Does not throw BackendUnsupportedError for unknown storage. Allocation and
// compiler-integrity failures still propagate; they are not negative answers.
[[nodiscard]] HierarchyStorageOutcome
classifyHierarchyStorage(const MirProgram &program, const SemanticType &type);

// Structural presence includes passive bases and vacant slots. Indirections
// transport addresses, not referents. Both queries throw on unknown storage.
// Neither establishes layout, borrowing, fresh placement or admission.
[[nodiscard]] bool containsHierarchyStorage(const MirProgram &program,
                                            const SemanticType &type);

// Does any inline hierarchy need specialized transfer? Passive bases remain
// visible to structural queries. A vacant slot has no live payload to move.
[[nodiscard]] bool needsHierarchyTransfer(const MirProgram &program,
                                          const SemanticType &type);

// While open on a thread, classification computes each type's outcome for
// this exact immutable program once: Contains, Passive, Excludes, or Unknown
// with its original reason. Validation mode recomputes cache hits. A nested
// scope for the same program reuses the open outcomes. Queries about any other
// program, and every query outside a scope, compute the same answers directly.
class HierarchyStorageScope final {
public:
  explicit HierarchyStorageScope(const MirProgram &program);
  ~HierarchyStorageScope();
  HierarchyStorageScope(const HierarchyStorageScope &) = delete;
  HierarchyStorageScope &operator=(const HierarchyStorageScope &) = delete;

  // The number of distinct types whose outcome this scope holds.
  [[nodiscard]] std::size_t cachedTypes() const;

  struct Statistics {
    std::size_t queries = 0;
    std::size_t hits = 0;
    std::size_t rejections = 0;
  };
  [[nodiscard]] Statistics statistics() const;

  struct Outcomes;

private:
  std::unique_ptr<Outcomes> outcomes;
  Outcomes *previous = nullptr;
};

// A candidate is not permission to transfer. The complete pure-MIR plan below
// binds its exact source, generated policy, ownership and fresh publication.
[[nodiscard]] bool
isFreshHierarchyTransferProducer(const MirInstruction &instruction);

// A verified move out of a branch result with a single cleanup handoff
// into an uninitialized whole local. The Move itself only names the slot.
[[nodiscard]] bool publishesHierarchyTemporary(const MirBody &body,
                                               const MirInstruction &stage);

// The one field of a payload alternative moved out of its enum by a
// by-value extraction. It is a transfer candidate like a moved class.
[[nodiscard]] bool isPayloadFieldMove(const MirInstruction &instruction);

// Where a planned hierarchy transfer publishes its fresh object: a whole fresh
// local or constructor field (Initialize), a prepared by-value argument
// (CallInput), the body's ABI return destination, an inline polymorphic slot
// whose construction relocates the moved object itself, or the value's own
// storage as the receiver of one consuming call, as the replacement an
// assignment relocates into its destination, in its slot of a fresh array
// or payload alternative that is itself published, as the task a
// managed-thread spawn relocates into its runtime task box, or as the
// replacement a restoring exchange relocates into the place it vacates.
enum class FreshHierarchyPublication {
  Local,
  Argument,
  Returned,
  Slot,
  Receiver,
  Replacement,
  Element,
  Task,
  ObjectConstruction,
  Exchange
};

struct FreshHierarchyTransfer {
  MirOperand source;
  MirPlaceId destination = 0;
  const MirInstruction *publication = nullptr;
  FreshHierarchyPublication publishes = FreshHierarchyPublication::Local;
  ConstructorKind kind = ConstructorKind::Copy;
  HirClassInstanceId owner = 0;
  MirDropObligationId sourceDrop = 0;
  MirDropObligationId valueDrop = 0;
  // An Element publication's slot in its fresh aggregate.
  std::size_t element = 0;
  // The transferred object's type: the owner's class type, or the payload
  // enum a relocation moves.
  SemanticType type = SemanticType::Unknown;
  // A field moved out of a payload alternative held in the source enum.
  std::optional<std::size_t> sourceVariant;
  std::size_t sourceField = 0;
};

[[nodiscard]] FreshHierarchyTransfer
planFreshHierarchyTransfer(const MirProgram &program, const MirBody &body,
                           const MirInstruction &producer);

// A value whose generated copy is a plain byte copy: passive scalars, raw
// pointers, function items and handles, and arrays and closures of them.
[[nodiscard]] bool generatedCopyIsBitwise(const MirProgram &program,
                                          const SemanticType &type);

// The generated copy of a concrete hierarchy class whose typed field copy is
// implemented: borrow-free ordinary storage with generated copy members and
// no active cleanup, recursively through scalar and record fields.
void preflightGeneratedHierarchyCopy(const MirProgram &program,
                                     const SemanticType &type);

// Fresh values have one physical destination. This plan follows only verified
// value transport; it never elides a MIR Copy/Move or aliases a named local to
// the caller's return storage.
class Placement final {
public:
  struct Target {
    MirPlaceId place = 0;
    MirValueId aggregate = 0;
    std::size_t element = 0;
    std::optional<std::size_t> variant;
    bool returned = false;
    friend bool operator==(const Target &, const Target &) = default;
  };
  explicit Placement(const MirBody &body);
  // Explicit opt-in for typed hierarchy transfer emission. Ordinary Load/Move
  // snapshots retain baseline placement; only exact successful MIR plans add
  // hierarchy final-local destinations. Neither constructor grants admission.
  Placement(const MirProgram &program, const MirBody &body);
  [[nodiscard]] const Target *target(MirValueId value) const;
  [[nodiscard]] bool fresh(MirValueId value) const;

private:
  std::map<MirValueId, const MirInstruction *> producers;
  std::map<MirValueId, Target> targets;
  std::set<MirValueId> hierarchyTransfers;
  void collect(const MirProgram *program, const MirBody &body);
  void bind(MirValueId value, Target target);
};

// A class object produced directly in its own storage: an ordinary
// construction, a by-value GTI call whose callee publishes the object in the
// ABI result destination, or an object an operation relocates out of storage
// it owns into the destination it is given: a taken thread result, or the
// previous object of a restoring exchange. Copies, moves and loaded values
// never qualify.
[[nodiscard]] bool isFreshObjectProducer(const MirProgram &program,
                                         const MirInstruction &producer);

// A fixed array of hierarchy storage aggregated from its elements. Each
// element is a fresh object constructed directly in its slot of the array's
// own final storage; the aggregate itself moves no object bytes.
[[nodiscard]] bool isFreshHierarchyAggregate(const MirProgram &program,
                                             const MirInstruction &producer);

// A targetless object construction can receive an already completed
// enum value. Require its exact producer and cleanup handoff.
[[nodiscard]] bool takesMovedPayload(const MirProgram &program,
                                     const MirBody &body,
                                     const MirInstruction &construction);

// Ordinary construction publishes directly into fresh final storage. This is
// not copy/move permission. Both admission and emission use the same verified
// producer/publication identity for locals and constructor field destinations.
// A fresh by-value call result, or a fresh hierarchy aggregate, publishes the
// same way.
[[nodiscard]] std::optional<MirPlaceId>
freshConstructionDestination(const MirProgram &program, MirBodyAddress address,
                             const MirBody &body, const Placement &placement,
                             const MirInstruction &producer);

// Every final storage a fresh producer may publish into without a transfer:
// a whole fresh local or constructor field, the body's own ABI return
// destination, the producer's own full-expression temporary, which is only
// borrowed through its value-rooted places and dropped there, or the exact
// prepared storage of a by-value argument whose ownership the callee takes,
// or its slot in a fresh hierarchy aggregate that publishes in final storage.
enum class FreshObjectStorage { Local, Returned, Temporary, Argument, Element };
[[nodiscard]] std::optional<FreshObjectStorage>
freshObjectStorage(const MirProgram &program, MirBodyAddress address,
                   const MirBody &body, const Placement &placement,
                   const MirInstruction &producer);

// When a Loan operand supplies only carrier provenance, the child loan's
// source is the exact place to check and address in both admission and
// emission.
[[nodiscard]] const MirPlace *carrierBorrowSource(const MirBody &body,
                                                  const MirOperand &operand,
                                                  const MirLoan &produced);

// A borrow of a carrier, such as an interface or base view of it, depends on
// the carrier's own stored loans: provenance for the external owners the
// carrier borrows, with no representation of its own. Either a non-escaping
// Local loan of a whole carrier binding whose stored dependency is a Stored
// loan that binding carries, or an escaping Return loan whose one Borrow
// relays a supported loan of the same source and stored dependency or returns
// the exact receiver with its entry dependency.
[[nodiscard]] bool carrierLoanDependency(
    const MirBody &body, const MirLoan &loan,
    const std::function<bool(const MirLoan &)> &supported,
    const std::function<bool(const MirTerminator &)> &referenceReturn);

} // namespace lang::native_llvm
