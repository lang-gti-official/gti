#pragma once

#include "gti/hir.h"
#include "gti/implementation_facts.h"
#include "gti/instance_identities.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lang {

namespace mir_detail {
class KeptInputs;
}

class MirProgram;
enum class MirBodyKind;
class SemanticModel;
class SourceGraph;
class Program;
struct TargetInfo;

// What the callers of a function rely on.
struct ApplicationFunction {
  // What its body establishes.
  std::string facts;
  // Names the instance and the contract that its declaration and body
  // establish. Empty if a caller needs the body itself.
  std::string contract;
  // Why there is no contract.
  std::string refusal;
  bool mayRaiseDefinedFailure = true;
  // The program storage it uses, as ApplicationStorageNames writes it.
  std::set<std::string> storage;
  std::string retention;
  // The functions that hold the lambdas and functions which its types name. An
  // instance has their code in it.
  CodeSources code;
  // The parameters that it calls at most once.
  std::set<std::size_t> once;
  // What the RFC 0021 check found, also part of `facts`: a caller is checked
  // again when it changes.
  RegionRelations relations;

  friend bool operator==(const ApplicationFunction &,
                         const ApplicationFunction &) = default;
};

// What the callers of a constructor, destructor or lambda rely on.
struct ApplicationLifecycle {
  // What its body establishes. Empty if that is not known.
  std::string facts;
  // Names an instance that a caller can use from its declaration alone.
  std::string contract;
  // Why there is no contract.
  std::string refusal;
  std::string retention;
  std::set<std::string> storage;
  CodeSources code;
  RegionRelations relations;
};

inline constexpr std::string_view applicationScope = "application";

// Where the code is written that an instance's types name, as a lambda's or a
// function's own type does: the instance has that code in it. Nothing if some
// of it has no written place.
[[nodiscard]] std::optional<CodeSources>
applicationCode(PackageInstanceKeys &, const HirProgram &,
                const HirFunctionInstance &);
[[nodiscard]] std::optional<CodeSources>
applicationCode(PackageInstanceKeys &, const HirProgram &,
                const HirConstructorInstance &);
[[nodiscard]] std::optional<CodeSources>
applicationCode(PackageInstanceKeys &, const HirClassInstance &);

// The program's entry has no callers, so any contract holds.
[[nodiscard]] std::string applicationContract(PackageInstanceKeys &,
                                              const HirFunctionInstance &);

// Names program storage across builds. Empty if nothing does.
[[nodiscard]] std::string applicationStorage(const SemanticModel &,
                                             const SourceGraph &, SymbolId);
struct MirStorageSummary;
// Writes what a body does with program storage for the next build, which reads
// it back as its own symbols. Callers can hold a loan of one field or constant
// index while a callee accesses its sibling, so this names each part.
class ApplicationStorageNames {
public:
  static constexpr std::string_view anyStorage = "may change any storage";
  // What any body that a pointer can call uses.
  static constexpr std::string_view pointerStorage = "calls through a pointer";
  // And of this, what initializing the thread-local storage after it accesses,
  // if nothing in the thread has.
  static constexpr std::string_view initializes = "initializes ";
  ApplicationStorageNames(const SemanticModel &, const SourceGraph &);
  // Nothing if a part of it has no name.
  [[nodiscard]] std::optional<std::set<std::string>>
  write(const MirStorageSummary *, const PersistentInstanceIdentities *) const;
  [[nodiscard]] std::optional<std::vector<HirStorageAccess>>
  read(const std::set<std::string> &) const;

private:
  struct Names {
    std::map<std::string, SymbolId> symbols;
    std::map<SymbolId, std::string> names;
    void add(std::string name, SymbolId);
  };
  Names roots_, fields_;
};

// A record of a body (mir_detail::bodyRecord) with its static storage named
// for every build, and with those names taken back to this program's symbols.
// Nothing if one of them has no name, or no symbol here.
[[nodiscard]] std::optional<std::string>
applicationRecord(const SemanticModel &, const SourceGraph &,
                  std::string_view record);
class ApplicationStatics {
public:
  [[nodiscard]] std::optional<std::string>
  record(const SemanticModel &, const SourceGraph &, std::string_view named);

private:
  std::optional<std::map<std::string, SymbolId>> symbols_;
};

