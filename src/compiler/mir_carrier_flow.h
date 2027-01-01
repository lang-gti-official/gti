#pragma once

#include "gti/mir.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace lang {

// A source destructor can observe the dependencies held by its receiver.
[[nodiscard]] bool
mirCleanupObservesContents(const MirProgram *program, const MirBody &body,
                           const MirInstruction &instruction);

// A value's stored borrow of storage that no other loan stands for.
[[nodiscard]] bool mirPlainStoredDependency(const MirLoan *loan,
                                            bool allowLifecycleBound = false);
// A plain stored borrow that only reads what it borrows, whether or not
// exclusive access produced it.
[[nodiscard]] bool mirPlainReadOnlyDependency(const MirLoan *loan,
                                              bool allowLifecycleBound = false);
[[nodiscard]] bool mirPlainSharedDependency(const MirLoan *loan,
                                            bool allowLifecycleBound = false);
// RFC 0003 M6: a shared stored borrow of an owner named directly, such as
// `Plain(x)` with `int& x = owner[0]`, whose parent only reborrows. An
// independent shared loan of the same owner protects all it protects.
[[nodiscard]] bool mirReborrowedOwnerDependency(const MirBody &body,
                                                const MirLoan *loan);

// Unlike a carrier from a single call, a joined text temporary need not
// have a unique stored loan. A read-only argument aliases this exact slot,
// so operandFact reads its current and expired contents at invocation.
[[nodiscard]] inline bool
mirJoinedView(const MirPlace &place,
              const MirTemporaryMaterialization &materialization) {
  const auto *load = materialization.producer;
  return materialization && place.root == MirPlaceRootKind::Temporary &&
         place.projections.empty() &&
         place.type.kind == SemanticType::StringView &&
         place.traits.containsBorrowedState &&
         load->kind == MirInstructionKind::Load &&
         load->info.type == place.type &&
         load->info.traits.containsBorrowedState &&
         load->operands.size() == 1 &&
         load->operands.front().kind == MirOperandKind::Copy &&
         load->operands.front().place == place.id;
}

// A text temporary without a stored loan of its own: a joined view, or text
// that belongs to the caller.
[[nodiscard]] bool
mirUnloanedView(const MirBody &body, const MirPlace &place,
                const MirTemporaryMaterialization &materialization);

// A passive class value copied from an owned constructor field. This shape
// alone grants no authority: the completed CFG must prove what the read holds.
[[nodiscard]] inline bool mirConstructorFieldCopy(const MirBody &body,
                                                  const MirInstruction &load) {
  if (body.kind != MirBodyKind::Constructor || load.tombstone ||
      load.kind != MirInstructionKind::Load || !load.result ||
      load.operands.size() != 1 ||
      load.operands.front().kind != MirOperandKind::Copy ||
      load.info.type.kind != SemanticType::Class ||
      !load.info.traits.copyable || !load.info.traits.containsBorrowedState)
    return false;
  const auto *place = body.findPlace(load.operands.front().place);
  return place && place->root == MirPlaceRootKind::This &&
         !place->projections.empty() && place->type == load.info.type &&
         load.operands.front().type == place->type &&
         std::all_of(place->projections.begin(), place->projections.end(),
                     [](const auto &projection) {
                       return projection.kind == MirProjectionKind::Field ||
                              projection.kind == MirProjectionKind::Base;
                     });
}

// The owner that one reference field of a group's carrier refers to, when the
// group records it exactly, with the access it has. A carrier with a sole
// stored reference may leave the field out.
[[nodiscard]] std::optional<std::pair<MirPlaceId, AccessMode>>
mirHeldFieldReferent(const MirLoan &group, const std::vector<SymbolId> &fields,
                     bool soleReference);

// Whether a stored group may borrow the storage its references name directly,
// instead of being a reborrow of the innermost one. Those references add no
// dependency of their own: each only names storage, and the group itself
// protects all of that storage an access could reach.
[[nodiscard]] bool mirRootedGroup(const MirBody &body, const MirLoan &group,
                                  MirLoanId reference);

// Whether `reference`, one of the loans a value holds, is a shared reference
// that a group the value holds too stands for: both borrow the same place.
[[nodiscard]] bool mirCoveredReference(const MirBody &body,
                                       const std::vector<MirLoanId> &held,
                                       MirLoanId reference);

