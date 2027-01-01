#pragma once

#include "body.h"
#include "gti/region_relations.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace lang {
struct RegionCheckReport;
}

namespace lang::mir_detail {
class MirInvocationQueries;
}

namespace lang::regions {
// Intern one complete set of ambient places into fresh ordinary solver roots.
// Mixed selector kinds at a common prefix widen there, preserving the effect
// codec's overlap relation. Callers must reserve every returned root and reuse
// this one table for loans and accesses; adding paths requires rebuilding it.
[[nodiscard]] std::optional<std::vector<Place>>
internGlobalPlaces(std::span<const RegionGlobalPlace>, std::uint32_t firstRoot);

// Query a body only with its independently verified solution. These helpers
// retain absence separately from a checked empty set of ambient origins.
struct GlobalLoanOrigins {
  bool known = false;
  // Parallel to GeneratedBody::problem.loans. An empty entry means that
  // this loan has no ambient origin; missing provenance clears known.
  std::vector<std::vector<GlobalOrigin>> loans;
};
[[nodiscard]] GlobalLoanOrigins bodyGlobalLoanOrigins(const GeneratedBody &,
                                                      const Solution &,
                                                      TypeTable &,
                                                      const HirProgram &);

struct GlobalObservedAccess {
  Point at = 0;
  MirInstructionId instruction = 0;
  GlobalOrigin origin;
  AccessKind kind = AccessKind::Read;
  std::optional<LoanIndex> through;
  // Direct ambient storage (including a reference carrier's first load), not
  // an access whose authority comes through an ordinary local alias.
  bool direct = false;
};
struct GlobalAccessOrigins {
  bool known = false;
  std::vector<GlobalObservedAccess> accesses;
};
[[nodiscard]] GlobalAccessOrigins bodyGlobalAccessOrigins(const GeneratedBody &,
                                                          const Solution &,
                                                          TypeTable &,
                                                          const HirProgram &);

// `checkRegions` for the staged program of one constant or macro. The caller
// has recorded the functions whose call stops the evaluation.
[[nodiscard]] RegionCheckReport
checkStaged(const HirProgram &, const MirProgram &, RegionSchemeProvider &);

// Ambient effects from generated accesses and solved reference origins. The
// caller adds actual invocation effects separately. Missing provenance is
// unknown, never a checked empty set.
[[nodiscard]] RegionGlobalEffects bodyGlobalEffects(const GeneratedBody &,
                                                    const Solution &,
                                                    TypeTable &,
                                                    const HirProgram &);
// Adds what another call or body does. What surely changes any global is not
// left to the program, in whatever order the parts come. The lists keep every
// entry; canonicalRegionGlobalEffects puts them in order.
void mergeAccesses(RegionGlobalAccesses &into,
                   const RegionGlobalAccesses &from);
using GlobalEffectsTable = std::map<CalleeKey, RegionGlobalEffects>;
// Diagnostic projection over one live MIR generation. The ordinal sites in
// this table are local to this invocation and must never be persisted.
[[nodiscard]] RegionCheckReport
checkWithCallbackEffects(const HirProgram &, const MirProgram &,
                         RegionSchemeProvider &, bool digests,
                         std::string_view unit, GlobalEffectsTable &effects);

// Add actual known invocation accesses to a fresh generated problem. Direct
// ambient loans and accesses share one complete canonical place set; local
// alias authority is unchanged. A false result leaves the body unchanged.
// The base solution must be independently verified. Symbolic families and
// acquisitions require their separate integration before this can accept them.
[[nodiscard]] bool constrainGlobalBody(
    GeneratedBody &, const Solution &,
    const std::map<MirInstructionId, RegionGlobalEffects> &calls, TypeTable &,
    const HirProgram &);

// What a call can reach that does not name its callee: a virtual method, a
// function pointer or C code. A complete program shows all of them.
class ClosedCalls {
public:
  // `staged` says that the program is one of a constant. A record of a function
  // or constructor whose body it does not have then says that a call of it
  // never returns.
  // `part` says that files of the program are not lowered.
  ClosedCalls(const HirProgram &hir, const MirProgram &program,
              bool staged = false, bool part = false);
  [[nodiscard]] bool stopsAt(const MirFunctionInstance &callee) const;
  [[nodiscard]] bool stopsAt(const MirConstructorInstance &callee) const;
  // False if another compilation can add an override, take the address of a
  // function or give C a callback.
  [[nodiscard]] bool closed() const { return complete; }
  // Every method that a call of `method` through a base can run.
  [[nodiscard]] std::vector<CalleeKey>
  overrides(const MirFunctionInstance &method) const;
  // Every function that a pointer of this type can call in this body.
  [[nodiscard]] std::vector<CalleeKey>
  pointees(const MirBody &body, const SemanticType &pointer) const;
  // Every destructor that destroying a value of a type can run, also where the
  // object is of a class derived from the one that the type names. Nothing if
  // the program doesn't say.
  [[nodiscard]] std::optional<std::vector<CalleeKey>>
  destructors(const MirDropType &type) const;
  // Every function that C code can call.
  [[nodiscard]] const std::vector<CalleeKey> &fromC() const { return native; }

private:
  // What destroying an object of a class runs, without its owners of objects
  // whose class is not known. Those are listed apart.
  struct Cleanup {
    bool known = false;
    std::vector<CalleeKey> runs;
    std::vector<HirClassInstanceId> open;
  };
  static Cleanup cleanupOf(const MirDropType &type);

