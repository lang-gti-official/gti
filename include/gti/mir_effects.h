#pragma once

#include "gti/mir.h"

#include <cstddef>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lang {

inline constexpr std::size_t mirInstructionKindCount =
    static_cast<std::size_t>(MirInstructionKind::Count);
inline constexpr std::size_t mirOperationCount =
    static_cast<std::size_t>(MirOperation::Count);
inline constexpr std::size_t intrinsicKindCount =
    static_cast<std::size_t>(IntrinsicKind::Count);
inline constexpr std::size_t synchronizationOperationKindCount =
    static_cast<std::size_t>(SynchronizationOperationKind::Count);
inline constexpr std::size_t atomicMemoryOrderCount =
    static_cast<std::size_t>(AtomicMemoryOrder::Count);

[[nodiscard]] std::string_view name(MirInstructionKind kind);
[[nodiscard]] std::string_view name(MirOperation operation);
[[nodiscard]] std::string_view name(IntrinsicKind intrinsic);
[[nodiscard]] std::string_view name(SynchronizationOperationKind kind);
[[nodiscard]] std::string_view name(AtomicMemoryOrder order);

[[nodiscard]] MirEffectTraits effects(MirInstructionKind kind);
[[nodiscard]] MirEffectTraits effects(MirOperation operation);
[[nodiscard]] MirEffectTraits effects(IntrinsicKind intrinsic);
[[nodiscard]] MirEffectTraits effects(SynchronizationOperationKind kind);
// Integer, floating, bool, char, null and raw-pointer values, plus integral
// enums when the program is supplied: the scalar leaves of generated records.
[[nodiscard]] bool isMirScalarValueType(const MirProgram *program,
                                        const SemanticType &type);
// Type-level eligibility for generated record/enum operations below, including
// integral enums. Non-enum scalars return false; use isMirScalarValueType.
// Query the actual operation: a deleted copy does not prohibit generated move.
// This is an effect classification, not a bytewise-relocation or alias proof.
enum class MirStructuralValueOperation { Copy, Move, Drop };
[[nodiscard]] bool
isMirStructuralValueType(const MirProgram &program, const SemanticType &type,
                         MirStructuralValueOperation operation);
// Exact scalar final-address construction (integer, floating, bool, char,
// null or raw pointer pointee) has no selected constructor, cleanup or
// adapter. An owner-aware form also carries an exact mutable lifetime witness.
// It still writes raw storage and requires the ordinary
// unsafe vacancy/extent/alignment contract; this is not a validity proof.
[[nodiscard]] bool
isMirScalarFinalAddressConstruction(const MirInstruction &instruction);
// The same vacant-storage transfer for an integral-enum scalar or an exact
// generated scalar-record copy/move, including owned value initialization.
// Uses the verifier's construction shape and
// the structural transport classification below; no source constructor or
// replacement.
[[nodiscard]] bool
isMirStructuralFinalAddressConstruction(const MirProgram &program,
                                        const MirInstruction &instruction);
// Exact generated copy/move of ordinary scalar-field records. This proves
// transport, not cleanup, replacement, raw-pointee validity or alias freedom.
// Unsupported capabilities, borrowed state and open/overlapping layouts fail
// closed. Shared effects and optimizer transfer use the same classification.
[[nodiscard]] bool
isMirStructuralValueTransfer(const MirProgram &program,
                             const MirInstruction &instruction);
// A verified moving extraction from a wholly passive payload enum retires only
// its selected source payload. It conveys no variant or alias proof.
[[nodiscard]] bool
isMirStructuralPayloadExtraction(const MirProgram &program,
                                 const MirInstruction &instruction);
// Generated scalar records can retire their own storage without executing
// user/runtime cleanup. This does not prove their storage is disjoint from any
// other place.
[[nodiscard]] bool isMirStructuralValueDrop(const MirProgram &program,
                                            const MirInstruction &instruction);
[[nodiscard]] MirEffectTraits effects(const MirInstruction &instruction);
[[nodiscard]] MirEffectTraits effects(const MirProgram &program,
                                      const MirInstruction &instruction);
// The same effects for an instruction of `body`, a body of `program`, without
// searching the program for the body that contains it.
[[nodiscard]] MirEffectTraits effects(const MirProgram &program,
                                      const MirBody &body,
                                      const MirInstruction &instruction);

[[nodiscard]] std::optional<MirEffectSummary>
exactMirInvocationSummary(const MirProgram &program, const MirBody &body,
                          const MirInstruction &instruction);

// The exact source bodies an invocation, drop or cleanup instruction runs.
// `boundary` marks unresolved dynamic dispatch, callbacks, native or unknown
// definitions and polymorphic cleanup: code outside the program's exact bodies.
struct MirInvocationTargets {
  bool boundary = false;
  std::vector<MirBodyAddress> addresses;
};
[[nodiscard]] MirInvocationTargets
mirInvocationTargets(const MirProgram &program, const MirBody &body,
                     const MirInstruction &instruction);

[[nodiscard]] MirProgramEffectSummaries
deriveMirProgramEffectSummaries(const MirProgram &program);