// Text copied through a reference mapped to a stored receiver field keeps
// the owning storage loan as well as the independently tracked text owners.
[[nodiscard]] const MirLoan *
mappedTextStorageLoan(const MirBody &body, const MirLoan &access,
                      const ExpressionInfo &info, BorrowOriginKind origin,
                      std::span<const BorrowedFieldOrigin> fields);

// Type-level capacity to carry dependencies, not a claim that this value
// currently has any. Expression-local ownerless facts may predate a store.
[[nodiscard]] bool mirTypeMayHoldDependencies(const SemanticType &type,
                                              const SemanticTypeTraits &traits);

// Whether a value of this type can hold a checked borrow anywhere in it. Raw
// pointers to untyped memory hold none; unrepresented contents might.
// Text, or a container or array whose type arguments are only text and
// scalars: storage the ownerless-text rules still cover (L-OWN-02 phase 4).
[[nodiscard]] bool mirTextOnlyType(const SemanticType &type);
// Whether a value of this type carries text and no other borrow: text or an
// aggregate of text and passive values with no reference, pointer or capture.
[[nodiscard]] bool mirOwnerlessTextOnlyType(const MirProgram &program,
                                            const SemanticType &type);
[[nodiscard]] bool mirTypeMayHoldBorrow(const MirProgram &program,
                                        const SemanticType &type);
// A concrete polymorphic payload is checked by its stored fields and bases,
// rather than by type arguments used only in its callable signature.
[[nodiscard]] bool mirConcretePayloadHasNoBorrow(const MirProgram &program,
                                                 const MirClassInstance &model);

// The instruction that makes the closure whose captures `loan` borrows, if it
// is a closure's own loan.
[[nodiscard]] const MirInstruction *mirClosureOf(const MirBody &body,
                                                 const MirLoan &loan);
// Whether every borrow that a value of this type can hold is text, so that it
// holds no reference and no closure. False if some part is unknown.
[[nodiscard]] bool mirHoldsOnlyText(const MirProgram &program,
                                    const SemanticType *type);

// A known empty set is ownerless; unknown must never be treated as empty.
// These are MIR loan groups, not runtime state or lifetime parameter names.
using MirCarriedLoans = std::optional<std::vector<MirLoanId>>;

// A carrier from a call that no input supplies is its own origin: its loan
// names no place outside that value.
[[nodiscard]] bool mirSelfOriginLoan(const MirBody &body, const MirLoan &loan);

struct MirCarrierRoot {
  MirPlaceRootKind kind = MirPlaceRootKind::Binding;
  std::size_t identity = 0;
  // Concrete formal packs share a binding, but each element has independent
  // contents and a distinct caller argument. Ordinary roots leave this empty.
  std::optional<std::size_t> packElement = std::nullopt;
  auto operator<=>(const MirCarrierRoot &) const = default;
};

// The caller's storage that a body reaches through references its formals hold.
inline constexpr MirCarrierRoot mirCallerReach{MirPlaceRootKind::This, 1};

// Resolve a formal root against the expanded signature and source bindings.
// A projected pack root is never silently treated as the whole binding.
[[nodiscard]] std::optional<std::size_t> mirRetainingParameterIndex(
    const MirBody &body, const std::vector<SemanticType> &parameterTypes,
    const std::vector<HirBindingId> &parameterBindings, MirCarrierRoot root);