  const MirProgram &program;
  const bool staged;
  bool complete = false;
  std::map<FunctionId, std::vector<CalleeKey>> byRoot;
  // A class with those derived from it.
  std::map<HirClassInstanceId, std::vector<HirClassInstanceId>> derived;
  mutable std::map<HirClassInstanceId, Cleanup> cleanups;
  std::vector<CalleeKey> native;
  std::vector<std::pair<SemanticType, CalleeKey>> addressed;
  // The owner of what the pointers in a `[[destroys_only(T)]]` body destroy.
  std::map<const MirBody *, SemanticType> destroyers;
};

// Symbolic conditions only; never discharges a family or accepts a body.
// Requires fresh generateBody and solve results for this same MIR body.
// Replays invocation rows from exact MIR and compares the entire supplied map.
// Callee rows and the MIR/generated-body binding remain caller-verified inputs.
// Sites are externally validated persistent identities in this body's owner.
// nullopt is refusal; a known empty row still retains invoked-family flags.
[[nodiscard]] std::optional<RegionGlobalEffects> bodyGlobalCallbackObligations(
    const GeneratedBody &, const Solution &,
    const std::map<MirInstructionId, RegionGlobalEffects> &calls, TypeTable &,
    const HirProgram &, const MirBody &, const MirProgram &,
    const GlobalEffectsTable &,
    const std::map<MirInstructionId, std::string> &stableSites,
    const ClosedCalls * = nullptr);

// What an access is called that code of another part of the program could make.
inline constexpr std::string_view codeChosenElsewhere =
    "a called body's access, in code that another part of the program chooses";

struct GlobalInvocation {
  MirInstructionId instruction = 0;
  RegionGlobalEffects direct{.known = true};
  std::vector<CalleeKey> invokes;
  // A call of a C function that only counts as running callbacks because no
  // `unsafe` around it says that it runs none.
  bool callsBackUnlessVouched = false;
};
// Actual invocation points and their sealed ambient effects. A missing boundary
// is an explicit unknown event; pure formation contributes no invocation.
[[nodiscard]] std::vector<GlobalInvocation>
bodyGlobalInvocations(const MirBody &, const HirProgram &, const MirProgram &,
                      mir_detail::MirInvocationQueries &,
                      const ClosedCalls * = nullptr);
// Resolve actual instruction effects against the current body-effect closure.
// An absent callee remains an explicit unknown event.
[[nodiscard]] std::map<MirInstructionId, RegionGlobalEffects>
bodyGlobalCallEffects(const MirBody &, const HirProgram &, const MirProgram &,
                      const GlobalEffectsTable &,
                      const ClosedCalls * = nullptr);
// Least fixed point of the actual invocation graph, separate from conversions
// used by lifetime inference. No old borrow/storage summary is proof here.
[[nodiscard]] GlobalEffectsTable
programGlobalEffects(const HirProgram &, const MirProgram &,
                     const GlobalEffectsTable &local,
                     const ClosedCalls * = nullptr);
// For each body whose row is unknown, the nearest one that its calls lead to
// whose own effects are. That can be the body itself. Only for messages.
[[nodiscard]] std::map<CalleeKey, CalleeKey>
unknownEffectSources(const HirProgram &, const MirProgram &,
                     const GlobalEffectsTable &local,
                     const ClosedCalls * = nullptr);

// Which C calls let an operation reach a global, if nothing else does. Only
// for messages: it reads the same invocations as the judgment.
class CallbackSearch {
public:
  CallbackSearch(const HirProgram &hir, const MirProgram &program,
                 const GlobalEffectsTable &local, const ClosedCalls &calls);
  ~CallbackSearch();
  CallbackSearch(const CallbackSearch &) = delete;
  CallbackSearch &operator=(const CallbackSearch &) = delete;