// Every dynamic view, including one with no concrete implementation.
// A true entry means that the concrete type cannot carry a checked borrow.
// An edited program that omits no application body is a whole one.
struct ApplicationInventory {
  std::map<std::string, ImplementationSet> implementations;
  // What destroying an implementation does to its owner's callers, for each
  // view where that does not stay inside the object.
  std::map<std::string, std::string> cleanups;
  // The views of which omitted code may have taken what the edited program no
  // longer bears out, by persistent class shape.
  struct Changes {
    // Of these, that no implementation can carry a borrow.
    std::set<std::string> holds;
    // Of these, what destroying an implementation does.
    std::set<std::string> destroys;
    // What the edited program took from an implementation that it omits is no
    // longer true either.
    bool omitted = false;
  };
  // Takes over what is worse, so that the same program changes nothing again.
  // Nothing if the edited program does not say what omitted code creates.
  [[nodiscard]] std::optional<Changes>
  worsen(const ApplicationInventory &edited);
  // Adds what an accepted edit found.
  void add(const ApplicationInventory &edited);
};
// Retained selections can contribute to nested inventory facts only after
// the edited dependency graph proves both executable and diagnostic shapes.
enum class InventoryProof { Unverified, MatchedDemandClosure };
// `kept` can be that of a caller which has asked it about the program.
[[nodiscard]] std::optional<ApplicationInventory>
applicationInventory(const SemanticModel &, const HirProgram &,
                     const MirProgram &,
                     InventoryProof = InventoryProof::Unverified,
                     mir_detail::KeptInputs *kept = nullptr);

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

// What a complete build of the edited program would have recorded: the demands
// of the bodies that `edited` lowered again, and those in `graph` of all
// others. `place` says where unedited source is now. Without `edited`, no body
// was lowered. False if some demand is not known.
[[nodiscard]] bool updateApplicationDemands(
    ApplicationDemandGraph &graph, const ApplicationDemandGraph *edited,
    const std::function<std::optional<SourceSpan>(const SourceSpan &)> &place);

// The type arguments and signatures of instances, each different part once. An
// entry is a list of numbers, or a name, and refers only to earlier entries.
class InstanceRequestTable {
public:
  using Index = std::uint32_t;

  // One more than its position; zero stands for none.
  Index add(std::string entry);
  [[nodiscard]] const std::string &at(Index) const;
  [[nodiscard]] std::size_t size() const { return entries.size(); }
  // The entry of `other` and all that it refers to.
  Index adopt(const InstanceRequestTable &other, Index);
  // The lambdas whose types an entry names, by their identities.
  [[nodiscard]] std::set<std::string> closures(Index) const;
  // Without indexes.
  [[nodiscard]] std::string describe(Index) const;

private:
  // Calls `visit` with each number and whether it is an index.
  template <typename Visit>
  static void parts(std::string_view entry, Visit visit);

  std::vector<std::string> entries;
  std::map<std::string, Index> known;
};

// What the last build made of a lambda whose function an edit may change. See
// `WrittenLambda`.
struct CheckedLambda {
  WrittenLambda written;
  // An instance request that returns what the body does, and one for each type
  // that the syntax leaves open: see `openTypes`. The last has the arguments
  // of the generic code around it, if there is any: see `surroundings`.
  InstanceRequestTable::Index result = 0;
  std::vector<InstanceRequestTable::Index> given;
  // An instance request with its captures as type arguments, its result and all
  // of its parameters, how it takes each capture, which parameters have no
  // written type, and how many of the arguments around it are those of its
  // class. A build that does not check the function that it is written in can
  // declare it from these. None if it cannot.
  InstanceRequestTable::Index call = 0;
  std::vector<LambdaCaptureMode> modes;
  std::vector<bool> inferred;
  std::size_t classTypes = 0, classValues = 0;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  bool capturedText = false;
  bool rawAccessFree = false;
  bool requiresCThreadRuntime = false;
  // It is known where the lambda is written, so that a type which it is part
  // of can have an identity.
  bool placed = false;
  // See BodyAsks.
  std::vector<BodyAsk> asks{};
  // The rest is known only to an edit. The body reads the number of a line,
  // or a lambda in it does.
  bool readsLine = false;
  // See `ApplicationUseGraph`.
  bool leavesOut = false;
  // See `LambdaNames`.
  std::uint64_t code = 0;
  std::string identity;
  // Names its record. See `ApplicationLifecycle`.
  std::string contract;
  // Where its code is written, if it is only declared. See `applicationCode`.
  CodeSources sources;
};

// Those that an edited program need not check again, by where the function
// that they are written in is now, in the order that they are written.
struct ApplicationLambdas {
  InstanceRequestTable results;
  std::map<std::pair<std::string, std::size_t>,
           std::vector<std::shared_ptr<const CheckedLambda>>>
      functions;
  // Those that a redone instance names and that no redone function makes.
  std::vector<std::shared_ptr<const CheckedLambda>> declared;
};