struct MirCarrierFlow {
  // Optional converged dependencies at each reachable block entry. These are
  // value provenance facts, not permission to use an inactive or expired group.
  std::map<MirBlockId, std::map<MirCarrierRoot, MirCarriedLoans>> entryRoots;
  // Dependencies read by each instruction, before any replacement commits.
  std::map<MirInstructionId, MirCarriedLoans> reads;
  // Carried values used before their producer or after EndBorrow on a path.
  // Absence of an expired group is not an independent permission proof.
  std::map<MirInstructionId, MirCarriedLoans> unavailableReads;
  // Reads of values whose owners are unknown at a point where a local loan
  // of this body has already ended: the borrow check cannot show them valid.
  std::vector<MirInstructionId> unknownReadsAfterEnd;
  // A read or store relied on the absence of an implementation in this
  // exact class inventory. A different program must recheck the body.
  bool requiresClassInventory = false;
  // Receiver-only reads preserve the distinction from other call arguments
  // for direct operator calls without a separate CallInput instruction.
  std::map<MirInstructionId, MirCarriedLoans> receiverReads;
  std::map<MirInstructionId, MirCarriedLoans> unavailableReceiverReads;
  // Contents of each local that a staged read through a reference field passes
  // through: the carrier, and the locals its references reach.
  std::map<MirInstructionId, std::map<MirCarrierRoot, MirCarriedLoans>>
      referencePaths;
  // Contents of a call-result loan's physical source after the call's
  // modeled writes. Earlier results never acquire later writes retroactively.
  // These facts do not certify the result's source contract or permission;
  // consumers must independently check that contract and effects completeness.
  std::map<MirInstructionId, MirCarriedLoans> resultSourceContents;
  std::map<MirInstructionId, MirCarriedLoans> unavailableResultSourceContents;
  // The same contents without those a formal held on entry, which the caller
  // keeps alive. Empty does not mean ownerless.
  std::map<MirInstructionId, MirCarriedLoans> resultOwnContents;
  // Dependencies retained by the destination after an Initialize/Assign.
  std::map<MirInstructionId, MirCarriedLoans> stores;
  // Actual input and every possible destination of a retaining write. Unlike
  // stores, inputs do not include the destination's previous contents.
  std::map<MirInstructionId, MirCarriedLoans> storeInputs;
  std::map<MirInstructionId, std::vector<MirCarrierRoot>> storeTargets;
  // Preserve which input belongs to which actual destination. A call may
  // perform several independent stores; flattening them creates false
  // cross-destination lifetime dependencies.
  std::map<MirInstructionId, std::map<MirCarrierRoot, MirCarriedLoans>>
      storeInputsByTarget;
  // Known inputs stored among unknown contents, which a later read of that
  // storage therefore does not show.
  std::map<MirInstructionId, std::map<MirCarrierRoot, MirCarriedLoans>>
      hiddenStores;
  // Calls and constructions whose result may hold unknown dependencies.
  std::vector<MirInstructionId> unknownResults;
  // Actual source provenance at each modeled retaining call, keyed by the
  // callee's formal root. Preserve unknown and known-empty distinctly, even
  // when destination resolution prevents applying the write.
  std::map<MirInstructionId, std::map<MirCarrierRoot, MirCarriedLoans>>
      retainingInputs;
  // For virtual calls, record whether each formal (source, destination)
  // pair mapped to caller storage on every visit. Other effects of an
  // override can remain unknown even when a declared store is mapped.
  std::map<MirInstructionId,
           std::map<std::pair<MirCarrierRoot, MirCarrierRoot>, bool>>
      mappedVirtualStores;
  // Dependencies of returned values, distinct from loans merely read at exit.
  std::map<MirBlockId, MirCarriedLoans> returned;
  // Independently reconstructed contents of whole-value copies through a
  // shared reference parameter, excluding the transient physical access loan.
  std::map<MirInstructionId, MirCarriedLoans> copiedCallResults;
  std::map<MirInstructionId, MirCarriedLoans> unavailableCopiedCallResults;
  std::map<MirBlockId, MirCarriedLoans> exits;
  std::map<MirBlockId, MirCarriedLoans> unavailableExits;
  // Unsupported provenance or retaining call effects prohibit using this
  // result to shorten a loan. Existing conservative liveness remains valid.
  bool complete = true;
  // False when an operation might write storage without a modeled transfer.
  // Unknown reads still prevent liveness precision, but a direct write can
  // describe its added dependencies without knowing the old receiver state.
  bool effectsComplete = true;
  // Operations whose retaining effects could not be reconstructed. Structural
  // control-flow failures can also make effects incomplete without an entry.
  std::vector<MirInstructionId> incompleteEffectInstructions;
  // What each operand, then the receiver, of such an instruction supplies.
  // `held` is what the value holds, or for a reference what its referent
  // holds; `access` also includes the loans that reach it. `storage` is where
  // a reference may point, if known. A receiver is lent like a reference.
  struct UnresolvedInput {
    MirCarriedLoans held;
    MirCarriedLoans access;
    std::optional<std::vector<MirCarrierRoot>> storage;
    bool reference = false;
  };
  std::map<MirInstructionId, std::vector<UnresolvedInput>> unresolvedInputs;
};

