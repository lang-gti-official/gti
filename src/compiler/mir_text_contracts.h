#pragma once

#include "gti/mir_verifier.h"

#include <map>
#include <optional>
#include <span>
#include <string>

namespace lang {
struct MirCarrierFlow;
}

namespace lang::mir_detail {
// Whether a value of `type` may carry text or a reference, through its
// represented fields and payloads.
[[nodiscard]] bool mirTypeMayCarryTextOrReference(const MirProgram &program,
                                                  const SemanticType &type);
// Whether a function has a destination that may receive and keep a borrow:
// a mutable receiver or a mutable reference formal.
[[nodiscard]] bool
mirHasMutableRetainingDestination(const MirProgram &program,
                                  const MirFunctionInstance &function);
// Text, or a class that may hold text with an owner.
[[nodiscard]] bool mayHoldText(const MirProgram &program,
                               const SemanticType &type);
// Where a value of this type can keep text: in its own fields and payloads,
// where only ownerless text goes, or in storage it points to as well.
enum class TextReach : std::uint8_t { None, Inline, Storage };
[[nodiscard]] TextReach textReach(const MirProgram &program,
                                  const SemanticType &type);

// A direct text field of a class whose type has no borrowed state. A value of
// that class may still carry the field's read-only text owner dependency in a
// Stored loan designating the field (L-OWN-02).
[[nodiscard]] bool directTextField(const MirProgram &program,
                                   const SemanticType &type, SymbolId field);
// A text payload of a payload enum whose type has no borrowed state. A value
// of that enum may carry the payload's read-only text owner dependency in a
// Stored loan designating the payload (L-OWN-02).
[[nodiscard]] bool directTextPayload(const MirProgram &program,
                                     const SemanticType &type,
                                     SymbolId payload);
// A path from `type` to text through class fields and payload-enum payloads,
// none with borrowed state: `{field}`, `{field, payload}` or a nested path.
[[nodiscard]] bool directTextPath(const MirProgram &program,
                                  const SemanticType &type,
                                  std::span<const SymbolId> path);
// Whether a constructor stores text a formal holds in a field of its object,
// directly or through a class formal: its clients verify those relays
// against its field initializers.
[[nodiscard]] bool
constructorStoresTextInputs(const MirProgram &program,
                            const MirConstructorInstance &constructor);
// The formal that alone initializes the text field path `path` of the
// constructor's class, when that formal reaches no other text initializer.
[[nodiscard]] std::optional<std::size_t>
dependentTextFieldFormal(const MirProgram &program,
                         const MirConstructorInstance &constructor,
                         std::span<const SymbolId> path);
// The path at which the constructor alone stores the text that its class
// formal `parameter` holds at `held`, through one field of the formal or the
// whole value, which a construction may re-root its argument's owner
// dependency at.
[[nodiscard]] std::optional<std::vector<SymbolId>>
dependentTextRelayPath(const MirProgram &program,
                       const MirConstructorInstance &constructor,
                       std::size_t parameter, std::span<const SymbolId> held);
// A guard: an object whose cleanup ends a borrow of the owner of what it points
// to, as a std::ref_cell's does.
[[nodiscard]] bool mirGuardType(const MirProgram &program,
                                const SemanticType &type);

} // namespace lang::mir_detail