// The bodies whose facts each body's check, code and record rely on, by names
// that survive an edit. Taken from the program that checks every function,
// whether or not the executable reaches it.
struct ApplicationUseGraph {
  using BodyName = std::pair<unsigned, std::string>;
  using Index = std::uint32_t;
  struct Row {
    // Without an identity if it has none.
    BodyName name;
    // Where its function, constructor or destructor is declared.
    std::pair<std::string, std::size_t> place;
    // One of several bodies that may come from that declaration.
    bool instance = false;
    // It calls a function through a pointer, which may be any that the program
    // takes the address of.
    bool pointers = false;
    // It destroys something whose destructors are not all known.
    bool destructors = false;
    // Its calls make tasks. The program lists where each of them waits, and a
    // caller's frame has room for that of a task it awaits.
    bool async = false;
    // It names storage or a function in code that never runs, for which there
    // are no uses.
    bool leavesOut = false;
    // The virtual methods that it calls, by where each is first declared. Such
    // a call uses every method that overrides one of them.
    std::set<std::pair<std::string, std::size_t>> dispatches;
    // Those that it is or overrides itself.
    std::set<std::pair<std::string, std::size_t>> overrides;
    // The row that a lambda is written in.
    std::optional<Index> creator;
    // Its place among the lambdas of its creator, its number there and its
    // code. See `LambdaNames`.
    std::size_t order = 0, number = 0;
    std::uint64_t code = 0;
    std::vector<Index> uses;
    // Of those, the functions and lambdas that it takes the address of.
    std::vector<Index> formed;
    // The views whose implementations it may read a borrow from, and those that
    // it may destroy, as indices of `views`.
    std::vector<Index> holds, destroys;
    // Of a lambda that another build can know again.
    std::shared_ptr<const CheckedLambda> checked;
    // How to ask for the instance itself, once the creators of the lambdas that
    // it names are lowered. None of a lambda, which only its creator can make.
    InstanceRequestTable::Index request = 0;
    // The names of the functions that it calls without writing them.
    std::set<std::string> unwritten;
  };
  std::vector<Row> rows;
  InstanceRequestTable requests;
  // The persistent shapes of views, in order.
  std::vector<std::string> views;
  // What destroying each view runs, by its index.
  struct Cleanup {
    // It stays inside the object, so that nothing relies on the rest.
    bool isPrivate = false;
    std::set<Index> destructors;
    // The views that those implementations destroy in turn.
    std::set<Index> views;
  };
  std::map<Index, Cleanup> cleanups;

  // Adds the use of each override to what dispatches to it.
  void linkOverrides();
};
[[nodiscard]] ApplicationUseGraph
applicationUseGraph(const SemanticModel &, const HirProgram &,
                    const MirProgram &, const Program &, const TargetInfo &);

// The instances of the previous build that an edit must redo. Its program does
// not have to lower whatever asked for them.
struct ApplicationInstanceRequests {
  struct Row {
    // Where the instance's declaration is now.
    std::pair<std::string, std::size_t> place;
    InstanceRequestTable::Index request = 0;
  };
  InstanceRequestTable table;
  std::vector<Row> rows;
};

// The omitted lambdas that this program gives other captures than the last
// build's, whose bodies were checked for less.
[[nodiscard]] std::set<HirLambdaId> regivenLambdas(const MirProgram &);

struct ApplicationBodies {
  using Body = std::pair<MirBodyKind, std::size_t>;
  std::optional<ApplicationInventory> inventory;
  std::map<HirFunctionInstanceId, ApplicationFunction> functions;
  std::map<HirConstructorInstanceId, ApplicationLifecycle> constructors;
  std::map<HirDestructorInstanceId, ApplicationLifecycle> destructors;
  std::map<HirLambdaId, ApplicationLifecycle> lambdas;
  // What each program storage says of itself to code that does not define it.
  // Not those whose initializer uses storage that has no name.
  struct Static {
    bool text = false;
    std::set<std::string> initializer;
  };
  std::map<SymbolId, Static> statics;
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

// A body that a build checks and has no use for in the executable.
struct ApplicationCheckedBody {
  std::pair<unsigned, std::string> name;
  std::pair<std::string, std::size_t> source;
  bool mayRaise = false;
  // Of a function, unless its callers must see its body.
  std::optional<ApplicationFunction> function;
  ApplicationLifecycle lifecycle;
};
// Those of a verified program that `executable`, a prefix of it, leaves out.
[[nodiscard]] std::vector<ApplicationCheckedBody>
applicationCheckedBodies(const SemanticModel &, const SourceGraph &,
                         const HirProgram &, const MirProgram &,
                         const PersistentInstanceIdentities &,
                         const HirProgram &executable, InventoryProof);

} // namespace lang