struct MirRetainingStoreEffect {
  // Receiver or formal binding, never a local variable or a nominal type.
  MirCarrierRoot destination;
  MirCarrierRoot source;
  auto operator<=>(const MirRetainingStoreEffect &) const = default;
};

struct MirRetainingStoreEffects {
  // Known retention obligations survive incomplete effects. Without complete,
  // these can only widen lifetimes, never authorize stores or narrow results.
  std::vector<MirRetainingStoreEffect> effects;
  // Known formal/receiver contents forwarded by normal returns. Nullopt is
  // unknown, while an empty vector proves an independent returned value.
  std::optional<std::vector<MirCarrierRoot>> returnedOrigins;
  // RFC 0003 M6: the returned origins of a summary incomplete only for calls
  // of overrides on caller storage, when every origin is a by-value formal.
  // Those calls cannot reach a by-value formal's storage, so the result holds
  // what those formals held whatever the overrides do.
  std::optional<std::vector<MirCarrierRoot>> returnedOriginsBesideOverrides;
  // Body-local origins for each retaining instruction, before flattening the
  // callable's summary. Only usable when complete is true. This distinguishes
  // a modeled store from another use of the same input (which may still need
  // an ownerless or escape contract); it is not source storage permission.
  std::map<MirInstructionId, std::vector<MirRetainingStoreEffect>> writeEffects;
  bool complete = false;
};

// What a caller needs to know of a callee that a package supplies without its
// body: whether the effects are complete, which inputs the result may hold
// ("?" if unknown) and which inputs hold another afterwards ("0<1"). Input 0 is
// the receiver; others are one more than a parameter's index. Empty if the
// effects are complete and there are none. Nullopt if an input has no index.
[[nodiscard]] std::optional<std::string>
packageRetention(const MirProgram &program, const MirFunctionInstance &function,
                 const MirRetainingStoreEffects &effects);
// The same, whatever a caller may need the body for. With `statics`, a store
// into static storage names it as `mir_detail::renameStatics` expects.
[[nodiscard]] std::optional<std::string>
retentionRecord(const MirFunctionInstance &function,
                const MirRetainingStoreEffects &effects, bool statics = false);
[[nodiscard]] std::optional<std::string>
retentionRecord(const MirConstructorInstance &constructor,
                const MirRetainingStoreEffects &effects, bool statics = false);

struct MirConservativeRetention {
  std::vector<HirBindingId> carriers;
  bool unmappedStorage = false;
};

// Proven writes remain obligations even when another operation makes exact
// body flow incomplete. This only widens fallback liveness; it never grants
// source storage permission or treats unknown inputs as ownerless.
[[nodiscard]] std::map<MirLoanId, MirConservativeRetention>
conservativeMirRetentions(const MirCarrierFlow &flow);

// Storage only this body keeps alive or unchanged: a place it owns, or one
// it borrows for the call. Text a formal brought in outlives the call.
[[nodiscard]] bool mirBodyDependency(const MirBody &body, MirLoanId id,
                                     bool writable = false);
// The read-only reference formal whose referent `loan` borrows, reached only
// through that reference and fields, never through another reference.
[[nodiscard]] std::optional<HirBindingId> mirReferentFormal(const MirBody &body,
                                                            MirLoanId loan);
[[nodiscard]] std::optional<HirBindingId>
mirReferentFormalPlace(const MirBody &body, MirPlaceId place);
// Whether the signature lets `loan`, a borrow of a formal's referent, be kept
// in `target`.
[[nodiscard]] bool mirDeclaredReferentStore(const MirBody &body,
                                            const MirCarrierRoot &target,
                                            MirLoanId loan);
// Storage that outlives this body: the caller's, or a capture's.
// Whether `symbol` names a field or payload written
// `std::string_view<static>`. A store into one is a store into static
// storage named by that symbol, as a Rust `&'static str` field takes only
// 'static text (L-OWN-02).
[[nodiscard]] bool mirStaticTextStorage(const MirProgram &program,
                                        std::size_t symbol);