  struct Call {
    CalleeKey caller;
    MirInstructionId instruction = 0;
    // Nothing if the program doesn't show what C was given.
    std::optional<CalleeKey> callback;
  };
  // `reads` says that a read of the global conflicts as well. At most `limit`.
  [[nodiscard]] std::vector<Call> find(const CalleeKey &body,
                                       MirInstructionId operation,
                                       std::string_view global, bool reads,
                                       std::size_t limit);

private:
  const std::vector<GlobalInvocation> &invocations(const CalleeKey &body);
  bool touches(const RegionGlobalEffects &effects, std::string_view global,
               bool reads) const;
  bool reaches(const CalleeKey &body, std::string_view global, bool reads);

  const HirProgram &hir;
  const MirProgram &program;
  const GlobalEffectsTable &local;
  const ClosedCalls &calls;
  std::unique_ptr<mir_detail::MirInvocationQueries> queries;
  std::map<CalleeKey, std::vector<GlobalInvocation>> known;
};

// The bodies whose row leaves out an effect of their own or of a body that
// they call. Reads each call once and never repeats, unlike the search above.
[[nodiscard]] std::vector<CalleeKey> unsettledGlobalEffects(
    const HirProgram &, const MirProgram &, const GlobalEffectsTable &local,
    const GlobalEffectsTable &rows, const ClosedCalls * = nullptr);

// MIR contribution for one explicitly selected source unit. This is not a
// linked-program completeness certificate. Inputs must describe verified MIR
// and independently validated persistent owner/target identities.
struct RegionConversionBodyIdentity {
  std::string unit;
  std::string body;
};
using MirRegionConversions =
    std::map<std::pair<std::string, std::string>, RegionConversion>;
using RegionConversionTargetLookup =
    std::function<std::optional<RegionConversionBodyIdentity>(CalleeKey)>;
// ownedBodies covers every represented non-declaration body, including empty
// structural bodies. Declaration/runtime placeholders must not occur in it.
// Imported targets require lookup evidence from a different unit. nullopt is
// refusal; an engaged empty map is a known-empty MIR contribution only.
[[nodiscard]] std::optional<MirRegionConversions> collectMirRegionConversions(
    const HirProgram &, const MirProgram &, std::string_view unit,
    const std::map<CalleeKey, std::string> &ownedBodies,
    const RegionConversionTargetLookup &importedTarget = {});
} // namespace lang::regions