struct MirOwnedStoragePayloadInitialization {
  SemanticType payloadType;
  MirPlaceId parameterPlace = 0;
  MirDropObligationId parameterDrop = 0;
};

// A trusted opaque-storage constructor consumes this exact owned parameter
// before its cleanup-only source body. The remaining Drop sees moved-from
// state. This is not a failure-effect refinement or a source-destructor waiver.
[[nodiscard]] std::optional<MirOwnedStoragePayloadInitialization>
mirOwnedStoragePayloadInitialization(const MirProgram &program,
                                     const MirConstructorInstance &constructor);

struct MirDefinedFailureEffects {
  std::vector<bool> functions;
  std::vector<bool> constructors;
  std::vector<bool> destructors;

  friend bool operator==(const MirDefinedFailureEffects &,
                         const MirDefinedFailureEffects &) = default;
};

// Failure-dimension slice of O-MIR-02. Each result is indexed by its concrete
// instance ID and remains conservative (`true`) unless an acyclic, closed,
// bounded scalar/static-call/construction/normal-cleanup graph is proved from
// MIR alone.
[[nodiscard]] MirDefinedFailureEffects
deriveMirDefinedFailureEffects(const MirProgram &program);

// Proves that moving a value cannot execute a GTI defined-failure edge. For a
// class this requires an exact concrete MIR instance, a generated move member,
// and recursively failure-free structural state; declared move bodies remain
// outside the proof.
[[nodiscard]] bool mirTypeMoveIsDefinedFailureFree(const MirProgram &program,
                                                   const SemanticType &type);

// Generated relocation into an empty slot, including lifecycle-guarded
// source-destructor classes and their complete base/field state. This does
// not prove assignment safe: replacement must still run the old cleanup.
// Nor does it establish relocation eligibility. A native mutex move constructs
// a fresh mutex and transfers its payload without a GTI failure edge, while
// its byte/structural relocation eligibility remains unavailable.
[[nodiscard]] bool
mirTypeRelocationIsDefinedFailureFree(const MirProgram &program,
                                      const SemanticType &type);

// Replays semantic structural relocation eligibility over concrete MIR type
// identities. Verification compares published nominal traits with this proof;
// backend selection must consume it, never infer eligibility from C++ names.
[[nodiscard]] RelocationKind mirTypeRelocationKind(const MirProgram &program,
                                                   const SemanticType &type);

// The relocation a generated value move performs. It equals
// mirTypeRelocationKind except for borrow carriers (owner decision
// 2026-10-28): a carrier whose borrowed state is references and views into
// storage outside the object relocates structurally, as the addresses it
// holds, and its loans follow it as for any value move. MIR forbids moving a
// borrowed place, so no carrier can hold a live borrow of its own storage.
// Source-visible relocation (std::relocatable and relocating swaps) still
// uses mirTypeRelocationKind.
[[nodiscard]] RelocationKind
mirTypeMoveRelocationKind(const MirProgram &program, const SemanticType &type);

// Exact ordered class/unique-owner/collection cleanup: the class's guarded
// source body, if any, precedes its active subobjects. All are represented;
// recursive ownership uses exact class back-edges; unsupported subobjects
// have no descriptor.
[[nodiscard]] std::optional<MirDropType>
mirUniqueCleanupType(const MirProgram &program, const SemanticType &type);
// mirUniqueCleanupType for one program, derived once per type. The program
// must not change while the table is used; one owner (a lowering schedule,
// a verification pass, an LLVM session) holds one table at a time on one
// thread. Under GTI_COMPILER_VALIDATION every repeated answer is derived
// again and compared.
class MirCleanupRecipes final {
public:
  explicit MirCleanupRecipes(const MirProgram &program) : program_(&program) {}
  [[nodiscard]] const std::optional<MirDropType> &
  operator()(const SemanticType &type);
  [[nodiscard]] bool boundTo(const MirProgram &program) const {
    return program_ == &program;
  }

private:
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  const MirProgram *program_;
  std::unordered_map<SemanticType, std::optional<MirDropType>, TypeHash>
      recipes_;
};
// A complete, exact recipe that retires native state without source code,
// allocation release, borrowed dependencies or a defined-failure channel.
[[nodiscard]] bool mirDropIsNativeRetirement(const MirProgram &program,
                                             const MirDropType &type);

// All exact source-destructor effects of a represented cleanup schedule, not
// one representative leaf standing in for a whole aggregate. The argument
// must be a complete root recipe, not a projected child containing back-edges.
[[nodiscard]] std::vector<HirDestructorInstanceId>
mirDropDestructorTargets(const MirDropType &type);
[[nodiscard]] bool mirDropHasPolymorphicCleanup(const MirDropType &type);
[[nodiscard]] bool mirDropMayRaiseDefinedFailure(const MirProgram &program,
                                                 const MirDropType &type);

// Compatibility accessor for clients of MIR v20's function-only slice.
[[nodiscard]] std::vector<bool>
deriveMirScalarDefinedFailureEffects(const MirProgram &program);

} // namespace lang