[[nodiscard]] bool mirCallerStorage(const MirBody &body,
                                    const MirCarrierRoot &root);
// A by-value parameter this body hands on, to its caller or another owner.
[[nodiscard]] bool mirMovedFormal(const MirBody &body,
                                  const MirCarrierRoot &root);

// Reuse converged helper summaries while inspecting one immutable program.
// The program and its bodies must remain unchanged for this object's lifetime.
// A detached caller body may change between flow queries: its flow is always
// reconstructed, and only summaries of functions in the immutable program are
// cached. A changed program (including a mutated-MIR test) needs a new session;
// provisional recursive facts never escape a query.
// Forward fixed point over actual MIR control flow. Copies retain independent
// sets; exact direct local replacements kill the previous set; projected and
// indirect writes widen. This query does not admit a source store or certify
// raw storage: those require their separate type/storage contracts.
[[nodiscard]] MirCarrierFlow
deriveMirCarrierFlow(const MirBody &body, const MirProgram *program = nullptr,
                     bool includeBlockEntries = false);

// What a normal return may carry: loans of the body, and whether it may also
// carry what a formal or the receiver held on entry, which the caller keeps
// alive. Nullopt for a return whose contents are unknown.
struct MirReturnedContents {
  std::vector<MirLoanId> loans;
  bool callerContents = false;
};
[[nodiscard]] std::map<MirBlockId, std::optional<MirReturnedContents>>
deriveMirReturnedContents(const MirBody &body, const MirProgram &program);

enum class MirClassTypeMatch { First, Unique };

// Exact type equality selects a concrete specialization. Unique queries reject
// duplicate rows, including malformed MIR presented to the verifier.
[[nodiscard]] const MirClassInstance *
findMirClassByType(const MirProgram &program, const SemanticType &type,
                   MirClassTypeMatch match);

// Stores into storage that outlives a body, and the dependencies of its
// returned values that none of its formals supplied.
struct MirOuterStore {
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  MirCarrierRoot target;
  // The stored dependency, and the formal that supplied it if one did.
  MirLoanId loan = 0;
  std::optional<std::size_t> formal;
};
struct MirOuterStores {
  std::vector<MirOuterStore> stores;
  std::vector<std::pair<MirBlockId, MirLoanId>> returns;
  // Calls with a modeled store whose destination or input is unknown here.
  struct UnknownCall {
    MirBlockId block = 0;
    MirInstructionId instruction = 0;
    // What the inputs it stores hold, if known.
    std::optional<std::vector<MirLoanId>> inputs;
  };
  std::vector<UnknownCall> unknownCalls;
};

namespace mir_detail {
struct MirFunctionSummary;
// Whether an object of a type holds no checked borrow, and whether that
// answer relied on the class inventory, for each query in order and all in one
// analysis context. A query that records the inventory dependency is marked
// `tracked`. For tests.
struct NoBorrowQuery {
  SemanticType type;
  bool tracked = false;
};
struct NoBorrowAnswer {
  bool holdsNone = false;
  bool usesClassInventory = false;
  friend bool operator==(const NoBorrowAnswer &,
                         const NoBorrowAnswer &) = default;
};
[[nodiscard]] std::vector<NoBorrowAnswer>
noBorrowAnswers(const MirProgram &program,
                const std::vector<NoBorrowQuery> &queries);
// The unique cleanup recipe of each type in order, all asked in one analysis
// context as carrier flow asks them. For tests.
[[nodiscard]] std::vector<std::optional<MirDropType>>
contextCleanupTypes(const MirProgram &program,
                    const std::vector<SemanticType> &types);
} // namespace mir_detail
namespace mir_detail {
struct MirOpaqueBorrowMemo;
}
// RFC 0003 M6: `compute`'s answer for whether a by-value result of `type`
// holds opaque borrows, remembered by the analysis that holds `program`
// immutable on this thread, if any. `compute` walks with the answers kept
// for the nominal types it reaches: the analysis's, or its own.
bool mirRememberedOpaqueResult(
    const MirProgram &program, const SemanticType &type,
    const std::function<bool(mir_detail::MirOpaqueBorrowMemo &)> &compute);
