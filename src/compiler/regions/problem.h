#pragma once

// The plain form of one body's borrow check (RFC 0021, LC-3 to LC-6).
//
// Constraint generation reads MIR and produces a Problem; the solver and the
// independent verifier read only this file. Nothing here names a MIR or
// semantic type, so both can be tested on hand-written graphs.
//
// A point is one step of the body. The points of a block are consecutive and
// its last point transfers control. A fact "at" a point describes the state
// on entry to it, before that point's own effects.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lang::regions {

using Point = std::uint32_t;
using Region = std::uint32_t;
using VariableIndex = std::uint32_t;
using LoanIndex = std::uint32_t;
using FlowIndex = std::uint32_t;

inline constexpr VariableIndex noVariable = ~VariableIndex{0};

struct PointRange {
  Point first = 0;
  // Inclusive.
  Point last = 0;

  friend bool operator==(const PointRange &, const PointRange &) = default;
};

struct Block {
  Point first = 0;
  Point last = 0;
  std::vector<std::uint32_t> successors;
};

// One step from a storage root to a part of it.
struct Projection {
  enum class Kind : std::uint8_t {
    // Field, base or payload element `id`; two different ids are disjoint.
    Part,
    // An element at constant index `id`.
    ConstantElement,
    // An element at a run-time index. Two uses of one nonzero `id` name the
    // same element; any other pair may.
    Element,
    // Through a read-only reference, a `mut` reference, a unique owner, or
    // a pointer the check does not look through.
    SharedReference,
    MutableReference,
    Owner,
    Raw,
  };
  Kind kind = Kind::Part;
  std::uint64_t id = 0;

  friend bool operator==(const Projection &, const Projection &) = default;
};

struct Place {
  // Distinct roots are distinct storage.
  std::uint32_t root = 0;
  std::vector<Projection> projections;

  friend bool operator==(const Place &, const Place &) = default;
};

enum class AccessKind : std::uint8_t {
  // Reads the place and what it owns; also a new read-only borrow.
  Read,
  // Overwrites the place. What it only refers to is untouched.
  Write,
  // A new `mut` borrow, or a move out: needs the place and everything
  // reached through it.
  Exclusive,
  // The storage ends or its value is destroyed.
  End,
  // The body ends, and with it the storage of every `local` loan. The access
  // names no place.
  EndBody,
};

struct Loan {
  Region region = 0;
  Point issued = 0;
  Place place;
  // A two-phase borrow is two loans: a read-only one from its reservation,
  // and an exclusive one from its activation.
  bool exclusive = false;
  // The place's root is storage of this body, not a global or an object the
  // caller owns.
  bool local = false;
};

struct Access {
  Point at = 0;
  Place place;
  AccessKind kind = AccessKind::Read;
  // The access uses the authority of this loan, which cannot conflict with
  // it: the activation of a two-phase borrow.
  std::optional<LoanIndex> through;
};

// `longer: shorter` from this point on: the loans `longer` holds enter
// `shorter`.
struct Flow {
  Point at = 0;
  Region longer = 0;
  Region shorter = 0;
};

// Storage whose type names regions. They are needed where the variable may
// still be used, or where a destructor that observes them is pending.
struct Variable {
  std::vector<Region> regions;
  // The subset the variable's destruction observes (LC-8).
  std::vector<Region> observed;
  std::vector<Point> uses;
  // Points that overwrite the whole variable, and points that move it out.
  // Neither value reaches a later destructor, and after a move there is none
  // to wait for until the variable is overwritten.
  std::vector<Point> definitions;
  std::vector<Point> moves;
  std::vector<Point> drops;
};

struct RegionInfo {
  // The one variable whose type holds the region; none for a region that
  // exists only inside one operation.
  VariableIndex variable = noVariable;
  // A caller's lifetime: always needed, never released.
  bool universal = false;
  // The region sits where a value may be written back through a reference or
  // consumed by a callee (LC-4). Loans added to it later also belong to what
  // it was related to earlier.
  bool writable = false;
};

// Region 0 is `static`.
inline constexpr Region staticRegion = 0;

// A single opaque position opened by an operation. Suppliers protect
// reads of its result. They do not prove outlives relations with the slot.
struct OpenedSlot {
  Point at;
  std::uint32_t position;
  Region opaque;
  Region result;
  std::vector<Region> suppliers;
  // Subset evaluated at this very event. No storage and no incoming
  // liveness, even if control reaches this instruction a second time.
  std::vector<Region> evaluated;
};

struct ProtectionStep {
  Point at;
  Region supplier;
  Region opaque;
  std::size_t beforeFlow;
};

