#pragma once

#include "gti/hir.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lang {

class MirProgram;
enum class MirBodyKind;
class PackageInstanceKeys;
class SemanticModel;
class SourceGraph;
struct PersistentInstanceIdentities;

// What the callers of a function rely on.
struct ApplicationFunction {
  // What its body establishes.
  std::string facts;
  // Names the instance and the contract that its declaration and body
  // establish. Empty if a caller needs the body itself.
  std::string contract;
  bool mayRaiseDefinedFailure = true;
  // Program storage it uses, by name, and whether it changes it.
  std::map<std::string, bool> storage;
  std::string retention;
  // What the RFC 0021 check found, also part of `facts`: a caller is checked
  // again when it changes.
  RegionRelations relations;

  friend bool operator==(const ApplicationFunction &,
                         const ApplicationFunction &) = default;
};

inline constexpr std::string_view applicationScope = "application";

// Whether the type names code, as a lambda's or a function's own type does. An
// instance that it is an argument of has that code in it.
[[nodiscard]] bool namesCode(const SemanticType &);
[[nodiscard]] bool namesCode(const std::vector<SemanticType> &);

// The program's entry has no callers, so any contract holds.
[[nodiscard]] std::string applicationContract(PackageInstanceKeys &,
                                              const HirProgram &,
                                              const HirFunctionInstance &);

// Names program storage across builds. Empty if nothing does.
[[nodiscard]] std::string applicationStorage(const SemanticModel &,
                                             const SourceGraph &, SymbolId);
// The storage that each name which only one symbol has names.
[[nodiscard]] std::map<std::string, SymbolId>
applicationStorage(const SemanticModel &, const SourceGraph &);

// Every dynamic view, including one with no concrete implementation.
// A true entry means that the concrete type cannot carry a checked borrow.
// An edited program that omits no application body is a whole one.
struct ApplicationInventory {
  std::map<std::string, std::map<std::string, bool>> implementations;
  std::set<std::string> pointerTargets;
  [[nodiscard]] bool covers(const ApplicationInventory &edited) const;
};
// Retained selections can contribute to nested inventory facts only after
// the edited dependency graph proves both executable and diagnostic shapes.
enum class InventoryProof { Unverified, MatchedDemandClosure };
[[nodiscard]] std::optional<ApplicationInventory>
applicationInventory(const SemanticModel &, const SourceGraph &,
                     const HirProgram &, const MirProgram &,
                     const PersistentInstanceIdentities &,
                     InventoryProof = InventoryProof::Unverified);

// What indirect calls and adapters reach without naming it. Callers reach
// these through a pointer, a native callback or a thread task.
struct IndirectTargets {
  // Functions by persistent identity: those whose address the program
  // takes, and those that a native callback or thread task adapter runs.
  std::set<std::string> pointerFunctions;
  std::set<std::string> adapterFunctions;
  // A rechecked pointer invocation sees the addresses actually formed.
  // Include application and dependency lambdas, excluding task-only targets.
  std::set<std::string> addressTakenLambdas;
  // Dependency lambdas by persistent identity.
  std::set<std::string> pointerLambdas;
  // The application functions, by source name, whose bodies define the
  // application ones, with what those lambdas can do (recorded only).
  // Their storage facts, unordered and without signatures, suffice because
  // an indirect call may reach every address-taken body whatever its
  // signature (addressTakenTargets). Narrowing that set by signature would
  // make this record unsound: it would then have to say which lambda has
  // which signature.
  std::map<std::string, std::string> lambdaOwners;
  // Their lambdas in this program.
  std::map<std::string, std::vector<HirLambdaId>> ownedLambdas;
  [[nodiscard]] bool covers(const IndirectTargets &edited) const {
    return std::ranges::includes(pointerFunctions, edited.pointerFunctions) &&
           std::ranges::includes(adapterFunctions, edited.adapterFunctions) &&
           std::ranges::includes(pointerLambdas, edited.pointerLambdas) &&
           std::ranges::includes(addressTakenLambdas,
                                 edited.addressTakenLambdas) &&
           std::ranges::all_of(edited.lambdaOwners, [&](const auto &row) {
             return lambdaOwners.contains(row.first);
           });
  }
};
// Nothing if one of them has no name.
[[nodiscard]] std::optional<IndirectTargets>
indirectTargets(const SourceGraph &, const HirProgram &, const MirProgram &,
                const PersistentInstanceIdentities &);