// The views of whose implementations an analysis asks whether they hold a
// borrow, and what destroying them does. Not those that the implementations
// hold or destroy in turn.
struct MirUsedViews {
  std::set<HirClassInstanceId> holds, destroys;
};
// The destructors that a cleanup may run.
struct MirCleanup {
  std::vector<HirDestructorInstanceId> destructors;
  // What those do that an edited program does not have.
  std::set<std::string_view> omitted;
};
// What destroying a view runs for the implementations that a program has.
struct MirViewCleanup {
  // All of it, with what the program leaves out, stays inside the object.
  bool isPrivate = false;
  // Whether the rest covers each of those implementations.
  bool known = true;
  std::vector<HirDestructorInstanceId> destructors;
  // The views that they destroy in turn.
  std::set<HirClassInstanceId> views;
};
class MirCarrierAnalysis {
public:
  explicit MirCarrierAnalysis(const MirProgram &program);
  ~MirCarrierAnalysis();
  [[nodiscard]] const MirProgram &program() const;
  // Does this body require verification with the client's class inventory?
  [[nodiscard]] bool requiresClassInventory(const MirBody &body);
  [[nodiscard]] MirCarrierFlow flow(const MirBody &body,
                                    bool includeBlockEntries = false);
  [[nodiscard]] MirRetainingStoreEffects
  retainingStores(HirFunctionInstanceId function);
  // What a constructor stores in the new object, its other arguments and
  // static storage. An incomplete summary only adds obligations.
  [[nodiscard]] MirRetainingStoreEffects
  constructorStores(HirConstructorInstanceId constructor);
  // The constructor's parameters whose contents the new object keeps. Those
  // of an incomplete summary only add obligations.
  [[nodiscard]] std::vector<std::size_t>
  constructedFrom(HirConstructorInstanceId constructor);
  // The formals and receiver that the body may leave a borrow in, and
  // mirCallerReach. Nullopt if some store is unknown.
  [[nodiscard]] std::optional<std::vector<MirCarrierRoot>>
  functionTargets(HirFunctionInstanceId function);
  // The parameters and caller reach a constructor may leave a borrow in, as
  // functionTargets gives a function's. Nullopt if some store is unknown.
  [[nodiscard]] std::optional<std::vector<MirCarrierRoot>>
  constructorTargets(HirConstructorInstanceId constructor);
  // A lambda's targets may name its captures, as symbol roots: storage its
  // closure reaches.
  [[nodiscard]] std::optional<std::vector<MirCarrierRoot>>
  lambdaTargets(HirLambdaId lambda);
  // The parameters whose contents a function is known to store nowhere outside
  // itself.
  [[nodiscard]] std::vector<std::size_t>
  unkeptParameters(HirFunctionInstanceId function);
  // What cleanup of `recipe`, or of an implementation of `view`, may run.
  // Nullopt if that is unknown.
  [[nodiscard]] std::optional<MirCleanup>
  cleanupRuns(const MirDropType &recipe);
  [[nodiscard]] std::optional<MirCleanup> cleanupRuns(HirClassInstanceId view);
  [[nodiscard]] MirViewCleanup viewCleanup(HirClassInstanceId view);
  // Adds what the analysis may ask because of a value of a type, or a cleanup.
  void usedViews(const SemanticType &type, MirUsedViews &uses);
  void usedViews(const MirDropType &recipe, MirUsedViews &uses);
  // Whether a call of this lambda returns at most what its closure and
  // arguments hold: true if a result may hold some of it, false if none does.
  // Nullopt when that is unknown.
  [[nodiscard]] std::optional<bool> closureRelays(HirLambdaId lambda);
  [[nodiscard]] MirOuterStores
  outerStores(const MirBody &body,
              const std::vector<SemanticType> &parameterTypes,
              const std::vector<HirBindingId> &parameterBindings,
              std::optional<HirClassInstanceId> owner);
  // The same record for a constructor. Nullopt unless it writes only the new
  // object and its own storage, so no caller needs to see its body.
  [[nodiscard]] std::optional<std::string>
  packageConstructor(HirConstructorInstanceId constructor);
  // Whether a destructor writes only the object and its own storage.
  [[nodiscard]] bool packageDestructor(HirDestructorInstanceId destructor);
  // Where it may leave a borrow, as `functionTargets` says for a function.
  [[nodiscard]] std::optional<std::vector<MirCarrierRoot>>
  destructorTargets(HirDestructorInstanceId destructor);

private:
  friend class MirLowerer;
  // Only detached lowering uses these projections. The completed program's
  // verifier starts with a fresh analysis and reconstructs all write sites.
  void
  readPredecessors(std::span<const mir_detail::MirFunctionSummary> summaries);
  void publishPredecessors(std::span<mir_detail::MirFunctionSummary> summaries);
  friend class MirBodyWorkers;
  friend class MirCarrierAnalysisScope;
  friend const MirClassInstance *findMirClassByType(const MirProgram &,
                                                    const SemanticType &,
                                                    MirClassTypeMatch);
  friend std::uint64_t activeMirCarrierSession(const MirProgram &program);
  friend bool mirRememberedOpaqueResult(
      const MirProgram &program, const SemanticType &type,
      const std::function<bool(mir_detail::MirOpaqueBorrowMemo &)> &compute);
  friend MirCarrierFlow deriveMirCarrierFlow(const MirBody &body,
                                             const MirProgram *program,
                                             bool includeBlockEntries);
  friend MirCarrierFlow
  deriveMirPrefixCarrierFlow(MirBody &prefix, MirBlockId target,
                             const MirProgram *program,
                             MirCarrierAnalysis *analysis);
  friend std::map<MirBlockId, std::optional<MirReturnedContents>>
  deriveMirReturnedContents(const MirBody &body, const MirProgram &program);
  struct Impl;
  std::unique_ptr<Impl> implementation;
};