struct Problem {
  std::vector<Block> blocks;
  std::uint32_t entry = 0;
  Point pointCount = 0;
  std::vector<RegionInfo> regions;
  std::vector<Variable> variables;
  std::vector<Flow> flows;
  std::vector<OpenedSlot> openings;
  std::vector<Loan> loans;
  std::vector<Access> accesses;
  // Points after which a loan's place names something else, because a
  // reference on its path was overwritten: (loan, point).
  std::vector<std::pair<LoanIndex, Point>> retired;
  // Relations between caller lifetimes the signature provides, not closed.
  std::vector<std::pair<Region, Region>> known;
};

// The place and access rules of LC-5, in one place because both the solver
// and the verifier apply them.
[[nodiscard]] bool conflicts(const Loan &loan, const Access &access);

struct Conflict {
  LoanIndex loan = 0;
  std::uint32_t access = 0;
  // The flows that carry the loan to a lifetime needed at the access.
  std::vector<FlowIndex> path;
  // That lifetime.
  Region holder = 0;
  std::vector<ProtectionStep> protections;
};

// A caller lifetime must outlive another and nothing says that it does.
struct MissingRelation {
  Region longer = 0;
  Region shorter = 0;
  // The flows that require it.
  std::vector<FlowIndex> path;
  std::vector<ProtectionStep> protections;
};

// While `region` is needed, or by a flow at one of these points, it holds
// `loans` (bits of one batch). The first point may be the flow that added
// them.
struct Holding {
  Region region = 0;
  PointRange range;
  std::uint64_t loans = 0;
};

// At most 64 sources solved together, and everything they reach.
struct Batch {
  // Loan indices, or caller lifetimes when `callers` is set.
  std::vector<std::uint32_t> sources;
  bool callers = false;
  std::vector<Holding> holdings;
};

// A loan held at an access that conflicts with it, although no path leads
// from the borrow to the access with the loan held throughout. `scope` is
// everywhere such paths lead.
struct Dismissal {
  LoanIndex loan = 0;
  std::uint32_t access = 0;
  std::uint32_t scope = 0;
};

struct Solution {
  // Per variable: points on entry to which it may be used later, and to
  // which a destructor is pending. Sorted, disjoint, never crossing a block.
  std::vector<std::vector<PointRange>> used;
  std::vector<std::vector<PointRange>> dropped;
  // Points on entry to which it may still have its value, for a variable
  // that is moved and has a destructor to wait for.
  std::vector<std::vector<PointRange>> present;
  std::vector<Batch> batches;
  std::vector<std::vector<PointRange>> scopes;
  std::vector<Dismissal> dismissals;

  std::vector<Conflict> conflicts;
  std::vector<MissingRelation> missing;

  // Work done, for performance reports.
  std::uint64_t nodeVisits = 0;
  bool invalidOpening = false;
};

[[nodiscard]] Solution solve(const Problem &problem);

// Checks a solution against the problem without the solver's help. Returns
// the first thing that is wrong. Shares only the declarations above.
[[nodiscard]] std::optional<std::string>
verifySolution(const Problem &problem, const Solution &solution);

// Each carrier is one independently addressable, whole value slot. No
// provenance comes from a relation or a loan. Each point has an explicit
// inventory, even when it has no effect. Simultaneous transfers read the
// pre-state. Moves are a copy and an explicit kill of the source.
using Carrier = std::uint32_t;
struct StorageEffect {
  enum class Kind : std::uint8_t {
    Static,      // whole assignment of a proven static value
    Copy,        // whole assignment from another carrier
    Read,        // whole assignment from this opaque slot
    Kill,        // move, end or assignment of an unknown value
    Store,       // obligation on the original value, not evidence
    Close,       // the slot's authority ends
    Unsupported, // unmodelled alias, partial write or effect
  };
  Kind kind = Kind::Unsupported;
  Carrier value = 0;
  // Copy source or opaque region for Read, Store and Close.
  std::uint32_t source = 0;
};

struct StorageInventory {
  std::uint32_t carriers = 0;
  std::vector<std::optional<std::vector<StorageEffect>>> effects;
};

// Separate from solving ordinary lifetime flow. Input requires the validated
// opening and flow problem. Neither proof replaces the loan checks.
[[nodiscard]] bool proveStorage(const Problem &, const StorageInventory &);
[[nodiscard]] bool verifyStorage(const Problem &, const StorageInventory &);

// Separate, non-authoritative check after solve + verifySolution on a valid
// graph. The MIR producer still has to establish completeness of the inputs.
// A missing inventory is different from a proven empty one.
struct BorrowedPlace {
  Point issued;
  Place place;
  std::vector<Region> exposed;
};

struct ReentryInventory {
  std::vector<std::optional<BorrowedPlace>> loans;
  // Extra constraints for equality, including writes and implied bounds.
  // Neither write permission nor an edge for transferring protection.
  std::optional<std::vector<std::pair<Region, Region>>> requirements;
};

[[nodiscard]] bool proveFreshOpenings(const Problem &, const Solution &,
                                      const ReentryInventory &);
[[nodiscard]] bool verifyFreshOpenings(const Problem &, const Solution &,
                                       const ReentryInventory &);

} // namespace lang::regions