// Facts from the borrow-checked diagnostic program before executable trimming.
struct DiagnosticPointerReceipt {
  using BodyName = std::pair<unsigned, std::string>;
  std::set<std::string> functions, lambdas;
  IndirectTargets indirect;
  std::map<BodyName, std::set<BodyName>> formations, adapterFormations;
  // max(size_t) identifies a whole-file guard instead of an editable function.
  std::map<BodyName, std::pair<std::string, std::size_t>> applicationOwners;
  std::optional<std::set<BodyName>> storageFreeClosure;
  std::set<BodyName> storageFreeBodies, visibleBodies, ambiguousBodies;
};

// Stable names and graph-local indexes for one verified HIR demand trace.
struct ApplicationDemandGraph {
  using Kind = HirDemandTrace::Kind;
  using Phase = HirDemandTrace::Phase;
  // An index addresses roots first, followed by the instance node table.
  using Index = std::uint32_t;

  static constexpr std::size_t maxRows = HirDemandTrace::maxRows;
  // Names and shapes, and each root path once.
  static constexpr std::size_t maxStringBytes = 512 * 1024 * 1024;
  static constexpr std::size_t maxIdentityBytes = 128;
  static constexpr std::size_t maxSourcePathBytes = 4096;

  struct Node {
    Kind kind;
    std::string identity;
    bool unresolvedOwner = false;
    // Concrete class shape, payload enum shape or integral enum
    // representation. The overlay cannot substitute an enum without one.
    std::string shape;
    // Only an edited trace can set this: the unchanged, source-backed body
    // was deliberately bound to this application's verified prior record.
    // Complete producer graphs never persist this transient authorization.
    bool boundUnchangedApplicationBody = false;
    // No edit of a function body can change this body: a dependency's checked
    // record stands for it, or its declaration has none (foreign, provided by
    // the compiler or defaulted). What it demands may be unknown here, so the
    // matcher requires both programs to reach the same ones.
    bool fixedBody = false;
  };
  struct Edge {
    Index from;
    Index to;
    Phase phase;
  };

  // Source ranges describe the producer snapshot. The consumer still has to
  // map the ranges, authenticate the owners and account for all source roots.
  std::vector<HirDemandTrace::Root> roots;
  std::vector<Node> nodes;
  // Executable demands precede diagnostic ones. The matcher compares sets, so
  // a repeated row adds nothing.
  std::vector<Edge> edges;
  // Only a complete graph can be considered for persistence as a producer
  // certificate. A closed partial graph describes rechecked demand only.
  bool complete = false;
};

// Validate bounded structure and closure, independently of source provenance.
[[nodiscard]] bool validApplicationDemandGraph(const ApplicationDemandGraph &);

// Map a closed trace taken from this exact HIR. A graph is evidence of
// demand, not admission to omit bodies or authorization of any borrow proof.
[[nodiscard]] std::optional<ApplicationDemandGraph>
applicationDemandGraph(const SemanticModel &, const HirProgram &,
                       const HirDemandTrace &);

// Substitute the freshly rechecked bodies' demands into the producer.
// The caller must authenticate unchanged source/binding provenance, including
// the complete producer's real roots and their declaration-level demands,
// and supply the exact edited declaration positions. This is not a callback,
// cleanup, storage or retention proof.
[[nodiscard]] bool applicationDemandClosureMatches(
    const ApplicationDemandGraph &producer,
    const ApplicationDemandGraph &observed,
    const std::set<std::pair<std::string, std::size_t>> &edited);

struct ApplicationBodies {
  using Body = std::pair<MirBodyKind, std::size_t>;
  // Producer dependencies and current proofs, respectively.
  std::vector<Body> storageFreePointerClosure;
  std::set<Body> storageFreeBodies;
  std::optional<ApplicationInventory> inventory;
  std::map<HirFunctionInstanceId, ApplicationFunction> functions;
  // The facts of those whose users need not see the body.
  std::map<HirConstructorInstanceId, std::string> constructors;
  std::map<HirDestructorInstanceId, std::string> destructors;
  // The storage each lambda can use; empty if some of it has no name.
  std::map<HirLambdaId, std::string> lambdas;
};

// What a verified program defines, or just `only`.
struct ApplicationBodyIds {
  std::set<HirFunctionInstanceId> functions;
  std::set<HirConstructorInstanceId> constructors;
  std::set<HirDestructorInstanceId> destructors;
};
[[nodiscard]] ApplicationBodies
applicationBodies(const SemanticModel &, const SourceGraph &,
                  const HirProgram &, const MirProgram &,
                  const ApplicationBodyIds *only = nullptr,
                  const PersistentInstanceIdentities *ids = nullptr,
                  InventoryProof = InventoryProof::Unverified);

} // namespace lang