// Run detached lowerings or verify the current immutable program. A group
// exclusively borrows the parent analysis until the last worker has joined.
class MirBodyWorkers {
public:
  enum class Input { Detached, WholeProgram };
  static unsigned count(std::size_t functions, unsigned jobs);
  static void
  run(unsigned workers, std::size_t bodies, MirCarrierAnalysis *parent,
      Input input,
      const std::function<void(std::size_t, MirCarrierAnalysis *)> &process);
};

// Populate the transient body's SSA use index when carrier flow uses liveness.
void indexMirCarrierFlowUses(MirBody &body);

// Exclusively borrow the unfinished body and restore its frontiers and use
// index on exit. Solve the entire CFG, returning entry roots only for the
// requested block when it is reachable and the fixed point converges.
[[nodiscard]] MirCarrierFlow
deriveMirPrefixCarrierFlow(MirBody &prefix, MirBlockId target,
                           const MirProgram *program = nullptr,
                           MirCarrierAnalysis *analysis = nullptr);

// While alive on this thread, deriveMirCarrierFlow over the analysis's
// program reuses its call summaries, and each flow of one of the program's
// own bodies is computed once. Only for a program that does not change while
// the scope is alive (whole-program verification); a body outside the
// program (an edited copy, for example) is always analysed afresh.
// The analysis a live MirCarrierAnalysisScope holds over `program`, if any.
[[nodiscard]] MirCarrierAnalysis *
activeMirCarrierAnalysis(const MirProgram &program);
// A process-unique identity of the live scope over `program` (0 if none).
// Queries over that immutable program may cache results under it.
[[nodiscard]] std::uint64_t activeMirCarrierSession(const MirProgram &program);

class MirCarrierAnalysisScope {
public:
  explicit MirCarrierAnalysisScope(MirCarrierAnalysis &analysis);
  ~MirCarrierAnalysisScope();
  MirCarrierAnalysisScope(const MirCarrierAnalysisScope &) = delete;
  MirCarrierAnalysisScope &operator=(const MirCarrierAnalysisScope &) = delete;

private:
  MirCarrierAnalysis *previous = nullptr;
};

// Reconstruct source-body effects from MIR writes and entry provenance.
// With a program, static helper calls compose through the same analysis;
// recursive helpers converge over finite formal-root effect relations.
// This does not authorize a store: typed lifetime/storage contracts remain
// separate obligations. Unsupported calls and local escaping origins yield
// incomplete rather than an empty (non-retaining) summary.
[[nodiscard]] MirRetainingStoreEffects
deriveMirRetainingStoreEffects(const MirFunctionInstance &function,
                               const MirProgram *program = nullptr);

} // namespace lang
