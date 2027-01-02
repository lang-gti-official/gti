# Backend And Native Handoff

Status: current architecture. LLVM is the only developed backend and the
default on every target; a target it does not support reports `GTI-B0003`.
The C++ backend is frozen and separated from default builds, tests, CI and
releases: its code remains, built only with `-DGTI_ENABLE_CPP_BACKEND=ON`, and
selecting it in a toolchain without it is a configuration error. Reintroducing
it requires a separate owner decision. References to C++ representation
throughout this document describe that frozen implementation. See
[ADR 031's C++ backend separation](../decisions/031-native-llvm-backend-foundation.md#c-backend-separation-2026-11-10).

LLVM consumes the compiler-owned, backend-neutral `LoweredProgram`.
Unsupported required shapes reject with `GTI-B0003` before artifact
publication. Backends share this sealed input contract.
They do not receive the AST,
`SemanticModel`, `HirProgram`, source MIR, optimizer side tables, or generated
C++. The backend chooses target representation, but it cannot recover missing
language meaning from an upstream representation or from host C++ behavior.

For artifact generation, the builder verifies source and optimized MIR and
collects their metadata before moving the optimized MIR into the sealed
program. Callers that retain their MIR can pass it by reference to copy it.
The driver retains diagnostic sources and requested optimizer outputs, and
releases the frontend and optimizer snapshots before backend generation.

Typed macro results reach this boundary only as verified ordinary MIR
initialization, lifecycle, cleanup and join transport. The backend never
executes a HIR result region or interprets a macro-local return as a native
function return. Written-expression metadata is normalized to a static text
literal before MIR; a leaked source-query capability is rejected, not emitted
as a runtime function or evaluated argument.

Whole owning-array movement into an adjacent fresh binding uses the shared
failure-free relocation proof, not the narrower passive move/assignment proof.
Generated transfer may include guarded source destructors: it transfers their
active cleanup state without running them. The exact typed source, vacant
destination, single result consumer and lifecycle reparenting remain mandatory;
this does not authorize replacement of live objects.

Hosted argument marshalling consumes the verified startup drop recipe when
argument construction or append fails. A source-owned vector may have
failure-capable destruction: its secondary-failure Invoke/terminal envelope is
checked rather than projected away as failure-free behavior. Emission runs that
exact cleanup under the original failure context before terminal containment.
No hidden native unwinding replaces that MIR schedule. Owning payload-enum
returns use the same exact unpublished-result recipe, including a secondary
failure during rollback.

The phase direction is:

```text
source -> AST -> semantics -> HIR -> source MIR -> verified optimization
       -> LoweredProgram -> backend -> BackendArtifact -> driver
```

AST owns written syntax, semantics owns resolved language meaning, HIR owns
concrete instances and typed values, MIR owns executable control flow and
effects, `LoweredProgram` owns the complete backend-neutral program contract,
and each backend owns target representation.

Payload enum representation rows carry the complete semantic enum type, not
only an `EnumId`. Definition naming, dependency scheduling, construction,
matching and lifecycle lookup distinguish every exact instance. Verification
rejects missing or conflicting concrete rows; generic primaries cannot serve as
a fallback representation. Passive aggregate enum results use verified folded
traits, while an owning enum argument produced by a call reuses that call's
proved success-only result slot and ordinary ordered transfer/failure cleanup.
No AST/HIR-only enum execution route is introduced.

Guarded enum reference inventories include abstract referent paths that are
provenance, not unconditional reads of native fields in possibly inactive
alternatives. The backend omits a path's physical alias only after checking its
exact typed enum-field/dereference chain and absence of runtime storage/address
uses. Stored loans carry no native pointer; selected-reference extraction,
reference-returning calls and exact return-pointer transfers supply their own
runtime addresses. Generic Borrow or entry-address uses cannot hide behind this
classification. The same rule admits a place rooted at a field-less Stored
loan, whose borrow-carrying local or class value holds its references
internally. Such a place names the carried external owner, for example as the
source of a reference selected from that carrier's payload. It is never spelled,
so any runtime use of it rejects the body. A Stored dependency inherited from a
reference binding names that binding's referent, as a parameter entry does.
Fresh owning enum returns may cross their verified erased Stored-to-Return
borrow publication and EndBorrow markers without inventing a second result
slot; all actual cleanup and success-only initialization remains in the
original MIR order.

Payload alternatives construct in place from their already selected MIR
operands. The native enum's in-place alternative constructor avoids temporary
alternative and whole-enum transfers. List initialization preserves operand
evaluation order. An owning fresh alternative followed immediately by its
constructor-field `Initialize` may use the final field storage directly: the
existing publication proof establishes the observation-free empty field shell,
unique result consumer, result activation, field rollback obligation and exact
`Reparent`. Adjacency excludes intervening failures or observations. Non-adjacent
and returned/moved inputs retain their original staged publication. MIR cleanup
and lifetime events are not removed or rescheduled by this representation choice.

A switch over a payload-enum place observes that place's discriminant even
when all payloads are passive. It does not first copy the complete enum. Arm
bindings independently retain their selected copy, borrow or consuming-transfer
semantics; an ordinary integral enum still uses the scalar switch path.

A staged call receiver can cross the existing scalar conditional-argument
control flow when its exact origin remains unchanged. The receiver place may be
a bare local, the exact full-expression slot, or a binding-rooted path of field
selections and reference dereferences, such as a container field inside a
`mut { }` group reached through a `mut` reference parameter: references are
never reseated and field offsets are constant, so re-spelling that place at the
consuming call denotes the object staged before the diamond. Index, raw-memory
and pack projections remain outside this proof. Checked numeric alias
and concrete type-parameter conversions use MIR's numeric-intrinsic `Call`
representation; they receive the same staging admission as `Compute/Convert`.
The conversion still executes at its own instruction, with its original Invoke
and failure cleanup before later arguments. This does not admit arbitrary
intervening calls, receiver mutation, raw memory operations or new loan shapes.

Signature-pattern primaries retain both their resolved public argument shapes
and binder projections in sealed lowered declarations. Native template carriers
spell a primary with the public arity and one patterned definition; GTI has
already checked all applications and selected their concrete identities.
The C++ spelling does not introduce competing specialization selection or
source-level deduction. Concrete representations use the same resolved
bindings, and executable fields, constructors, and methods remain MIR-owned.

The C++ representation preserves GTI's distinct unsigned eight-bit `char` as
`char8_t`, while `uint8_t` uses `std::uint8_t`. Collapsing both to the latter
would merge distinct generic-owner member specializations in one translation
unit. Character literals, checked string-view reads, and character storage use
the same representation; text views inspect its bytes through C++ `char`.
This requires no new source meaning or C ABI: GTI already distinguishes these
types and excludes `char` from the public C ABI.

Scalar unique allocation uses a status-returning native allocation helper
selected from the verified MIR instruction. It performs the exact zero/one
scalar initialization and publishes only on success. The instruction's exact
allocation outcome produces a bounded record and calls the allocation-free
abort entry point; exhaustion has no cleanup/containment edge. Its native
nothrow new-expression permits process allocation/release elision under ADR
022's revised policy. This does not permit deleting application resource
calls. The helper contains no constructor dispatch or source-level selection.
Selected ordinary class construction uses MIR's separate `AllocateObject`
resource and exact constructor call. Raw storage has no live pointee cleanup;
its MIR failure Drop only frees bytes. Prepared owning class arguments occupy
lifetime slots before allocation; exhaustion aborts without destroying them.
A successful
constructor publishes the owner, while a failed constructor retains its
original record and follows the explicit raw-storage cleanup edge. The
existing constructor rollback proof remains mandatory. Targetless generated
default/copy/move construction uses the same explicit storage protocol; a
generated default requiring a field/base schedule must retain its exact
constructor target. There is no fallback native `make_unique` execution path.
The allocation intrinsic consumes its exact prepared borrows through the same
pending-input/success-chain proof as ordinary calls. An abort-only allocation
can share a block with subsequent owner publication; its already consumed
inputs must not remain pending across that publication. No arbitrary intervening
effects or new argument lifetimes are admitted by this bookkeeping.

## Opt-in Source Debug Locations

Source-level debugging maps statement locations. `CompilationRequest` can
ask the frontend-aware `LoweredProgramBuilder` to capture parser-recorded
statement spans against the **optimized** MIR's retained HIR identities.
Each `LoweredBody::sourceLocations` row owns its source path/span and exact
block/instruction identity; instruction zero identifies a terminator. These
optional rows are verified and sealed with the lowered contract (current printer
version 24; debug rows were introduced in version 13), survive destruction of
AST/HIR, and are never executable,
ownership, type, or optimization authority. The default contract has no rows.

For native builds see [source-level debugging](build-and-driver.md#source-level-debug-builds).
The [former template and debug emitter](archive/engineering-history.md#frozen-template-and-debug-emission)
documents how the frozen C++ backend presented these locations.

## Backend Contract

Terminal and caller-tracking contracts are sealed declaration facts, also
checked against the embedded MIR. The current lowered-program inspection format
is version 24 and retains both flags and optional source debug locations.
The C++ representation
passes an explicit artifact-local caller-site parameter through supported
tracked signatures and calls. An
untracked caller supplies the verified call-site constant; a tracked caller
forwards its incoming parameter. The backend does not consult source spellings
or recover caller policy from a C++ function name.

The private panic instruction produces a version-two failure record and copies
its bounded text payload before following MIR cleanup. Its successful path is
unreachable; ordinary failure propagation, hosted containment and managed-thread
handoff retain the complete record. The artifact descriptor remains version one,
and the separately preserved runtime version-one interfaces are not silently
reinterpreted as larger records.

`include/gti/backend.h` defines one executable-backend operation:

```cpp
BackendArtifact generate(LoweredProgram program);
```

Backend policy is explicit state of the selected backend. For example,
`CppBackend` receives the requested C++20 or C++23 policy in its constructor.
A backend returns an in-memory `BackendArtifact`; file publication, native
compiler invocation, process handling, and final artifact replacement belong
to the reusable driver.

Native object bytes live in `BackendArtifact::objects`, in link order;
`contents` holds source representations such as LLVM IR, MIR and native
headers. Consumers that explicitly require one compilation unit use
`singleObject()`, which rejects a non-object artifact or any object count
other than one. Native linking consumes the complete ordered object list.
Test harnesses and evidence exporters follow the same contract: an empty
source field is not evidence that native generation failed.

`BackendInput` no longer exists. `CppBackend`, `MirBackend`, and
`NativeHeaderBackend` all verify and consume only `LoweredProgram`.

Callable and failure-boundary adapters transfer their already-owned by-value
arguments into the selected MIR-backed function with native moves; reference
arguments remain references. Internal transport slots are not made const merely
because the source parameter is read-only. This representation glue must not
introduce an extra copy or delegate argument cleanup policy to native C++.

Failure-form functions, methods and lambdas can publish raw-pointer results
through an exact typed out-parameter, just like other passive values. The
result retains its pointee identity and access; a native call from one opaque
handle type to another does not require those types to coincide. Null returns
and forwarded pointer results use the same channel. Failure publishes no result
and follows the caller's verified cleanup edge. This does not extend the native
ABI or permit converting between distinct opaque handle types.

### Raw Address Representation

LLVM reference formation from a raw class field uses the verified typed raw
projection chain and the borrow instruction's exact source loan. Shared and
mutable bindings preserve their checked access; the native reference points at
the selected field, including nested fields and fixed-array elements. Forming
the reference does not copy its enclosing object or remove the source-level
lexical `unsafe` requirement.

An `AddressOf` result with no uses in the verified body's use table needs no
SSA storage. The C++ backend still evaluates its address expression and emits
every checked projection and failure successor in MIR order, but discards the
result rather than assigning it to a fabricated carrier. Nested native-array
indexing uses this rule: later element places already contain the complete
projection path, so an unused C row address must not be stored as a pointer to
an ordinary GTI `std::array`. This is a representation-only repair, not dead
instruction removal or a native-array cast. Used address values retain their
existing typed storage, and checked element borrows retain their loans.

Ordinary GTI raw-pointer values use an artifact-private union
`raw_address<T>` with one live native `T*` member. Its implicit union
copy/move operations copy the object representation, rather than evaluating
that member ([C++ union copy construction](https://eel.is/c++draft/class.copy.ctor#16)).
Qualification, erasure/restoration, native-field capture and assignment use
reference-based byte transfer; equality reads address bits by byte copy.
These operations remain inert after a pointee expires. Native pointer values
are evaluated only for verified unsafe access/arithmetic or an explicit
foreign boundary, as a typed load of the live `T*` member. An integer round
trip through the address bits would hide that pointer's provenance and type
from native alias analysis; it kept a checked element loop over a source
sequence from vectorizing. Optional provenance auditing does not make lifetime proof
mandatory for unsafe code. Passing one runtime test is not the justification
for representation-preserving transport.

Verified raw access/arithmetic and native-call boundaries recover a native
pointer. The carrier does not add source integer conversions, lifetime checks,
ownership, or aliasing permission. The supported representation requires a
flat 64-bit little-endian object-pointer ABI with all-zero null representation
on the supported hosted arm64/x86_64 targets. Architecture, size and alignment
guards reject other native compilation profiles; capability-pointer targets
are explicitly rejected. Equal pointer/integer size alone is not the authority
for treating arbitrary C++ pointer representations as integer addresses.

Native declarations, callbacks and C-compatible fields retain native pointer
types. Addressing an ordinary pointer carrier addresses its actual native
member, so a nested raw address can be stored, forwarded, returned and passed
to C without contextual out-parameter staging. Repeated addresses retain real
slot identity and writes are immediately visible through all aliases.
Foreign retention is permitted only while the unsafe caller maintains the
slot's lifetime and access contract.

Ordinary fixed arrays of raw pointers use a private union around a real
`std::array<T*, N>`. This provides actual adjacent pointer objects for C/GTI
raw indexing and arithmetic; adjacent members of separate carrier unions
would not constitute one native pointer array. Union transport preserves bytes
for the whole array without evaluating possibly expired elements. MIR still
owns source bounds checks, place identity and array initialization/cleanup.
A checked reference to a raw pointer names a `raw_address<T>` slot. Semantics
rejects one to a native `T*` slot (a fixed pointer-array element or a native
record or union field), so the backend never aliases a native `T*` as a
`raw_address<T>&`.

Failure-free passive C-compatible call results share one consumer proof for
bare assignment, a single enum payload field, discard, and unchanged return.
The exact record/type/signature
must agree, no result cleanup obligation may be invented, and return permits
only the existing passive cleanup tail. A return writes caller-provided result
storage at its Call; discard still executes the foreign call. Assignment and
discard use byte-preserving representation transfer rather than native
memberwise pointer reads. Neither source default construction nor owning-result
transport is inferred from this passive representation rule.
The payload consumer additionally proves the exact typed alternative/field,
sole SSA use without value-rooted storage, and producer dominance/order. The
call executes into its passive representation at its original MIR position;
later payload operands cannot reorder it. Missing or duplicated uses, changed
tags/types, and newly fallible payload publication fail representation admission.

A consuming payload extraction, a `Move` of a switch-owned subject binding,
spells its field as an rvalue at the binding's construction. The extraction
that carries the subject's `TransferOut` then ends the drained enum's C++
lifetime without GTI cleanup; its moved-from fields are already disarmed. MIR's
operand kind and lifecycle event select both spellings; the backend does not
infer consumption from the subject's representation.

A cleanup-free value whose folded traits forbid copying, such as a payload enum
whose alternative holds a move-only class without a destructor, has no lifetime
slot: it lives in a plain local. When MIR records exactly one executable use of
that SSA value, the use consumes it, and the backend spells the local as an
rvalue there. The use may be a by-value call stage, the invocation operand that
receives the stage, an aggregate element, a store, a join argument or a
failure-form result publication. A plain `return` of a local of the result type
keeps the plain spelling, which C++ already moves and may elide. With more than
one use the local keeps its plain spelling, which the native compiler rejects
rather than copying. The rule comes from MIR's value traits and use list, not
from the representation, and copyable passive values keep their copy spelling.

An observing switch whose subject is an enum held by a fixed-array element
read-borrows that element in place. The element may belong to a local, a
global or an array field, possibly through nested arrays, or the enum may be a
field of an element at a constant index. MIR first finishes the element's
checked selection at an `AddressOf` whose `Invoke` reports the bound, and
program verification requires the check of every index in the subject place
to dominate the switch. The backend spells the discriminant, every borrowed
payload binding and every copied payload field over that one element
subscription, without copying the enum or checking the index again. Admission
and the text step accept these places through one shared predicate. A field
of an element at a runtime index, as in `records[i].state`, is spelled once
MIR has checked that element's selection at its own `AddressOf`, which program
verification requires to dominate every access through the field.

The same predicate admits any read or store of a field below fixed-array
elements, such as `points[i].x` or `cells[i][j].start.y`, when every index is
a compile-time in-bounds constant or a run-time index whose checked selection
MIR completed at an `AddressOf` over the place prefix ending at that index.
The text spells plain subscripts and the field chain without a second check;
removing the checked selection refuses the body.

Ordinary field chains projected from a checked class-payload extraction share
that extraction's address. Admission checks every typed field projection;
local declaration planning and operand emission use the same view predicate.
No field gets a second default-constructed object, even when its class has a
default constructor: that would invent construction, state and cleanup absent
from MIR. Nested fields and non-default-constructible owning fields follow the
same rule.

Results from consuming source members use the ordinary owning-call result
staging and replacement proof. The exact `Once` receiver must resolve to its
selected consuming member and materialized receiver place. Receiver cleanup
remains at the recorded full-expression/failure Drop; it is not an argument
transfer at Call. A class receiver moved out of a place without a Value
obligation of its own, that is a cleanup-free class, is the exception. MIR
stages it as a prepared parameter on a mutable temporary: the receiver's
`MoveValue` CallInput activates that obligation and the Call transfers it to
the callee, exactly like an owning argument's. The receiver proof names the
prepared slot as the consumed object, whatever the access of the moved-from
binding, and the call spells the moved source in its place as it does for a
staged by-value argument. When a later argument can fail, as in
`std::move(maker).make(1 / d)`, MIR's failure edge drops that prepared
obligation. The receiver then occupies its prepared lifetime slot from the
stage onward, like a by-value argument before a fallible one: the call
consumes `std::move(<slot>)` and retires the slot, and the failure edge
destroys the still-engaged slot once, without running the member. The receiver
proof (`preparedReceiverStage`) admits exactly those failure-cleanup Drops as
the slot's other users, so each result proof below covers this form unchanged.
The value-rooted result slot of a discarded,
replacing or field-read result already counts every prepared input. Other
result proofs that count prepared argument transfers count this handoff too
where their schedule admits it: the returned-result slot and
the conditional temporary of a result made in a conditional arm or
short-circuit operand, whether a failure-free or checked call constructs it
there for field views or publishes it into a conditional join. Forwarding a
cleanup-free result unchanged to the Return, as direct placement into the
caller's storage does, does not admit it; such a call keeps its staged result
slot. Only a successful result activates the replacement stage, so
receiver failure cannot overwrite the old destination, and failed replacement
cleanup destroys the unpublished result without committing it.

A construction whose only use is the Return publishes inline at the Return
unless the failure form can fail in between. When an Invoke or a
defined-failure source lies on a path from the construction to that Return,
as fallible scope-exit destructors do after a failure-free `expected`
construction (RT-12), the failure form builds the result in the out-parameter
at its MIR position, as it does for a result with a `ReturnResult`
obligation. Its staged inputs are then consumed where MIR consumes them, so a
later failure finds no input slot still live; a result with no obligation is
passive and needs no cleanup on that path.

A member or closure receiver moved out of a named binding materializes at its
`Move`: the backend constructs the receiver's lifetime slot from the binding
there, and the Receiver `MoveValue` input and the call only alias that slot.
Local declaration planning gives neither SSA identity storage of its own. The
receiver stage is not a copy stage. A consuming member is invoked on the slot
as an rvalue; a selected read-only or mutable fallback is invoked on it as an
lvalue. When the full expression has no internal merge, the slot is the moved
value's own Value-rooted place. Inside one arm of a conditional expression or a
short-circuit operand, MIR instead names as the Move's destination the hidden
temporary that carries the
receiver's full-expression obligation through the merge, and the Drops after
the merge are conditional on the arm that ran. That temporary is the receiver's
slot only when the Move activates its unique Value obligation, the input and
invocation identities match exactly, nothing else writes or reads it, and only
Drops of that obligation end it, at least one of them on the ordinary path. A
conditional Drop destroys the slot only if its arm constructed it. A failing
receiver destructor leaves the published result and the remaining cleanup to
MIR's failure edge.

Pointer-bearing passive C-compatible records use byte-preserving construction
and assignment internally. Verified source calls snapshot value arguments
before passing them by internal reference; result publication uses a typed
output channel. These are representation choices, not new source borrows or
failure edges. External C signatures remain unchanged and retain their unsafe
caller obligations. Retained generic signatures use their exact MIR instances
to select the corresponding transport; they must not revert a concrete native
record to an ordinary C++ by-value copy merely because its projected spelling
is a type parameter.

For a retained nonvirtual class member, a class-bound type parameter (or fixed
array of it) selects the internal reference transport through the same private
byte-transport trait as its field representation. This does not interfere with
function-template argument deduction. Class-owned packs apply the same choice
per element; checked-reference elements retain their exact access-qualified
reference type and do not instantiate the object-pointer trait on a reference.
Ordinary versus native-record result
families have constrained signatures; each emitted body still comes from an
exact MIR instance group whose projected bodies agree. The status-returning
failure channel remains separate from this result representation.

A retained class-bound virtual result uses one coherent result-channel
convention across its resolved virtual-slot family. The representation query
follows lowered virtual-root identities, including nongeneric overrides of a
generic base. An explicit internal output parameter is present throughout the
family: native-record results return `void` and publish bytes to that parameter;
ordinary scalar and owning results retain their original return and cleanup
convention, passing `nullptr` for the unused channel. Calls take this choice
from the sealed representation snapshot; they do not rely on C++ default
arguments, including when a generic parameter pack becomes concrete. The C++
return spelling is conditional only while the owner type is
symbolic. Virtual methods therefore need no constrained overloads or native
by-value fallback. Verified concrete MIR still selects every emitted body;
the extra parameter is backend calling-convention glue, not a source argument
or new failure edge.

Generated field, capture and container representations preserve the same
property without changing MIR's active-alternative or cleanup schedule. The
native-record container matrix covers payload-enum alternatives, native arrays,
owning alternatives, captures and generic relays at C++20/C++23 O0/O1/O3,
disabled elision and ASan/UBSan. The broad completion and installed evidence is
recorded in [verification](verification.md#low-level-memory-phase-1).
Unsupported representation families must fail closed, never silently fall back
to memberwise expired-pointer copying. The ordinary address carrier alone does
not discharge those composite transport requirements.

The address representation guarantee is distinct from the unsafe obligation to
pass a valid pointer to a callee that accesses it. The optional raw auditor can
prove inert transport through direct/lambda targets and bounded virtual
families; an owning erased interface whose generic target set is unknown can
remain incomplete even when one initializer looks inert. Warn reports that
uncertainty without blocking compilation; Strict promotes audit findings to
errors. The default Off policy requires no such interprocedural raw-validity
proof. Native ABI tests use live payloads, and explicit audit negatives cover
expired payloads. Improving erased-target auditing requires general effect/
target tracking through ownership, replacement and cloning, not a backend or
public-library-name permission. Mandatory checked loans, type/access rules and
unsafe caller obligations apply in every audit mode.

## Lowered Program Construction

`LoweredProgramBuilder` is the only frontend-aware construction boundary. The
reusable driver invokes it exactly once after semantic analysis, HIR lowering,
MIR lowering, MIR verification, and optimization. Construction checks:

- the selected target and analyzed-program seal;
- semantic/HIR program-initialization and hosted-entry plans;
- source and optimized MIR validity, failure metadata, and exact optimization
  coherence;
- complete MIR body identity and role coverage;
- active declaration order, parent structure, and resolved payloads;
- exact symbol and concrete class/function/constructor/destructor/lambda
  instance inventories; and
- the complete generated-item graph, roots, dependencies, and deterministic
  order.

Only a successful build publishes a `LoweredProgram`. Source MIR and optimizer
records remain construction evidence and are not retained in the consumer
contract. A verified lowered program is sufficient evidence for a backend; no
backend reconstructs frontend coherence.

Construction and consumption are intentionally separated. The consumer header
`include/gti/lowered_program.h` includes no AST, semantic, HIR, optimizer, or
builder declaration. `include/gti/lowered_program_builder.h` forward-declares
the upstream representations needed only to construct the value.

The implementation follows the same ownership boundary. `lowered_program.cpp`
owns immutable lookup and enumeration, `lowered_program_builder.cpp` is the
only frontend-aware conversion unit, `lowered_program_closure.cpp` derives the
deterministic body/generated-item closure shared by construction and checking,
and `lowered_program_verifier.cpp` consumes only the completed lowered value,
MIR verification, and failure metadata. A repository boundary test rejects any
AST, HIR, semantic-model, or builder dependency in the model, closure, or
verifier units.

`LoweredProgram` is value-owned and pointer-free. Its fields are private, its
public views are const, and its identities are stable within the value. It
contains:

- target-resolved backend-neutral target and layout facts;
- verified optimized MIR, scalar block parameters/edge arguments, per-instance
  effects, and canonical failure metadata;
- every body identity, role, definition kind, source span, and generated-item
  requirement;
- a flat active declaration tree preserving source order, namespace nesting,
  semantic identity, and resolved declaration payloads;
- resolved symbols, signatures, linkage, generic requirements, storage,
  lifecycle, inheritance, enum, union, C ABI, and borrow facts;
- concrete class, function, constructor, destructor, and lambda instances with
  exact type/value substitutions and source provenance; and
- exhaustive generated-item identities, payloads, roots, and dependencies.

Generic requirement leaves have explicit `Concept`, `Member`, `Expression`,
or `Predicate` kinds. A concept keeps its declaration identity; an exact member
keeps its actual name and receiver-access facts. A general expression instead
owns ordered synthetic-parameter types, its exact owned result type and any
explicit expression type arguments, with a checked result index separating
those groups. Predicate leaves retain their resolved type arguments and source
provenance, not a fabricated member name. These are static declaration facts:
the lowered value contains no source expression or AST pointer, and a backend
must not evaluate predicates or reconstruct expression validity. Semantics
checks admissibility and concrete instantiation before this boundary.

`verifyLoweredProgram` rejects missing, duplicate, stale, reordered, unrooted,
or cyclic records and, in validation mode, an invalid construction seal.
`LoweredProgramPrinter` provides deterministic full text for comparison and
independent tooling.

The construction seal is a compiler self-check, not a cost of every compile.
Only the builder can change a `LoweredProgram`, so a stale seal can come only
from a test forgery, memory corruption or a future mutation path. It hashes the
complete inspection print, so it covers every printed field without a second
handwritten inventory. Validation mode is enabled when `GTI_COMPILER_VALIDATION`
is set to a nonempty value other than `0`, or by
`setLoweredProgramSealValidation`; every build-tree CTest test sets it, and
tests that forge lowered programs enable it explicitly. In validation mode the
builder seals the value only after every inventory check passes, never
re-checking a seal it has just computed, and each consumer verifies the seal
once; an unsealed program is rejected. Outside validation mode neither prints
the program. Each consumer verifies the complete inventory once in either
mode, and verifies the optimized MIR itself only in validation mode: the
frontend verified the MIR it was built from. `verifiedLoweredProgram` returns a
`VerifiedLoweredProgram`, owning evidence about that exact immutable value.
A seal match alone is insufficient: the deterministic inspection print is not
an exhaustive serialization of every verified invariant. For example, changing
the independent program kind without its embedding plan must be rejected even
if the print is unchanged. The C++, MIR, and native-header backends all use
this admission boundary. `CppBackend` hands the
evidence to the emitter, emission planner, and representation snapshot, so no
stage checks again. The `LoweredProgram` overloads of those stages still check
first, so a direct or test caller cannot bypass rejection. `verifyLoweredProgram`
is also available for independent tooling and tests. The historical PR #176 audit
therefore retains streamed hashing and shared evidence, but rejects its
seal-only admission shortcut.

Evidence owns a const snapshot, shared between consumer stages. Acquiring it
copies an lvalue program or moves an rvalue program. `Backend::generate`
accepts a value, and the driver moves its finished program into this boundary;
C++ emission moves that value into the proof without another full-program
copy. Callers that need to retain their input can still pass an lvalue. Later
assignment, movement or destruction of the caller's original value cannot
detach the proof from the checked contents. Merely holding a const pointer to
a caller-owned program would not establish this, because `LoweredProgram`
itself remains an assignable value.

The seal is a 64-bit hash of the deterministic print. Both printers write to a
stream, and the seal hashes the text as it arrives, eight bytes at a time,
without materializing it; a large program's print is around 100 MB. Seals
are compared only with seals of the same compiler, so the hash is not a stable
external format.

Lookups by class, function, constructor, storage, symbol, enum, or generic
parameter identity use row hints built at construction. A hint is used only
after its row is confirmed to still carry that identity; otherwise the lookup
scans, so mutated test values keep their exact behavior. The hints are derived
data and are not part of the printed contract.

Several C++ representation facts depend on the whole program rather than on
the type being spelled:

- the closure of classes that keep a native template representation;
- whether any lexical closure forces the shared template carrier;
- whether a class supports direct representation, which depends on its
  member rows;
- the conditional class-return arms of a MIR body.

`CppRepresentationScope` is opened by the emission planner and the
representation snapshot once they hold verification evidence. While it is
open on a thread, queries about that exact program compute each such fact
once. A nested stage of the same consumer reuses the open scope. Queries about
any other value, and every query outside a scope, compute the same answers
directly.

The LLVM backend applies the same rule to its inline hierarchy-storage query.
`native_llvm::HierarchyStorageScope` is opened by `LlvmBackend::generate` for
admission, lowering and emission, and by `planLlvmAdmission` when it runs
alone. While it is open, each type's complete outcome for that exact program is
computed once as `Contains`, `Passive`, `Excludes`, or `Unknown` with its
original reason. `classifyHierarchyStorage` returns that outcome without
throwing an unsupported error. `containsHierarchyStorage` counts passive
hierarchies while `needsHierarchyTransfer` counts only those requiring special
transport. Both wrappers reject unknown storage with the original reason.
Admission's dispatch-witness query,
fresh aggregate candidate query, and thread inline-storage predicate consume
the outcome directly; layout, relocation and cleanup preflight catches remain
because those operations can reject independently of hierarchy classification.
The recursive visitor preserves field/base order and stops at the same first
unknown, even after a sibling proves that hierarchy storage is present.
Validation mode recomputes cached outcomes and reports a compiler-integrity
failure on disagreement. Only a finished
top-level query is recorded, because its outcome depends on the type's whole
reachable storage graph and never on another query's path.

Each admission plan builds one read-only `AdmissionTypeIndex` after obtaining
its sealed program. Native-value, dispatch and inventory queries share it; no
index survives the plan or observes mutable MIR. Structural hashes only choose
buckets: complete `SemanticType` equality decides every lookup. Class matches
retain all duplicates in original order so each consumer keeps its previous
unique/first/any-match rule. Payload and integral enums retain their existing
first-match lookup rule. Mutex composition uses the same class and payload
enum index throughout its recursive walk. It rejects duplicate class rows and
checks an exact mutex capability against the unique row it already found. Each
caller supplies its own leaf predicate, including its active pointee path.
The walk runs only for a type that can reach mutex storage or a lock token. The
index settles that once per type (`mayHoldMutex`), in linear time and over
cycles, along a superset of the walk's edges, so a negative answer is exact.
Validation mode always runs the walk and checks a negative answer against it. It
also compares every indexed answer,
including absence, with the original linear scans and reports an internal
compiler error naming the query and type on disagreement. Indexing changes
neither containment-path checks nor coverage ordering or occurrence counts.

Native-value queries memoize only whole answers, separately for dispatch and
inventory because their pointee predicates differ. Dispatch memoization starts
after construction has finished all body and operation facts. Reentrant queries
and queries under an active pointee/mutex path run uncached; their answers can
depend on that path even when the native-value walk starts fresh containment
sets. Each ordinary whole query keeps its original inline/owner cycle checks.
The target and sealed program remain fixed for the table's entire lifetime.

Inventory type and cleanup walks retain the exact ordered sequence of coverage
additions, including repeats and each addition's required/executable context.
Keys use complete type/recipe equality and the incoming context; type keys also
distinguish concrete-pack metadata. Replay applies the current body's source,
block and instruction as the witness, so sharing a sequence across bodies does
not share their first-use locations. No sequence is deduplicated before replay.
Validation mode recomputes every memo hit; walk recomputation bypasses nested
walk memos and compares all recorded additions before publishing occurrences.
Disagreement throws a compiler-integrity error naming the query and root type.
Failed computations never populate a memo table.

Coverage-use lookup hashes the static coverage-entry and shape identities,
body identity, and required/executable bits. It never iterates that table to
publish uses: a separate vector preserves first insertion order and the first
source witness, and every addition increments its occurrence count. Validation
mode also runs the previous string-keyed map operation and compares both its
index and first-insertion result. A mismatch is a compiler-integrity failure;
ordinary builds allocate no string-keyed oracle. The static entry table has one
stable object per family/name pair, independently checked by the unit suite.

Admission time traces separate `llvm-admission`, `llvm-admission-closure`,
`llvm-admission-dispatch-proofs` and `llvm-admission-inventory`. Under
`GTI_COMPILER_VALIDATION`, the plan also retains query counters: hierarchy
queries/hits/rejections, native-value queries/memo hits, and type/cleanup
walks/replays. Hierarchy counters belong to the immutable program's scope;
a plan takes a delta so enclosing backend scopes do not contribute old work.
The counters are observational and absent in ordinary compilation.

`printLlvmAdmissionPlan` emits an ordered inspection containing closure kind,
required bodies, all coverage uses (including source, body/block/instruction,
required/executable flags, shape and occurrence count), first unsupported use
and limitation. It preserves exact identities and excludes counters and timings.
`gti-test --llvm-admission-evidence` retains this dump alongside LLVM IR and
object bytes for RFC 0007 equivalence comparisons; it is not a persistent
admission certificate or an executable cache key.

## Generated Items

Every generated family has a target-independent contract:

| Family | Lowered authority |
| --- | --- |
| Program initialization | exact `Module/0` source, executable-initialization condition, and hosted-entry dependency |
| Hosted entry | exact entry body, startup contract, initialization dependency, and body root |
| Structural operator adapter | exact function/operator payload and declaration root |
| Callable adapter | exact function/capability payload and declaration root |
| Lifecycle cleanup | exact class/destructor instance, ordinary or concrete-specialization form, failure policy, and destructor root |
| Native interop adapter | exact callback target, signature, source-body roots, order, and containment policy |
| Thread task adapter | exact task and `void` or owned result type, spawn body/instruction, once-invocation contract, result take-or-abandon ownership, synchronization identity, and worker containment firewalls |
| Concrete-instance adapter | exact generic function/constructor declaration, concrete owner/body, failure effect, and declaration root |

Ordinary C/runtime declarations and boundary shells are resolved linkage and
ABI declaration/body rows, not a second generated-wrapper family. Native
callbacks are the generated native interoperability case.

An executable `Module/0` initializer does not imply that a hosted entry exists.
When one is present, its verified startup body calls `Module/0` exactly once
and the hosted-entry item depends on the program-initialization item. A
translation unit without `main` instead has no hosted-startup body call; the
C++ representation invokes the same verified module body through one private
static initialization guard. Data-only namespace storage needs neither route.
The program-plan verifier checks the hosted call only when a hosted startup is
present and never invents an entry to satisfy the C++ representation.

Integral-enumerator MIR places designate stable read-only storage. The C++
storage row uses a private constant variable template keyed by source symbol
identity, preserving returned loans across generated native statements. A
native C++ enumerator expression alone would materialize a temporary and
leave such a loan dangling. LLVM likewise creates constant storage per symbol.

When the selected executable `Module/0` route must construct cleanup-free
owning program storage at runtime, its copied C++ storage row records a
lifetime-slot representation. This currently covers class values and concrete
fixed arrays — including nested multidimensional chains — whose leaf element
is a class and whose MIR aggregate schedule proves ordered element
construction, rollback, transfer, and publication. A nested element is itself
an owning aggregate: it constructs its own value-rooted slot and the
enclosing aggregate moves from it in operand order. Global and static
declarations, the module construction carrier, and later symbol-rooted reads
or writes all consume that same row. An access first exposes the engaged value
and then follows the exact index or field projection rows; missing slot or
projection facts fail body admission. This is only a target representation of
the existing MIR storage and initialization order. It does not admit
cleanup-owning program storage or make C++ static lifetime rules an execution
authority.

For a local fixed array whose exact leaf class is polymorphic, aggregate
transfer is admitted only when the concrete class is movable by its generated
move, every declared field move is failure-free, every base is an exact
structural base, and no base carries state. Interface bases therefore preserve
the same complete-element proof as a base-less class; state-bearing bases,
custom moves, abstract classes, and unions remain outside this vocabulary. A
source destructor uses the verified fixed-array drop schedule only under the
same base/field restrictions, preserving per-element construction rollback and
reverse destruction rather than relying on native array lifetime.

Backends choose helper names, monomorphization mechanics, ABI spelling, and
target syntax. They cannot rediscover whether an item exists from source
declarations or HIR use sites.

For a MIR polymorphic unique-owner cleanup leaf, C++ uses a private virtual
status-returning hook. Successful typed allocation binds the exact allocated
MIR class instance's complete cleanup recipe before publishing its owner;
upcasting preserves that selection. Each represented polymorphic class
subobject carries a function-pointer cleanup binding. This metadata belongs to
the allocation identity, not the GTI value: native copy/move construction starts
unbound, while assignment preserves the destination binding. The allocation
path binds newly constructed complete objects, including the default-constructor
allocation helper as well as explicit MIR constructor allocation. Static base/field destruction
continues to use the statically selected MIR recipe. The dynamic recipe drains
remaining cleanup after a first failure and retains both failure records when
cleanup fails during unwinding; native destruction does not choose that policy.

## C++ Backend

<a id="defined-failure"></a>
The [frozen emitter reference](archive/cpp-backend.md#defined-failure) preserves the earlier
representation, ABI, and failure implementation. Production work follows
[LLVM admission](#llvm-coverage-and-admission) and the verified handoff above.

## LLVM module identities and borrowed storage

LLVM represents declarations with identical qualified names in different
modules by their distinct identities. A temporary derived object holding
borrowed state retains its physical-shell `CallArgument` loan on the fresh
full-expression slot. The Stored group records provenance for external owners
without a separate runtime representation.

`TextViewNarrow` takes a mutable `std::string_view` reference and two `uint64_t`
counts. Its unsafe `PointerArithmetic` contract leaves the extent proof to the
caller. LLVM advances the address by the offset, stores the count, and retains
the owner loan. An empty view permits offset zero even at a null address.

The checked overflow fixtures under `tests/ui/runtime/checked_overflow/` and
their slow-tier counterparts compare LLVM behavior against exact arithmetic.

## Native Infallible Embedding

The LLVM embedding profile consumes the verified `LoweredEmbeddingPlan` and
roots reachability at its selected functions plus the module initializer. The
complete required closure must be infallible, source-defined and free of native
unwind dependencies. Fallible bodies, native imports/indirect calls, callback
adapters, thread-local state and retained cleanup-owning globals reject before
object publication. An unused fallible function is not an executable root.
This is a structural profile, not a list of recognized public function names.

Generated C wrappers use the ordinary target C classifier for incoming values
and the central private GTI ABI for exact source calls. Results publish only
after successful invocation. Scalar, passive-record, fixed-array record-field,
HFA and one-level record/opaque-pointer transport reuse native ABI and header
projection. The same projection creates canonical structural signature bytes;
SHA-256 signature identities, canonical export order, emitted closure/codegen
policy and the pinned failure artifact identity form the module descriptor
identity. Infallible body changes therefore change module identity even when
failure-site metadata is unchanged. No source function ID
or private LLVM structure name enters the signature identity.

`gti/embedding.h` contains ADR 026's versioned public records and lifecycle
prototypes. Generated create code validates the host request, reserves the
image-local context, runs verified module initialization and then publishes the
context. The narrow runtime guard allocates no memory and invokes no user code
while holding its atomic flag. It enforces one live context, creating-thread
entry, recursive-entry exclusion and inactive rejection. Generated wrappers
check required output pointers before invocation and preserve failure outputs
on all currently supported returns. Descriptor storage is immutable and
image-owned; destruction precedes unload, and full unload/reload resets module
storage. GTI implementation symbols are internal, not exported ABI.

The registered `runtime_embedding_context` and `llvm_embedding_execution`
oracles cover lifecycle and real dynamic C17/C++20/C++23 host execution. This
execution provider binds its exact library/export `ProgramRequest` into the
schema-2 evidence manifest and its case-context setup. The coverage probe uses
that request when producing admission witnesses; executable defaults or changed
export lists are not interchangeable evidence. Mutation controls reject omitted
and changed requests while preserving execution-profile and source identities.
The ordinary project workflow carries an optional matched header/export
companion on the backend artifact; it does not re-run frontend analysis or
choose another backend. See [project publication](build-and-driver.md).
Installed-toolchain acceptance and fallible embedding remain separate
prerequisites. In particular, the public ABI-v1
failure record, observer ordering, cleanup completion and retained-state poison
decision require the coordinator's C04 contract, including how newer failure
records project into that public ABI. No adapter signature or private worker
failure channel is selected here. Native exceptions must not unwind through
LLVM frames; outbound native dependencies remain rejected by this profile
until their reviewed firewall is available.

## Native Header Backend

`NativeHeaderBackend` derives public records, opaque handles, callback aliases,
external signatures, namespace scopes, field names, and target-resolved record
layouts from lowered declarations and symbols. It has no frontend collector.
Malformed lowered values are rejected before header emission. A C-linkage
function's lowered `externalSymbol` is authoritative even when its GTI source
name differs through `[[link_name]]`; emitted prototypes and MIR call targets
use the external symbol, while source lookup has already completed in the
frontend.

## Boundary Enforcement

The architecture is guarded by four direct forms of evidence in addition to
the normal compiler/runtime matrices:

- an independent translation unit includes only `lowered_program.h`, verifies
  the value, inventories every top-level table and generated family, and prints
  it deterministically;
- verifier and backend mutation tests reject missing, duplicate, stale,
  reordered, unrooted, cyclic, and seal-invalid values;
- a complete shipped-example census records declaration, body, generated-item,
  and per-family counts; and
- a structural source gate rejects frontend includes, frontend representation
  identifiers, old `BackendInput` signatures, and builder leakage in production
  backend files.

See [`verification.md`](verification.md) for the broader C++20/C++23, installed
toolchain, standard-library, FFI, runtime, and LSP matrices.

## Driver Handoff

The reusable driver owns construction order, backend selection, atomic artifact
publication, native compilation, GTI-facing translation of native diagnostics,
and output publication. Backend code must not assume a command-line working
directory or write final artifacts directly. Runtime and standard-library
locations come from the driver/toolchain installation contract.

## Native LLVM Backend Foundation

`LlvmBackend` is an independent sibling of `CppBackend`. It receives
`LoweredProgram` plus GTI-owned LLVM code-generation policy, verifies the
sealed value, checks the selected target, and builds an immutable admission plan before LLVM initialization. Pending
requirements report `GTI-B0003` with their exact pending family. Native target
and assembly-printer initialization remains backend-owned and idempotent.
The admitted scalar, places/text and class/lifecycle profiles below emit real native objects;
unsupported shapes never fall back to C++ or a dummy program.

The public backend header has no LLVM include or type. LLVM context, target
registry, triple, and initialization APIs are confined to the private
`src/compiler/llvm/` implementation. The dedicated `gti_llvm_backend` library owns
the `Core`/`nativecodegen`/`Passes` component roots; `gti_compiler` retains the narrow
support-library surface from ADR 006. Source and link-graph gates reject
frontend, optimizer-private, C++ representation, and unowned LLVM component
dependencies.

On Linux, static LLVM component symbols are localized at the final ELF link,
including for installed static-library consumers. A distribution's `libclang`
may load its own shared `libLLVM`; exposing GTI's static LLVM registries to that
DSO causes symbol interposition, duplicate initialization and shutdown
corruption. Only the named LLVM archives are isolated (`--exclude-libs`), not
GTI/runtime/native API symbols. This neither adds a monolithic LLVM dependency
nor changes the opaque libclang C API boundary. macOS uses its existing
two-level linkage and does not receive the ELF option.

Backend selection is immutable `CompilationRequest` policy. The generic
`compileToSelectedBackend` entry follows the same frontend, optimized-MIR,
lowered construction, verification, diagnostic, and progress path as
`compileToCpp`. Direct CLI compilation exposes `--backend cpp|llvm`; omitting it
selects the target's default. The C++-only `--std` and `--keep-cpp` options
select C++ when no backend is named and cannot be combined with an explicit LLVM
selection.

`BackendArtifactKind::Object` is the neutral native handoff. Object
contents remain opaque bytes; the driver, not the backend, owns atomic
publication, runtime/native inputs, linking, caches, diagnostics, and final
executable publication. A dedicated `NativeLinkRequest` composes an object
artifact with declared native objects, ordered link inputs, and the GTI runtime
without applying C++ standard, preprocessing, strict-floating-point, or source
optimization flags. Project builds cache object artifacts under their own
schema-v5 identity, described in
[the project cache](build-and-driver.md#whole-program-project-cache); direct
requests remain uncached. LLVM returns this artifact kind for admitted
programs. `defaultBackend(TargetInfo)` names the
backend a request gets when none is selected: LLVM for macOS arm64 and C++ for
every other target.

LLVM lowering preserves this boundary. It must not link
frontend representations, receive source MIR or optimizer tables, parse
generated C++, depend on C++ spelling helpers, or treat HIR as executable
authority. If a backend-neutral fact is missing, the compiler extends and
verifies `LoweredProgram`; the backend may not recover that fact from an
upstream phase or native behavior.

Compatibility with the deleted multi-representation route is not a project
constraint. A new backend is an independent client of the lowered contract,
not another branch in the C++ emitter.

See [ADR 031](../decisions/031-native-llvm-backend-foundation.md) for the
dependency, initialization, packaging, status, and first-lowering decision.
The [archived contracts](../plans/archive/implementation-sequence.md#shared-cross-milestone-contracts)
record how the implementation evolved. Current execution profiles follow the
verified lowering and admission rules below.

### Procedural host libraries

[RFC 0020 Phase 2](https://github.com/lang-gti-official/rfcs/blob/e09676d4a943b7ae6ac02704708c2d05c4754fc4/rfcs/0020-aot-macro-libraries.md)
provides an internal scalar execution path. `ProceduralLowering` retains one
[verified unit](semantic-analysis.md#verified-procedural-host-units), checks
that an explicit helper root is reachable from the macro and closes its
static calls across all blocks before LLVM initialization. The entry accepts
and returns `int`. Dependencies may use signed 32-bit integers and booleans.
The profile rejects indirect, recursive, incomplete or runtime dependencies,
nonlocal storage, capabilities, loans and active drops. Static call paths have
at most 64 frames. An unrelated declaration cannot become a host export.

Each LLVM session owns either the application seal or that procedural plan.
Both expose immutable MIR to the same body, place, scalar, call and lifecycle
lowering. The host path declares exactly the selected functions, keeps
their definitions internal, and skips application storage and startup.
It uses the host PIC target machine, verifies IR before and after the shared
module pipeline, and emits one object. Application target facts remain in
the producer. Application admission still requires procedural operations
to be absent.

For this profile every call returns a success bit and takes a result address
and a request address. A source-infallible call can still exhaust its budget.
`ProceduralFrame` emits checks at entry, each exact argument, each instruction
and each normal terminator. A refused argument charge leaves the count
unchanged. A refused dispatch counts the attempted step. The production
checked branches write the authorized site and outcome into the request and
use MIR propagation edges without charging unwinding. The caller trace is
retained on failure. Scalar lifecycle markers use the normal schedule.
No destructor execution is admitted in this phase.

`ProceduralLibrary` accepts only a compiler-emitted object. The object
symbol check allows one versioned producer-and-root entry and no undefined
symbols. The driver links it in a private temporary directory with a fixed
host command and an empty environment, so variables such as `SDKROOT` and
`LD_RUN_PATH` cannot change an image. Darwin requires the system umbrella even with no imports.
Emission therefore admits only operations every supported target expands
inline: integer arithmetic to 64 bits, fixed-size copies and float conversions
whose range check compares the value itself. A copy below 256 bytes is made
`memcpy.inline`. Larger copies, copies between places that may overlap, zero
fills and whole objects that are loaded only to be stored run in one internal
loop, so the code and the time to compile it do not grow with an object's size.
`llvm.trunc`, `frem` and wide division are library calls on some target, so
they are refused on every host.
Before loading, the worker checks the image as the system loader will read
it. A Mach-O image's chained fixups import nothing, and the older dyld-info
form is refused. An ELF image's dynamic and relocation tables are read through
its program headers. They may hold only the host's relative relocations, each
writing an address inside the image to a writable, non-executable segment
outside the dynamic table. There are no needed libraries, PLT, init or fini
tags, flags or packed relocations. Loaded segments ascend and share no page,
none is both writable and executable, the stack is not executable, and only
loaded, dynamic, stack and read-only-after-relocation headers appear. The
symbol, string and hash tables lie in segments nothing writes.
The loader checks the expected identity and version, resolves that one entry
locally and removes the files after loading. Each invocation has fresh
fixed-width storage. The caller validates status, result range, budget,
failure site and call chain against the same unit. The entry checks the
packet size and version. No application flags or manifest inputs participate.

`gti_unit_tests --no-fork --test procedural_host -- <directory> [integers...]`
retains IR, objects and libraries for inspection, compares results, locations
and budgets against the interpreter and reports separate timings. The
controlled in-process harness runs only these admitted helpers.

### Native procedural macro worker

[RFC 0020 Phase 3](https://github.com/lang-gti-official/rfcs/blob/e09676d4a943b7ae6ac02704708c2d05c4754fc4/rfcs/0020-aot-macro-libraries.md#phase-3-run-a-complete-macro-through-the-worker)
added a separate admission route for the verified macro root.
The [Phase 4 implementation](https://github.com/lang-gti-official/rfcs/blob/b064f3ce82478fa39ef90dbc8ec3558c4584b088/rfcs/0020-aot-macro-libraries.md)
is in progress. The version 12 syntax entry accepts both token and source
grammars. The production emitter lowers integer operations, conversions,
branches, direct calls, passive syntax cleanup and text comparisons. Each
syntax call has a service number bound to the verified function, block,
instruction and signature. Helpers can issue the same calls as the root.
The scalar-only entry keeps its original ABI and admission rules.

The syntax profile shares wrapping, saturating and overflow-predicate
operations with application LLVM lowering. A receiver capability on a
statically resolved call can describe consumption of an ordinary value,
including a checked arithmetic result. The verified unit, interpreter and
native profile agree on which of these edges are direct. Null pointers may
be carried and compared. Pointer access requires separate admission.
The internal constant-evaluation query selects the compile-time branch
for macros and the runtime branch for applications.

For scalar locals, address formation returns a worker-local identity for
the live cell. Repeated address formation preserves equality. Reinitializing
a binding or returning from the owning frame retires its identity. A later
frame at the same depth cannot revive it. The worker resolves each raw
access against the active request and scalar type before production LLVM
code loads or stores. Storage callbacks use the reserved service number
zero inside the process. They cannot issue syntax or input edges, and
neither native addresses nor the cell table enter the wire response.

The host profile also admits verified raw borrows and the checked object
take, owned initialization, owned relocation and scalar default-construction
operations. The production LLVM body handles typed movement. A worker service
validates the logical source and destination before the body touches storage.
Taking or destroying a local object retires its pointer identity, while a
fresh address can designate the now vacant slot. A direct assignment or a
checked construction can restore the slot without reviving older pointers.
Fixed-array element pointers preserve their array index and projection work
when borrowed through a helper. Indexed take is explicitly unsupported before
native code reads the element. Indexed relocation checks live operands and an
occupied destination first; a remaining indexed transfer is unsupported. An
indexed destroy retires the containing array, as the current interpreter does;
subsequent reads from any element fail. Construction over a live element fails
with the occupied-slot result, and construction through the retired array fails
without reviving it. Indexed raw borrow, load, store, equality and subtraction
remain admitted. The interpreter rejects indexed take after 21 logical steps
in the tested shape, while the worker rejects it at 19. Budgets around that
boundary distinguish resource exhaustion from explicit unsupported behavior.
Supported indexed destruction and its later read failures retain the same
steps, failure site and diagnostics as the interpreter.

References to region slots retain the slot generation in their checked path.
Projection and helper return paths carry that generation, so later reads fail
after a take, relocation or destruction even if a new object occupies the
same native address. The compiler emits the generation check for reference
reads. The worker keeps these identities within the bounded request and
reports the failure at the original MIR instruction. The interpreter remains
the reference for work charges and failure locations. Phase 4 parity and the
complete Agency and Glazier workload gates are still in progress.

Application code and native macros share the LLVM loop for reverse
array destruction and the switch that retires a payload tag and visits
the active fields. The macro profile accounts for each selected recipe
and receiver projection. A fixed array's summary destructor is never a
second source call.

For unique owners the worker reserves request-local storage before
construction. The interpreter and host check the same constructor field
schedule. A missing schedule fails at constructor entry, before its body
runs. The worker accounts for live aggregate nodes and text bytes, including
changes through mutable borrows. Moves and swaps transfer the allocation
identity. Cleanup visits the live pointee before retiring its allocation.
Retired addresses remain reserved within the bounded request and cannot
alias a later allocation: a small object's memory is kept, and an object of
64 KiB or more has a mapping of its own, whose memory goes back when the object
ends while its address range stays reserved and inaccessible. A failed
constructor or destructor ends the request and discards its private storage
without publishing a result.

A fixed-array element pointer names an array cell and a logical index.
The worker interns these pairs within the request. Equality, subtraction
and movement use the designators. A one-past endpoint can be subtracted
but cannot be read. A load or store checks the cell lifetime, access,
element type and index before forming a native address. Static array
cells survive calls and retire at the request root. This storage protocol
also covers raw indexing without using a host pointer as the GTI index.

For constant byte allocations the worker assigns a fresh region number.
A typed view checks the selected target's element size and alignment and
charges the number of logical slots before reserving host storage. The
worker keeps scalar values and records in typed slots. Live records use
the host layout and alignment. Relocation transfers the slot and retires
the source. Element destruction calls the same verified destructor and
field cleanup sequence as local destruction, before retiring the slot.
Releasing a region with live active elements fails. The worker distinguishes
a valid one-past pointer from a readable slot and checks construction,
access, relocation, destruction and release. Completion rejects surviving
allocations. An earlier failure retains its original site and charges.
Fixed-size aggregate copies in the procedural profile use inline LLVM
memory intrinsics to keep the private image free of external imports.

In the procedural profile, a reference field holds its checked address
followed by the request-local path used to account for the referent.
The ordinary constructor publishes the address through its stored loan.
The accounting code retains the path selected by that same loan across
record copies and moves. Selecting through a reference charges for the
field and resumes at the referent. These extra words are private to
native macro execution and do not affect the application layout.

Read-only erased references retain the original projection, an exact
type identifier from the verified unit and the cost of the live value.
That information follows the same argument, result and stored-field
paths as a typed loan. The native restore checks the type before making
the result available. Equal layout is insufficient.

Floating-point arithmetic uses the application scalar lowering, including
the checked conversion to integers. An unused address selecting an array
element performs the same early bounds check in both engines, without
creating a pointer in the worker. Fixed arrays of scalars and records
retain their concrete length in native layouts and in
the path that a checked loan returns to its caller. Constructing an array
charges its width in bulk, then each omitted default element. Nested default arrays pay these
charges in element order through a native loop. The checked
index must succeed before a loan is published or a write pays for rebuilding
its enclosing arrays. A failed write leaves the old value intact.

A projected write pays for locating its destination, descending through
the aggregate and rebuilding each enclosing record in reverse order.
The worker interns the sequence of enclosing field counts, so a receiver
or loan can carry this information through nested calls and replacement
cleanup. The native code updates the actual field in place. An individual
bulk charge that exceeds the remaining limit consumes none of that charge.

The worker derives syntax using the 26 operations in `std.syntax`.
A text view in emitted code borrows private constant bytes or a stable
worker-local service result. Creating a counted view from owned character
storage charges the entire read, resolves live typed slots and snapshots
the bytes into stable worker storage. Only that verified construction
site can introduce a byte payload. A byte string grants no syntax or
filesystem authority. The parent checks the count, budget and typed
result on the query prefix and on final publication. Other text arguments
refer to a producer literal or a preceding result. A narrowed view retains its
original backing. Before emitting the pointer offset, the procedural path
checks the range against that backing and charges the entire byte count.
The worker records the source text reference, offset and count as one
derivation. The parent checks the same range and work before accepting its
use in subsequent syntax. No native text address leaves the worker. Scratch binding identities avoid all input contexts. After
validation the parent allocates fresh identities from the caller's registry,
rebinds the tokens and reparses the sealed expression. Passive records
use the ordinary record layout, constructor, reference, field and drop
paths. The private frame ID maps to a verified callable body, so a constructor
and function with the same instance number remain distinguishable during
failure propagation. The emitter charges validation of each selected value
and field path. A refused bulk field append leaves its entire cost unspent.

Each host module contains an internal native budget routine for its
checked step updates and source records. It never runs a MIR instruction.
Successive dispatch charges can share one check only on the private
success continuation, with consecutive instruction IDs in one block and
no intervening call or side effect. Exhaustion reports the first unpaid
instruction and preserves the reference engine's attempted step. A bulk
charge uses its own failure rule. The production parameter mapping
transports each concrete pack element while accounting once for binding
the declaration's pack.

Live records use the ordinary MIR obligation and live flag. The emitter
disarms the flag and walks the verified field cleanup schedule in order.
Application and procedural code share field projection, destructor
activation, the direct call ABI and retirement. The procedural path
charges one step and one depth level per active recipe, plus the work of
reading the receiver and calling the body. The parent checks implicit
levels and destructor identity against the drop and records a single caller. Constant execution stops on the first failure, including
during cleanup. A request already in failure skips application unwinding.

For passive payload enums, the production tag and field layout select the
live case for both execution and cost accounting. The entry allocates
private scratch for the receiver, reference return, reference arguments and
first access to immutable program data. Path lengths and interned aggregate widths follow references through calls. A refused path copy leaves the steps unspent, while projecting
individual fields consumes available steps in order. The scratch address is
cleared before returning and never enters the wire format. These operations
support the optional records returned by the public file API. Active cleanup,
heap accounting and checked raw storage still require additional support.

A layout query returns the verified application target's size or alignment.
Its production LLVM lowering reads the sealed fact in the procedural profile.
The reply records the index of an observed native layout only on executed
paths. The parent checks that index before updating the semantic model.
Constant integer tables use private immutable data and the ordinary checked
array projection. A negative index fails during location, before projection
work is charged. Storage materialization is charged once per request.

Transport version 5 gives the parent sole authority over package roots,
dependency aliases and tracked reads. Each query carries a request digest,
the previous receipt and only the new derivation edges. The parent checks
that prefix once, including the pending service site and typed arguments,
and invokes the same snapshot service as the interpreter. The worker
receives the package name, a boolean, file bytes or a reference to bytes
already issued. It has no package root or file descriptor for source input.
File and package accessors use the projected handle locally. The parent
reconstructs source paths for diagnostic spans from its own snapshot.

The snapshot retains immutable bytes and conservative process input stamps
even after a cancellation. The broker stages the invocation observations
and build dependency set. A later cache hit records the dependency even
if the first request was abandoned. Publication requires the same checked
prefix, receipt chain and observation count in the final reply. A malformed
exchange consumes the transaction. This adds no expansion or library reuse.

The compiler-private `procedural_services.h` defines the signature of each
syntax and tracked input intrinsic in terms of trusted declaration slots.
The interpreter and the LLVM admission pass check the same signatures.
The interpreter, worker and parent validation use the same arena operations
and bulk charges, with separate value adapters and independent control flow.
A signature alone grants neither worker admission nor access to files.

A direct method on a handle uses the production receiver channel and
the verified class identity. Its exact-value check consumes work before
the body depth check, matching the interpreter. Exhaustion there identifies
the callee without attributing the error to its first block.

The production body emitter stores each handle in a 64-bit slot and
uses the ordinary argument, destination, copy, passive drop and return
paths. The only additional indirect call is a local worker service on
the versioned request. The service checks the active packet and site,
then resolves typed indices under that request and generation. Native
helpers call each other directly. Admission visits each reachable body
once, including mutually recursive helpers. The packet holds one call-site
triple per permitted caller, bounded by the maximum configured constexpr
depth. Callee entry checks the remaining depth before allowing further
calls. A failed invocation returns the live prefix and the parent validates
every edge before reducing it to the diagnostic call chain. The fixed
scalar-only interface keeps its original acyclic graph bound.
A static call to a signature that cannot execute at compile time retains
its evaluated arguments and a checked refusal at the call site. The
runtime-only callee has no host definition or import. The parent verifies
the failed edge and resolves its declaration from the original unit.
The entry increments the invocation counter. Scalar failures retain their checked site and call chain.
Syntax failures stop at the first error and never unwind across LLVM.
A terminal operation stops at its own dispatch. The parent validates the
retained native call chain before applying the same `track_caller` rules
as the interpreter, including when the panic message is empty. A budget
failure on that instruction keeps its own location and takes priority.

For each forced invocation the compiler restores or stages a verified
producer. The driver checks for a replayable expansion before looking up
a saved native library. A library miss requires fresh host emission and linking.
The only permitted external definition is the versioned producer entry.
The driver and worker inspect the linked image, including dynamic
dependencies and initializers. Darwin permits the system umbrella.
Linux uses a dependency-free ELF shared object. The driver starts its
own executable via `posix_spawn` with an empty environment, null stdio,
a private socket and a read-only library descriptor. The worker checks
the parent executable and peer PID. It verifies the image digest and
loads via that descriptor. No project-provided path, callback, environment
variable or application linker setting selects the library.

Frames are length limited to 32 MiB and integrity checked with SHA-256.
A request binds the wire and service versions, host, producer symbol,
linked bytes, fresh identity, generation, limits, charged input and
service table. The syntax archive carries spelling, text ranges, origins
and lookup identities together. The response binds to the entire request.
It carries a bounded derivation graph (at most 262144 edges), live failure
frames, charges, observation count and the last service receipt. On success
the private reply also carries the peak call depth, including root and
implicit cleanup levels. Each push writes a nonzero owner into a fresh
or previously used caller slot. Cleanup marks its checked level even
without a destructor. A pop leaves the slot marked. The worker counts
these slots in the initially zeroed packet. Only the count crosses the
wire on success. The parent bounds it by the requested limit and the
authenticated replay preserves it. This lets an enclosing preparation
prove whether its nested work fits at a different depth.
Each edge references only earlier nodes and permitted sites. The parent validates the derivation
against its own input in a scratch arena, including syntax work and the
first error. This deliberately repeats syntax validation and parsing.
Scalar control flow and arithmetic run only in the library. The parent
checks step and depth bounds and maps native failures through the
verified unit. Only after successful protocol validation, process exit
and a final cancellation and generation check can the shared budget and
sealed result or diagnostic be published. Malformed data and worker
termination abort the request. The driver polls for cancellation and
bounds worker lifetime to 30 seconds. Each new request starts fresh.

#### Native limits

A macro meets the interpreter's limits first: steps, call depth, 1,024
allocations, 65,536 value nodes and the syntax limits. Native execution has
five limits of its own. Each is a fixed number, the same on every host, and
none is charged to a budget or changes one. A program past one of them
completes in the interpreter, so the diagnostic gives the limit and the size
that passed it and names `GTI_MACRO_ENGINE=interpreter`. It is never saved.

| Limit | Constant | Decided |
| --- | --- | --- |
| One value, local, owned object or vector element: less than 8 MiB (8,388,608 bytes) | `objectLimit` | before any of the macro is lowered (`checkProceduralSizes`) |
| The frames of the calls in progress: 1 GiB together | `stackLimit` | by a count, before the call that would pass it runs |
| Live objects: 1 GiB together (owned objects, constant allocations' records, constants' copies, and the host's tables of element pointers and erased references) | `memoryLimit` | by a count, before the allocation |
| Calls of the syntax, macro input and text services: 262,144 | `maxEdges` | by a count, before the call |
| The bytes of those calls: 31 MiB, at 64 bytes each and the text the macro built and passed to them | `maxDerivation` | by a count, before the call |

The first is reported as a macro the engine does not support, the others as a
macro it could not run. Reaching one is deterministic: it depends on the macro,
its input and the compiler, never on the host.

The first limit is a choice, not something the machine imposes: it is the size
at which a Rust procedural macro, whose locals share one 8 MiB stack, stops
working, and a copy of a larger value costs much native code or time. It counts
a whole object in the host layout, wherever it is: a local, a temporary, an
argument, an owned object, a vector's element. An array, a class or a payload
enum counts with all it holds, the unused variants included. A vector is not
one value: its elements are. A constant that is only read in place is not
counted: it stays in the image. Of objects just under the limit, 128 fit in the
live objects' limit; all 1,024 allocations fit there at up to 1 MiB each.

The last two bound the derivation in the reply, which must fit in one frame;
the number of calls is a property of the reply's format, not of native code,
and is temporary. The interpreter has no such count. It stops a macro that
makes a syntax value in each round at 65,536 nodes or tokens (the default
`syntax-nodes` and `syntax-tokens`), long before native does, so only a macro
that asks more than 262,144 questions of values it already has (`size`, `kind`,
`adjacent`, `text`) differs. Text the macro builds costs a step for each byte
in both engines, so 31 MiB of it needs nearly the whole default step budget.

`constexpr-depth` bounds the calls, not the size of their frames, so frames are
counted. A macro's body is two native functions. The gate has the body's
symbol. It makes the checks the evaluator makes before it enters a body (the
receiver, a refused construction, the call depth), adds the body's count to
`StackBytes` in the packet or stops the request, calls the function that holds
the body, and gives the count back when that completes (`emitProceduralGate`).
The check must be outside the body: a function's prologue moves the stack
pointer over its whole frame before any of its code runs. So no frame exists
before it is counted, whatever its size, and a single frame larger than the
limit is refused in the same way.

A count covers the gate, the body and the generated helpers the body calls
(`boundProceduralFrames`). It is taken from the module as it is emitted, after
large copies are expanded and before code generation: the stack slots, twice
the values that are used in another block or after a call, the arguments of the
largest call, and 1 KiB for each function. Every slot is in its function's
entry block. The count is an upper bound of the machine frame: code generation
compares every real frame with it (`warn-stack-size`) and ends the emission if
one is larger. It depends on the compiler version and the target's data layout,
never on the host, so the first program past the limit may differ between two
targets.

The worker runs each request on a thread of its own whose stack is `stackLimit`
and 64 MiB, committed only where touched. The 64 MiB hold what is not counted:
the entry, one gate (at most 1 MiB) and one host service. The deepest service,
the parser over nested groups, uses 0.7 MiB. So no admitted program reaches the
end of the stack. The guard page below it is only a net; reaching it is a
compiler defect and ends as a worker that died. The largest count in Agency,
Glazier and std is about 0.3 MB.

If the system refuses the stack or memory for an object below the limits, the
service fails, the macro's code stops there, and the engine reports that it
could not run the macro on this host. That is no limit and is not saved either.

This is a restricted compiler profile, not an OS sandbox for arbitrary
native libraries. The system compiler, linker, compiler installation and
private temporary storage are trusted. The POSIX path targets Darwin and
Linux with descriptor-closing spawn support. Each replay miss starts a new worker.

Native execution is the default macro engine on these hosts, by owner decision
on 2026-12-23. `GTI_MACRO_ENGINE` selects it for the whole process: unset or
`aot` is native, `interpreter` is the interpreter, and any other value,
including an empty one, is an error. One rule in the driver
(`worker::configure`) makes the choice at startup. A host without the worker
(neither macOS nor Linux, or a Linux glibc older than 2.34) uses the
interpreter, and there `aot` is an error. A program that links the compiler
libraries without the driver's startup runs macros in the interpreter.

Nothing falls back from native to the interpreter. A macro without a native
result fails its call in one of three ways, each with its own diagnostic:

- The native engine does not support the macro: its lowering has no form for
  something the macro uses. The macro may be a correct program this engine
  cannot run yet, or an ill-formed one. Nothing ran and nothing is saved.
- The native engine could not run the macro here: no temporary directory or
  linker, a failed link, a worker that could not start, was killed, crashed or
  answered wrongly, or a deadline.
- The macro used up a limit. The text is the interpreter's.

The first two name the macro, give the reason and say that
`GTI_MACRO_ENGINE=interpreter` selects the interpreter. The engine is part of
the frontend, project and artifact identities, so changing it rebuilds instead
of reusing a result the other engine made. A build of the compiler itself works
with either setting. Its precompiled standard library is built with macro
storage disabled, so the build saves nothing in the account.

`GTI_TRACE_MACRO_UNITS=1 build-release/gti tests/project/verified_macro_unit/main.gti -o /tmp/choose`
exercises the native path. Run the output and check for exit status 20.
The CLI and in-process source test runner share engine selection.
Set `GTI_MACRO_DISABLE_REPLAY=1` to force execution in the selected engine.
AOT can still reuse a verified producer and native library in this mode.
Match `macro-request` and `macro-outcome` against `macro-worker` and
`macro-native` or a single `macro-replay` by request ID and producer. `GTI_TRACE_MACRO_INVENTORY=1`
reports instruction, operation and intrinsic counts in each verified unit.
The inventory includes dormant branches and is independent of execution. Timings in microseconds cover emission, linking,
launch and send, time to readiness (including loading), loading,
execution, receipt and total process/transport overhead excluding load
and execution. The intervals overlap.

#### Results of one engine

Both engines share the frontend's
[reuse of expansions and dependency programs](build-and-driver.md): in one
analysis, across a project's builds and from compiled packages. An invocation
answered there makes no request, starts no worker and saves no producer proof.
What it charges and reports is what the run it repeats charged and reported.
`GTI_MACRO_DISABLE_REPLAY=1` turns it off as well. Only a successful expansion is
kept, never a refusal, an unavailable host or a used-up limit.

What one engine made never answers for the other. The project's saved tables,
objects and finished builds are keyed on the engine through the artifact
identity, a compiled package through its library identity, and a GTI build script
through the script's identity. After a switch the build makes them again. The
file inventory in `macro-inputs-v2` and the verified programs in
`staged-macros-v1` hold no results.

A compiled package given as a file may come from either engine, since selecting
one must not make a dependency unusable. A consumer with the other engine takes
only the package's sources, expands them itself and does not link its object. The
expansions in a package are stored under the name of the engine that made
them, and a consumer drops the other's. A finished scalar or template library
given as a file has no sources to expand. Like any native library, it is linked
as it is, whichever engine made it.

The toolchain's own standard library packages serve both engines. They hold no
result of a procedural macro today: the standard library defines one
(`std::concat`) and calls none, and their profile stores no expansions. If its
bodies come to use one, they hold what the engine that built the toolchain made.
That is accepted as part of the toolchain, on condition that a toolchain is
built with the default engine.

#### Native expansion replay

An invocation the frontend cannot answer reaches the driver, which looks in
`.gti-macro-expansions-v1` after native admission.
Records use the private store described below with a separate authentication
domain and a 32 MiB cap. The key binds the native library identity, input
spelling and ranges, binding relationships, remaining steps, syntax charges
and limits, and call depth. Ordinary single-source inputs use relative
coordinates so a moved invocation can hit. Mixed and generated origins keep
exact coordinates.

The record contains a validated derivation, outcome and charges. Typed
handles use relative indices. Replay assigns the current request identity
and generation and reconstructs syntax in a scratch arena with current
origins, bindings and fresh names. It checks each package, dependency and
file observation in order against the current snapshot, including missing
files and content digests. A mismatch discards the attempt before following
any later paths. Invalid or unavailable records also lead to native execution.

The normal broker checks cancellation and validates the result or failure
before publishing observations and charges. Caller analysis still resolves
names and checks the expansion. Nested calls independently validate their
own records against the same snapshot. A hit saves worker startup, loading
and native execution while retaining syntax validation and parsing.
`GTI_MACRO_DISABLE_CACHE=1` bypasses all three native stores.

#### Checking native reuse

The `macro_reuse_matrix` project exercises a successful caller and a failing
caller of one producer. To audit additional direct source programs, supply
entry files that each reach at least one procedural request. Use a new
output directory for each run.

```sh
python3 scripts/build_window.py --kind suite -- python3 \
  tests/project/macro_reuse_matrix/check_macro_reuse.py \
  --gti build-release/gti --out build-release/reuse-audit \
  tests/project/procedural_*/main.gti tests/project/procedural_inputs/nested.gti \
  tests/project/procedural_inputs/read.gti
```

The audit first records native requests with replay disabled in an isolated
namespace. It compares the interpreter, a fresh namespace, a warm process
and storage-disabled execution against that inventory. Each request must
have a matching producer and outcome. The comparison includes the first
failure site, remaining budget, charged steps, sealing, diagnostics, exit
status and emitted MIR digest. Native passes also check library identity,
worker entry and publication. Serial cold execution must compile each
distinct key once. Every warm request must reuse its producer and replay
without a worker. The report counts these events separately and preserves
per-process traces and outcomes for inspection.

This direct-source audit assumes stable inputs and serial traces. Use the
owning project tests for edits, concurrent writers, interruption and
corruption. Repeat the admission run whenever the native profile changes.

#### Native procedural library identity

Set `GTI_TRACE_MACRO_LIBRARY_KEYS=1` with the native engine to emit one
`macro-library-key` record per admitted invocation before worker execution.
Join it to the native trace by request and producer. The request number
does not participate in the key. The native engine computes the key for reuse even when tracing is off.
The interpreter does not compute this key.

The driver hashes framed fields for the entry symbol (including the verified
producer digest and root), grammar, ordered services and literals, worker
protocol and syntax ABI. The compiler image digest covers the embedded
worker services and cost implementation. It is read only while the
compiler's path still holds the file this process was started from. A
compiler replaced while it runs saves nothing. On macOS, where the worker is
started by path, its native macros then fail as host-unavailable. The link
command and
the digests of its files (the linker, its private libraries and the SDK's
`libSystem.tbd` on macOS, `/usr/bin/ld` on Linux) are part of the key. An image
is not saved if one of them changed during the compile. The host backend contributes its
LLVM version, object schema, CPU features, ABI, target layout and code
generation settings. The application target is already in the producer.
`gti` and `gti_lsp` are different images, so each saves its own records for a
macro. Compiler installation paths, caller tokens, fresh handles, observed files
and per-call budgets are excluded. A file baked into the producer differs
from a file read during execution. The latter invalidates expansion reuse
alone.

Missing compatibility evidence yields `key=unavailable` and never authorizes
reuse. This key identifies a library candidate once a verified unit is available. It proves
neither that staging can be skipped nor that any stored bytes are authentic.
The driver authenticates candidate bytes separately.

#### Saved native procedural libraries

On supported POSIX hosts the driver resolves the effective account's home
through the account database. It checks ownership and permissions, opens
private directories relative to descriptors without following symlinks and
keeps the random 32-byte key in `~/.gti-macro-authority-v1/key`. The account
and its private home are trusted. Other programs running as that user can
access the key. Project files and build caches cannot supply an authority.
Deleting the key invalidates existing records.

Only the native engine uses storage, and it does so by default.
The interpreter neither reads nor writes it. Producer proofs, libraries and
expansions live in `~/.gti-macro-{producers,libraries,expansions}-v1/default/`.

The record at `~/.gti-macro-libraries-v1/default/<library-key>` contains a
64-character lowercase hex HMAC-SHA256 followed by the linked image.
The tag covers the format domain, namespace, library key and all image
bytes. Readers bound the length and reject non-private, non-regular or
multiply linked files. Invalid records and unavailable storage take the
fresh native path. A hit must also pass image validation. The driver copies
the authenticated bytes into a private snapshot. The worker checks the
digest against the request, verifies the image and loads it through the
same read-only descriptor. It still executes against current inputs and
limits. A failed worker or invalid reply fails the invocation without retry
and evicts the matching generation unless the request was cancelled. A host
that could not run the request (a missed deadline, a failed spawn, or a
worker killed from outside) says nothing about the image, so the saved
generation stays.

After a validated response the driver writes and syncs a private temporary,
locks the namespace, checks cancellation and atomically renames the record.
An interrupted writer can leave an ignored temporary. Readers never select
temporaries. The first publication and the first link of a process remove
leftovers more than a day old: `.pending-*` files in that namespace and
`gti-macro-*` link directories in the temporary directory. No live request
lasts that long. Only names, types and files this program makes, owned by
this user, are removed. Concurrent misses can compile independently. No lock
is held during compilation or execution.

The records of a namespace's three stores together take at most
`GTI_MACRO_CACHE_BYTES`: 2 GiB by default, and 0 is no bound. A bad value stops
the compilation with a diagnostic, like the resident settings below. Neither
is read when the interpreter is selected. In real
projects a proof takes 20 to 40 MB and a library 11 to 13 MB, and one project
uses about 200 MB, so the default holds about ten projects or some 50 edits of
a large macro. A record counts as its size rounded up to 4 KiB. One larger than
the bound is not written. The publication that passes the bound removes the
least recently used records down to 7/8 of it. A record's modification time says
when it was last used. A hit sets it through the descriptor it read; a failure to
do so is ignored, and two compilers that do it at once both write the present
time. A time in the future comes from another clock, so such records go first.
Records that only an older compiler's keys name age out in the same way. Other
namespaces are not touched.

No publication lists the directories to learn the total. The file
`~/.gti-macro-expansions-v1/<namespace>/.usage-v1` holds it with the time of the
last listing, under the namespace's one lock (its producers directory). A
publication raises the total before the rename, and an eviction lowers it after
its last unlink, so an interrupted process leaves it too high, which only makes
the next listing early. The records are listed when the total passes the bound,
when the file is not usable (it is only a hint, and a link there is replaced, not
followed), and a day after the last listing. The daily listing covers what cannot
be counted: lost power, and compilers from before the bound, which also lock each
store by itself.

One process evicts at a time and the others go on. It lists the records without
the lock. For each record it then takes the lock, looks again and unlinks only
the same file, unused since. Readers take no lock. An open descriptor keeps its
bytes, a resident image is a copy, and no record needs another, so an eviction
only ever causes a later miss. Only regular files of this user with a record's
name in the three directories count or are removed. Temporaries do not count; the
rule above removes them. The bound does not look at free space: a full disk
stops publication, as before. `GTI_TRACE_MACRO_UNITS` prints
`macro-store evicted= records= bytes= limit=` for each eviction.

Project `--no-cache`, the presence of `GTI_MACRO_DISABLE_CACHE` and internal
object inspection bypass both reads and writes. Tests may isolate records
with `GTI_MACRO_CACHE_NAMESPACE` (64 lowercase hex digits), as `gti-test` and
`gti_unit_tests` do. The native
unit trace includes a `macro-library` line with lookup state, compilation,
link, load, execution and publication counts. A hit has zero compilations
and links and one load and execution. Expansion replay remains separate.

The macOS linker signs each image ad hoc. The record keeps that signature with
the image bytes, and the kernel checks it again at load.

An image holds no state: it has no writable globals, initialisers, thread
locals or imports, so a second request in one process would find it as the
first did. What does last for a process is outside it. In the compiler:
the key environment and linker, read once; the request epoch and counter; the
cache switch and the installed executor; and the once-only cleanup. In the
worker, which serves one request and exits: the active invocation of its
service table, and the loaded image. A resident worker (below) keeps loaded
images across requests, so it relies on that statelessness; every request's
own state is rebuilt for it.

#### Resident native procedural libraries

[RFC 0020 Phase 5](https://github.com/lang-gti-official/rfcs/blob/b064f3ce82478fa39ef90dbc8ec3558c4584b088/rfcs/0020-aot-macro-libraries.md)
keeps verified images resident in the compiler process that made or read
them. `GTI_MACRO_RESIDENT` selects `on` (the default), `off` (a fresh worker and a compilation or store read
for every request, as before) or `compare` (resident, and every request also
emitted, linked and run again on a fresh one-shot worker; the image digest and
the encoded reply must be identical, or the request fails). Object inspection
always takes the one-shot path. `gti_lsp` uses the same workers and the same
settings.

The caller's cancellation check may end its analysis by throwing. Inside the
engine it only answers: the request gives back its worker, table entry and
files, and then what the check threw goes on. A cancelled request kills the
worker it was using, stops waiting for another request's worker or
compilation, and saves neither a library nor an expansion. A producer
proof and its observed inputs are published together when the owning body
attempt commits. Cancellation discards outstanding writes. Already committed
proofs remain usable under the ordinary dependency checks. A request waits for
another's compilation for as long as that one lives, whatever the clock says.
However the compiling request ends, by a failure, an exception of any type or a
crash the server recovers from, its waiters are released: they share its image
or its failure, and if it left neither they compile the macro themselves.

Each compiler process owns an image table and up to
`GTI_MACRO_RESIDENT_WORKERS` (1 to 8, default 1) long-lived workers, started as
`--internal-procedural-worker-resident` with the same parent and peer checks
as a one-shot worker. Nothing is shared between compiler processes. A worker
exits on EOF from its channel, whose compiler end is close-on-exec so no other
child holds it, or when its parent changes, checked at least once a second
while idle; in the middle of a request it exits at its next read or write.
There is no parent-death signal: Linux sends it when the starting thread
exits, not the compiler. The compiler kills and reaps idle workers at exit and
after `GTI_MACRO_RESIDENT_IDLE` seconds idle (default 60, 0 never). The table
is keyed by the plan's own inputs (`residentIdentity`): every other library
key input is fixed for a process. The first request for a key reads the
persistent store or compiles; concurrent requests for that key wait for it
(single flight). A compiled image is published to the store after the first
request it served completed and validated.

Before that lookup a request needs its unit's plan and identities. They are
shared by live units with an identical plan binding (`PreparedMacro`),
including the private ordinals required by the plan. Each request attaches
a pristine copy to its own verified unit. The detached plan holds no MIR.
A refusal stays with the unit. Concurrent requests for a plan wait for the
first. If that one ends
without a result, also by a crash an editor recovers from, a waiter prepares
the unit itself, and a cancelled waiter leaves (`Once`). Unused plans are
pruned by recency at 64 entries or 64 MiB. Live units and active preparations
retain their own references. Reconstructing a plan in a new compiler process
does not compile or link the image again when the image store hits.

A worker serves one request at a time through three frames: load an image
from a path, execute a request on a loaded image, and unload. The compiler
writes each load to its own `gti-macro-XXXXXX/helper.*` directory in the
temporary directory, never under a store, and removes it only once the image is
confirmed unloaded or the worker is dead and reaped, so a path is never reused
while its image is mapped. The worker reads and verifies the bytes, loads that
path, checks that the entry lies in the image it loaded, and then compares
every segment the loader mapped without write permission with the verified
bytes (`verifyMapped`). `verifyImage` refuses a writable segment that is
executable or not made read-only after its fixups, so the compared segments
cover all code and constants. An unload must leave the loader without the
image (`RTLD_NOLOAD`); otherwise the worker is retired.

`GTI_MACRO_RESIDENT_LIBRARIES` (default 64) and `GTI_MACRO_RESIDENT_BYTES`
(default 256 MiB) bound the table. These settings are read only
when the native engine is selected; a bad value stops that compilation with a
diagnostic. A request holds its table entry from its lookup
until it finishes, counted under the table's lock. After each request the
least recently used images no request holds are evicted; a worker drops images the table no
longer holds when it is next idle, never while it executes.

All request state is built per request (`execute`): budgets, storage,
holder copies, scratch and text producers. A worker that dies, breaks the
protocol or stalls before its reply decodes is killed, and the request runs
again from its start on a fresh one-shot worker; nothing of the first attempt
reached the caller. The retry is reported on standard error, and a retry that
succeeds as a resident defect. Compare mode and `GTI_COMPILER_VALIDATION`
never retry. A reply that decoded is the request's outcome; if it was not a
completed request the worker is retired. Under validation the worker's
allocator fills new and freed memory, the worker fills stack below the
entry before each request, and every owned object has its own mapping, so an
access to one that has ended faults.

An entry's scratch (`scratchSize()` words: entry state, call arguments,
addressed constants and two words per filled constant) is a zeroed array on
its own stack up to `macro_abi::stackScratchWords` (1024 words). Above that
the request carries the word count, the host passes a zeroed block of that
many words, preceded by the count, in the `Scratch` word, and frees it when the
request ends whatever its outcome. Such an entry compares `Version` with
`hostedScratchVersion` and checks the block's count before it runs, so a host
that supplies no block gets `Invalid`; entries at or below the bound keep
`syntaxVersion` and are unchanged. Hosted scratch is not charged to any
budget. The largest scratch in the macro, procedural and native-macro
project tests is 13 words, and in Agency 12.

`GTI_TRACE_MACRO_UNITS` adds to `macro-library` (after `published=`)
`resident_hits`, `evictions`, `resident_retries`, `worker`, `worker_serial`,
`generation`, `waited`, `mode` and `resident_key` (the table key, printed
even when no library key was computed), and prints `macro-resident worker`,
`macro-resident evict` (the table key, the library key or `unavailable`, and
`active=0` always), `macro-resident retry`, `macro-resident compare` (compare
mode's one-shot run) and, after
each eviction and at exit, `macro-resident summary`. With
`GTI_MACRO_RESIDENT=off` every line is as before. In every mode a
completed request that was not replayed prints `macro-phases`: its time outside
the worker, emission and link, and whether it prepared its unit.

Test hooks, read only under `GTI_COMPILER_VALIDATION`:
`GTI_TEST_PROCEDURAL_RESIDENT_KILL=<n>[:reply|query|between]` kills the worker
serving the process's n-th resident execution after its request is sent, at its
first service query, or after it completes;
`GTI_TEST_PROCEDURAL_COMPILE_DELAY_MS` holds every resident compilation and
`GTI_TEST_PROCEDURAL_QUERY_DELAY_MS` every answer to a service query.

### LLVM Target, Layout And Execution ABI

The native scalar-atomic core represents the identity-bound private atomic
storage capability as one naturally aligned integer lane for `bool` and the
eight fixed-width integer domains. Boolean storage is an explicit canonical
byte, distinct from the body's boolean value. Exclusive construction initializes
that lane before publication; verified load, store, exchange and strong
compare-exchange operations preserve their exact system-scope memory orders.
Compare-exchange publishes the observed value on both success and failure.
Admission checks the actual function's target lowering and rejects unsupported
width/alignment combinations before producing an artifact. Object-symbol checks
exclude unintended `libatomic` calls, but do not establish a lock-free or
performance guarantee. Checked arithmetic fetch operations remain source-defined
CAS loops: overflow must fail before modifying shared storage. The focused
checked-fetch matrix exercises all five operations and order overloads, plus
destructor observation that a failing checked addition did not update the lane.
Check platform behavior, mutex lifecycles and managed-worker integration
separately when they depend on a change to these operations.

Native wait/notify has a separate structural admission witness for concurrent
executables on reviewed Darwin arm64 and Linux x86_64 targets. It consumes the
same exact scalar storage identity and verified load order. The versioned C
boundary receives the zero-extended same-width old representation (including
signed lanes); booleans use their canonical byte lane. The private service
uses same-width native atomic loads and a process-lifetime pthread parking
domain. An already-changed lane returns before domain initialization or locking.
An unchanged lane receives at most 8192 processor-hinted probes, then enters the
native blocking protocol. After the first 64 probes, a 50-microsecond deadline
checked every 64 probes also bounds active waiting on slower targets; this is
not a real-time scheduling guarantee. Blocking checks and enrollment share the notification lock, and every
wake rechecks the value. Hash collisions require broadcast even for notify-one;
notifications carry neither saved credit nor a source memory-order edge. No
unbounded polling, GTI allocation, callback, or C++ exception transport implements
this operation. The probe is a latency/CPU tradeoff, not a progress substitute.

Each bucket counts registered waiters. On ARM, registration precedes an SC fence and
the under-lock lane check; notification places an SC fence after the caller's
lane publication and before checking that count. The two fences cannot both
precede the other's preceding atomic write in coherence order: that would
require each fence to precede the other in the SC order. Thus notification may
skip locking when it observes zero; either it sees registration, or the waiter
sees the lane publication before sleeping. The mutex closes the remaining
check-to-sleep window. This uses the reviewed raw-lane compiler profile and
the fence/coherence rule in [the C++ memory model](https://eel.is/c++draft/atomics.order#4),
not an inferred synchronization edge in GTI source. ABA remains allowed.

On x86, an acquire/release `wakeNeeded` bit RMW folds notification's ordering
and empty-domain test into one operation. Enrollment sets the bit under the bucket
mutex before rechecking the lane. If notification precedes enrollment, the RMW
chain carries its preceding lane publication into the waiter's recheck;
otherwise notification observes enrollment and takes the bucket mutex. Every
update, including last-waiter removal and notifier rearm, is an acquire/release
RMW, preserving that chain across coalesced notifications. A notifier broadcasts
and rearms under the mutex before any woken waiter can recheck and repark.
Deterministic controls pause after broadcast while a second colliding-lane
notification coalesces, then require both waiters to finish. This does not
replace parking with spinning or weaken one/all notification semantics.
Empty notification touches only the constant-initialized atomic enrollment
state; it need not initialize native parking objects. A waiter initializes the
domain before publishing enrollment. On x86 the acquire RMW observes that
initialization; ARM enters the one-time initialization barrier before using a
nonempty bucket. Ready waits and late empty notifications allocate no parking
domain resources.

All callers in an executable must share one final-image parking provider. This
does not establish independently linked module attachment/unload support. The
`atomic.wait-ready` profile exercises public lane/order conversion at LLVM
O0-O3; `llvm_atomic_wait_service` joins actual source-verified emitter plans to
the production service through test-only C-shaped adapters. Runtime controls
separately cover enrollment races, spurious wakes, collisions, ABA/no credit,
late first use, terminal native errors and a real parked thread's CPU budget.
Verify managed and scoped workers through their own entry points. Check
applicable sanitizers, platform behavior, installed use and runtime costs.

The isolated mutex emitter consumes exact private storage/token capabilities
and sealed lock, unlock, active and borrowed-read operations. Its reviewed
native storage is a 64-byte, eight-aligned pthread slot followed by payload
storage and a distinct state byte with separate shell/payload-live bits; a lock token is one owner identity
pointer. Failed lock status leaves the token inert, transfer clears the old
token, and unlock retires it. A malformed private token or retired storage
ends through the runtime's `gti_rt_contract_terminate_v1`, as the generated C++
representation ends it with `std::terminate`; these checks do not define a new
source failure convention.
The production runtime explicitly initializes and destroys the native slot.
Semantic cleanup facts and MIR recipes now retain shell retirement even with a
passive payload; active payload recipes remain explicit children. Isolated LLVM
lifecycle helpers initialize a fresh shell, transfer only payloads and retire
the consumed native identity. Sealed cleanup disarms payload and shell state
separately. The native-service test counts initialization/retirement and repeats
cleanup of both moved-from and retired storage. Its active-payload kernel probe
also consumes source-derived recipes for an unrelated two-field wrapper. A
test-only observer replaces the selected destructor using its planned private
signature, rather than synthesizing a drop recipe or claiming source-body
execution. It observes payload-free shell rollback, fresh-shell transfer,
replacement composition, reverse field cleanup after a first payload failure,
original record/artifact preservation and exactly-once shell retirement at
O0-O3. Separate source-composition oracles use real GTI constructors and
destructors, not that destructor double: they cover nested payload shell moves,
constructor rollback and ordinary/emergency failure cleanup. These do not
select a different C04 failure transport.

Raw pointer arithmetic over an exact mutex-containing object uses its native
layout witness independently of aggregate-copy eligibility. Placement
construction admits the selected constructor or a verified generated move;
the latter uses the existing fresh-shell transfer and retires the consumed
identity. Neither address calculation nor placement admission authorizes a
bytewise copy of native mutex state. This permits source-defined containers to
grow and index synchronized elements without changing their allocation policy
or adding representation fields.

Program storage is never destroyed, a mutex in it included. The deprecated C++
backend refuses a program whose global needs cleanup.

Mutex admission has its own exact representation/operation witnesses, including
constructor payload transfer and guard loans.
It does not broaden the generic native-value or native-cleanup predicates.
A payload without active cleanup keeps MIR's passive binding obligation for
the consumed constructor parameter; the transferred payload leaves that Drop
nothing to retire, whatever the payload's source type.

Mutex storage also composes into closure environments and owner pointees, each
with its own witness. A capture taken by value may hold mutex storage or an
admitted composition of it (`NativeMutexClosure`): the environment stays
address-valued, formation and every move use the typed mutex transfer that
rebuilds the native identity, and cleanup follows the closure's verified
capture recipe. A borrowing capture remains an ordinary native address. A
unique or shared owner's pointee may be mutex storage or a composition holding
it (`NativeOwnedMutexStorage`). Only the owner handle becomes a native value,
because a move transfers the pointer; the pointee is built in place by the
sealed storage constructor, borrowed through the owner, and retired by its
recipe at the last release, which may run on a worker during task cleanup.
An owner pointee already being decided beneath an enclosing owner is decided by
that enclosing check, so recursive nodes owning their successors terminate.
`llvm_thread_execution`'s `threads.mutex-composition` profile compares
user-defined closure, owner, shared-worker, worker-failure and passive-payload
cases with the C++ oracle at O0-O3.

A mutex may also protect a payload holding hierarchy storage
(`NativeHierarchyMutexStorage`). Dispatch metadata covers exact mutex storage
through its payload. A passive inherited payload retains the same storage
witness and uses ordinary value transport. For a dispatch-bearing payload,
construction relocates the payload into the shell, and a
move into a fresh shell, with the payload's generated relocation, which
rebuilds its dispatch state. A guard's loan of the shell is the native
capability's own address, not a dispatch view; a guard read selects the
complete payload as a checked address whose views keep their own proofs.
Cleanup retires the payload's exact hierarchy recipe before the shell. The
sealed storage constructor of a passive payload needs no effect summary: its
body holds no loans or values and its drop runs no code.
`threads.hierarchy-mutexes` compares a polymorphic payload, a record holding
one, an inline slot, moves and a shared owner carried to a worker.
The public O0-O3 service harness additionally requires normal, rollback,
first/emergency failure and moved-guard execution. The inline hierarchy query
validates canonical atomic/mutex capabilities through their representation
predicates: atomic storage and a lock token contain no inline hierarchy, while
mutex storage recursively includes its payload. A token's type argument does
not place that payload inside the token. Malformed/ambiguous capabilities still
reject in the non-emitting query. Non-hierarchy address-valued MIR place loads
preserve the selected address instead of materializing a copy; borrowing a
locked shell must not move or retire it. A statically false failure condition
needs no emitted check, while runtime conditions retain their exact MIR failure
edge and original cleanup/record. Public array tests exercise both cases.
Kernel and earlier-source evidence remain distinct from public acceptance.
The boundary cost probe distinguishes runtime-service cost from the token
adapter; the public synchronization cost harness instead compiles identical
GTI source for each explicitly recorded backend/standard and workload.

Managed tasks retain the C runtime's entry/destroy, complete/abandon-task and
take/abandon-result callbacks. Each generated callback must contain GTI failure
before returning to the non-unwinding C service; an internal GTI call convention
does not change that permission. Retained C++ adapters keep their private
throwing handoff. Native adapters instead have a nonthrowing C outcome seam:
a runtime-installed worker sink covers entry, task/result cleanup and TLS drain.
Publication borrows an exact ordinary/emergency failure view and copies it
synchronously without transferring control. The caller-owned, thread-confined
sink descriptor is address-stable, 40 bytes on shipped targets, owns no record
and allocates nothing; nested sinks restore their exact predecessor.
Cleanup-state queries expose only the current worker cleanup phase and preserve
the original pinned artifacts.
Successful value join transfers result ownership and deletes the worker state,
so later result take/abandon callbacks also require caller-side containment;
they cannot publish into a no-longer-live worker. Generated callers install
their own outcome sink around launch rollback and post-join take/abandon, then
propagate only after the C service returns. TLS drain precedes join publication
and abandons a pending result on failure. No C service's unwind permission
changes with the native adapters described next.

Native managed and scoped workers use that seam with the production status
transport. The trusted thread-handle capability is the runtime's join-obligation
state pointer; a result handle also holds one joined result context and its
take/abandon callbacks until take. A generated move clears the source, and the
handle drop runs no native cleanup: the source-defined automatic join discharges
the obligation. Spawn allocates one box per task, relocates the consumed task
into it with its typed relocation, and calls `gti_rt_thread_spawn_v1` or
`gti_rt_thread_spawn_value_v1`. An occupied handle destroys the task and reports
`operation_not_permitted`; box exhaustion reports `resource_unavailable`.
Explicit and automatic join call the v2 join services, validate the record and
ownership transition, and re-raise an ordinary worker record through the
verified `TaskJoin` edge with its original artifact. A worker cleanup envelope
is terminal. Explicit result join stores the result for the separate take,
which relocates it into its final destination and releases the box; automatic
join abandons an unobserved result. An environmental automatic-join failure
quarantines the coherent state and originates the MIR-selected `GTI-R0012`
outcome. A scope borrows each consumed task in its verified caller slot, passes
stack descriptors and scratch to `gti_rt_thread_scope_v1`, treats a worker
envelope as terminal, then cleans every task in reverse order on the caller.
A task holding hierarchy storage (a polymorphic object, an inline polymorphic
slot, an erased transferable callable or a closure whose init-captures moved
hierarchy objects) uses the same paths (`NativeHierarchyThreadTask`). The
moved owned binding, or the by-value closure parameter of
`std::thread_result<T>::start`, waits in its own value storage until the spawn
relocates it with the generated relocation, which rebuilds its dispatch state,
and takes over its value obligation; task cleanup runs its exact hierarchy
recipe. A scoped hierarchy task runs in place. A
result holding hierarchy storage still crosses `std::expected` by value and
stays a `PolymorphicTransfer` refusal. `threads.hierarchy-tasks` compares
user-defined polymorphic, inline-slot and capturing-closure tasks,
`transfer_function_threads` and `scoped_parallel_threads` with the C++ oracle
at O0-O3.
The first failing worker supplies the primary record; otherwise the first task
cleanup failure does, and later cleanup inherits it like any failure chain.

Each sealed adapter has its own generated entry callback, plus destroy for a
void task or complete/abandon-task/take/abandon-result for a result task. Entry
marks the thread as a native managed worker, invokes the exact MIR-selected
function, call operator or lambda with the boxed task as receiver, and publishes
an ordinary failure through `gti_rt_thread_failure_publish_v1`. Task/result
cleanup follows the runtime's task-cleanup state: an emergency abandons the
remaining box, and a pending ordinary failure is copied and inherited so a
further failure completes its envelope. Synchronous caller-thread cleanup
(spawn rollback, an occupied spawn, automatic-join abandonment) publishes to
the worker sink on a managed worker, which records it and continues exactly at
the C++ adapters' handoff boundary; elsewhere a caller-installed sink captures
it and the caller terminates with the copied record after the C call returns.
Runtime records crossing these C calls follow the target C ABI: spawn results
return in two integer registers and join/scope results through an indirect
result pointer; layouts are checked against `runtime_thread.h`.

Programs with managed task adapters keep the inherited cleanup context in
generated thread-local state instead of the runtime context. On a native worker
a secondary failure therefore publishes the exact two-record envelope to the
worker sink and requests abandonment, rather than reaching the legacy runtime
endpoint that throws for managed workers. Every failed-operation edge, cleanup
helper and TLS cleanup callback checks that request before reading a channel
and returns failure status without further cleanup, up to the adapter or TLS
callback boundary, which clears it. Off a worker the same helper takes the
ordinary terminal path. Native callbacks suspend worker routing, keeping their
terminal containment. Programs without adapters keep the runtime context;
they cannot run a native worker, so joining a handle that never started
treats a worker envelope as terminal on the caller.
Adapter reachability names each exact entry body and the task/result cleanup
recipes, so worker programs keep a sealed dependency closure.
`llvm_thread_execution` compares user-defined task, capture, result, scope,
failure, emergency and TLS cases with the C++ oracle at LLVM O0-O3, plus a
linked runtime fault hook for automatic-join quarantine.
`llvm_thread_lifecycle_contracts` adds negative MIR controls for every staged
operation and adapter and the C record layout comparison.

Concurrent hosted programs also consume the sealed startup plan's exact
C-thread begin/end declarations through their real `void()` C services.
Eligibility requires the trusted operation classification, selected declaration
IDs, reviewed target/profile, exact signature and matching generated startup
operation. It does not grant arbitrary native declarations or source-level
access to runtime lifecycle control. The source-selected no-argument and TLS
drain cases execute those real services; generated-entry checks require exactly
one non-unwinding begin and end call. This lifecycle witness does not admit
managed callbacks or embedding initialization. Manual C-thread create/join,
once invocation and manual mutex/condition services have a separate exact
binding: the trusted `cthread.h` declaration that semantics classified, with
its exact symbol and C signature, called through the ordinary native C ABI and
carrying the synchronization record semantics derived from that operation.
Their entry and once callbacks keep the sealed attachment adapters. The runtime
supplies every edge; no source-level runtime control is exposed. Public
native callback evidence requires composition with the separately owned O11
callback boundary, not a synthetic attachment oracle.

A broken native or private runtime contract ends through the runtime's
`gti_rt_contract_terminate_v1`, which calls `std::terminate`, at exactly the
points where generated C++ does: a foreign exception reaching a native callback
thunk, a thread-confined callback bound on a second thread, a malformed managed
thread runtime result or join failure kind, and a malformed private mutex token
or retired storage. A host's C++ terminate handler therefore observes native
programs as it observes C++ ones; without a handler the process aborts.
`llvm_thread_execution` links a host helper that installs a handler and
compares both backends at O0-O3 for the confined-binding and foreign-exception
cases. LLVM-only internal invariant checks still trap.

O-LLVM-03 provides the private machinery shared by all native lowering profiles.
`Session` owns the exact
`VerifiedLoweredProgram`, context, native target machine, module, unique layout
and ABI planners, diagnostic collector and emission state. Planner construction
is private to the session, so clients cannot create competing per-program maps.
The only process-global LLVM state is once-only
target/assembly-printer registration. No module, type cache, diagnostic buffer,
or pass manager is shared between programs. The initial targets are native
macOS arm64 and Linux x86_64. Foreign targets and unimplemented debug metadata
are rejected, not silently approximated.

At O2 and O3 the backend recognizes a checked binary32-to-i32 truncation
followed by the negative-fraction correction. On the two dominated branches,
both results equal conversion of the floating floor. Binary32 has no
fractional values just below the i32 minimum. The conversion failure and any
other effects on either branch retain their ordering. A defined binary32-to-i32
conversion also cannot produce INT32_MAX: the greatest representable input
below 2^31 is 2147483520. Binary64 does not share those endpoint properties.

A finite magnitude proof can discharge the float conversion range comparison
for a coordinate derived from a 32-bit integer and scaled by an exact binary
power of two. Parameter bounds require every use of the local function to be
a direct call with a proven operand. Unknown, escaped, or external calling
contexts keep the check. The proof is bounded in its traversal of expressions
and call edges.

The machine selects generic CPU features and PIC relocations, verifies the
sealed scalar allocation sizes, ABI/preferred alignment, pointer width and
endianness, then supplies the module's triple/data layout. Later verification
rejects mutations of either. Before optimization every defined body is tuned
for one processor per target, `tuneCpu`: macOS arm64 tunes for `apple-m1`, the
platform C++ compiler's default and the oldest Apple silicon macOS supports;
Linux x86_64 keeps the machine CPU. Tuning steers only cost-model and
scheduling decisions (vectorizer interleaving, unrolling, instruction
selection costs). Effective features stay at the generic baseline, so no body
can execute an instruction the generic target lacks; M1's LSE atomics were
measured slower than the baseline sequences for uncontended scalar atomics.
The tuning processor is part of the LLVM object cache identity. On macOS arm64
it vectorizes counted loops with M1's interleaving, and, as clang does by
default, it partially unrolls short latency-bound recurrences, which costs
those loops a few percent. O0/O1/O2/O3 map explicitly to LLVM's corresponding
module pipeline and target code-generation level. Floating contraction is
disabled and no fast-math assumptions are supplied. The module is verified
before and after optimization; LLVM error diagnostics prevent publication and
warnings remain session-owned. Emission is single-use and returns binary
`BackendArtifactKind::Object` bytes only after successful target emission.

Source debug is selected by the driver's lexical debug profile. The target
factory admits Address and bounded UndefinedMemory instrumentation; Thread
requires communicating-runtime provenance and remains rejected. `Session`
owns the optional source-debug consumer and finalizes it before initial module
verification. Body lowering binds source functions and source constructors or
destructors to the exact existing declaration/factory result, maps sealed MIR
instruction and terminator locations, and excludes generated source scopes
before planning their debug types. Lowered bodies now own one optional debug
record containing lexical declarations, written locations and block-local
existing-place ranges and verified scalar SSA value ranges. Storage range construction queries the exact owned final MIR;
independent verification recomputes those queries and mandatory cuts. Unknown
membership or untracked storage does not acquire positive availability. A move
followed by reinitialization cannot be bridged by a single readable range.
The LLVM debug consumer builds scopes from those identities and exposes boundary
events for existing storage and values, without requesting a new execution slot.
A scope's unit names the file its extent is in. A scope opened while a library
macro expands takes its extent from the expansion site, so semantics records
the caller's unit for it, not the macro's; one file never acquires two logical
names in native debug metadata.
The private unique-owner handle is described as a pointer to its exact lowered
pointee type using the existing target pointer size/alignment; source-defined
wrappers keep their declared members. The null literal type retains its distinct
`nullptr_t` debug identity. Neither type description supplies readability or
relaxes ownership. A singleton pack lane or receiver field that covers the whole
variable uses a whole-value expression, not LLVM's strict-subset fragment form;
the same expression choice applies to availability ends.
The body emitter registers existing storage and passes a read-only view of its
already-emitted SSA values at verified boundaries. Debug value lookup validates
the concrete type and owning LLVM function; it never resolves an operand,
materializes a value, loads storage or adds execution instructions. A value
profile is selected for optimized emission or already-promoted storage; O0
retains proven existing storage across block boundaries. A value
replacement at the same boundary supersedes its predecessor without an
intervening unavailable record; genuine gaps still emit kills. A scalar range
ending at its final lexical segment in a single-block returning body may use
the actual DWARF scope bounds instead of a kill. The lowered builder seals this
qualification against the explicit source-local endpoint, normalizing adjacent
after/before instruction boundaries; independent verification reconstructs it.
Earlier value replacements, lifetime cuts and scopes with possible re-entry
keep explicit ends. This avoids machine scheduling a final scope-end kill
before the last source instruction within that scope.
Pure integer SSA computations may use LLVM's own debug-expression recovery to
describe their value from existing operands before machine lowering eliminates
the transient result. This does not create values, execution uses or memory
reads, and does not extend the verified source availability interval. For
locals with the sealed final-lexical-exit qualification, recovery also runs
after optimization: scalar promotion can introduce fresh value records whose
transient arithmetic results need the same expression recovery.
Optimized-out locals retain named declarations without fabricated storage or
value availability. Private execution symbols are not DWARF linkage names:
source subprogram names remain visible in native backtraces without changing
execution ABI names. Native macOS O0 breakpoint, stepping, scalar-local and
backtrace evidence exists. Unoptimized storage-backed locals use indirect
debug values at verified readability boundaries. A function-wide stack
location can expose an incoming parameter's slot before the spill or a
local's slot before its initializer. The indirect record describes existing
storage and generates no load. The source subprogram exposes a return type
to the native debugger when the ABI returns that value directly. Result
destinations and internal success statuses have no native source return
value for the debugger to read on step-out. The artificial entry and
callback carriers have descriptive frame names. The exact hosted startup factory registers an
artificial line-zero carrier, without a user source scope, to preserve inlined
source locations in the executing native entry. Forged startup/body/location
identities reject. The native macOS O3 scalar gate reaches the executing inline
frame and exposes its parameter and promoted local through verified SSA events.
Retained abstract declarations alone do not establish native variable
availability. Recovery currently covers direct integer/bool/char scalars with
unique binding storage, no loans, escaping addresses, ownership moves or
place-bearing edge transport. Ranges are block-local and end at lexical or
value replacement boundaries; there is no invented cross-block value merge.
Implicit receiver declarations come from the accepted semantic receiver state,
preserved through HIR and matched to an existing verified MIR `This` root. Their
declaration is artificial and line zero in the real owning lexical scope. The
debug hook reads the already-selected receiver argument without loads, slots or
signature changes; positive ranges require the canonical program-aware entry,
ownership and borrow observations. Whole partial-constructor and borrowed-state
receivers remain unproven. For optimized receivers, direct scalar field loads
can supply value fragments even when LLVM removes the object storage. The
lowered builder intersects their exact SSA identities with canonical readable
ranges, stops cached contents at possible memory writes, and carries no value
across a CFG edge. Independent verification recomputes every field, value and
boundary. LLVM chooses the target layout offsets and reads only the existing
SSA-value table; there is no backend field reload or inferred availability.
Unloaded fields are not fabricated. A concrete trailing pack retains one named
source parameter and a logical DWARF group with indexed, exactly typed members.
This group is not a contiguous GTI object or a new ABI representation. Its
fragments read existing physical arguments through the canonical parameter and
ABI plans; direct lanes use values and indirect lanes use their existing
addresses. Exact MIR entry intervals are emitted at the initialized native
entry before its branch. Continuous canonical parameter intervals avoid
discarding unused argument locations at source-inert instruction boundaries;
they create no execution uses. Readability comes only from sealed canonical MIR
intervals, including every lexical, ownership and borrow cut.
Availability ends and restorations at one native insertion position coalesce;
an intervening emitted instruction preserves the cut. This prevents static
address declarations from losing a restored location during optimization.
Owning packs require all exact element lifetimes to remain available. Empty
packs retain a declaration without fabricated storage or values. Foreign
arguments and missing physical registrations reject. Source lambdas likewise
require the body factory's exact sealed lambda identity before acquiring a
scope. Their source parameters exclude the hidden closure channel, and closure
type members describe existing capture names, types and target-layout offsets.
Capture member lines remain zero where no individual source span is transported;
this is not yet a source-local availability proof for captures inside the body.
Unregistered, foreign-session, wrong-signature and rebound lambda identities
reject without changing execution signatures or capture storage. Focused
source-defined failure and native callback debugger probes pass at O0/O3 on
both hosts. Broader borrowed, capture-local and partial-aggregate availability
remains unproven; these probes do not establish campaign-wide acceptance. The
exact optimized lexical-shadowing probe observes the inner value 11 and then
the outer value 9 in both native debuggers. An unavailable or outer-variable
result is not accepted as the inner value. Each host retains source-bound
debugger transcripts; older-source evidence is kept separately.
The native callback factory binds an exact sealed adapter to an
artificial line-zero carrier, checking its session, native signature and
parameter attributes and rejecting rebinding. Its existing IRBuilder receives
only a generated line-zero debug location; inlining retains the callee's real
source locations and locals. Signatures, attributes, runtime attachment,
allocation and failure control flow are unchanged. Source debugger acceptance
is checked separately from the consumer's identity and execution-equivalence
controls.
Managed Linux debugger checks stage distribution LLDB22 and its missing
dependencies under the run's build directory, retaining package and loaded-file
hashes without installing host packages. LLDB21 reaches source breakpoints but
does not resolve this private-language compilation unit's locals; the same
unchanged binary exposes them with LLDB22. This compatibility check is distinct
from the complete exact-source O0/O3 debugger gates. GTI does not relabel its
DWARF language as C/C++ to accommodate an older debugger.

The typed diagnostic pipeline places bounded load/store null/alignment checks
before optimization, and stock Address or Thread instrumentation after it.
Address and Thread are distinct modes. Address and bounded UndefinedMemory
activation consume the existing typed driver resolver and matching native
runtime. Component IR tests alone do not establish generated-code sanitizer or
native debugger acceptance: each supported platform still needs exact-source
execution evidence. Thread hooks remain inactive until communicating-runtime
provenance is verified. No complete UBSan or foreign-library coverage is implied.

`Layouts` allocates deterministic named opaque types for concrete class
identities before completing record bodies. It is the shared authority for
storage sizes, field offsets, alignment, array element strides and address-only
transport. Boolean values are `i1`, storage is `i8`; references and raw/native
function pointers are addresses. Arrays use exact element storage, checked
extents and target padding; zero-size storage retains its alignment. Plain
non-polymorphic records are backend-owned, with one byte for an empty record.
Native C records and unions must match every sealed size/alignment/offset.
Pointer recursion does not recursively instantiate its pointee; by-value
cycles and unresolved types reject. Ordinary class drop-state is described
below; private ownership capabilities, inheritance/dispatch and payload-enum
representations retain their later milestones. No public ordinary-class
`sizeof` contract is invented.

O-LLVM-10 prerequisite layout queries locate a unique physical base subobject
by sealed concrete type identity, or a field's declaring subobject by its exact
SymbolId. They preserve existing field/base indices and use the same target
offsets; missing, repeated, ambiguous, foreign or out-of-range identities reject.
The place layer follows those paths for inherited fields and MIR-authorized
class-reference upcasts, evaluating the source address once and retaining
readonly/mutable permission. An already-selected base view is not adjusted
again, and no general downcast or source member/access/override lookup is
introduced. Public admission remains independently restricted as described below.

The private dispatch planner reuses a polymorphic state-bearing base's physical
pointer for its derived class views; interfaces retain distinct locations.
Locations carry exact physical-owner paths, including nonzero offsets when an
interface precedes the state base. Slot profiles preserve the ancestor prefix
and append only new sealed roots; aliases of one physical location share one
table and one installation store. Isolated nonpure adjustment thunks use the
central ABI channels and exact selected target, adjust from the pointer owner,
and forward failure/result destinations without publishing success on failure.
Infallible direct results use target-aligned storage (including boolean `i8`);
address-only results reuse the destination. This is the current central
planner's provisional transport, not resolution of C04. Pure-bearing tables
and infallible terminal targets remain explicitly gated; no failure meaning,
null callee, trap or unreachable continuation is invented.

Each immutable table has a fixed descriptor header before its slot array: a
target address-index-width signed displacement, then a complete-object cleanup
entry. The displacement maps the physical dispatch-pointer owner to the
installed active class, not the logical interface view or the pointer field
itself. Slot lookup skips this header; object layout and root ABI channels are
unchanged. `Dispatch::activeObject` loads that displacement for an exact live
class view. It does not provide a source downcast or grant ownership. In a base
construction/destruction state it recovers that base's active object, not the
enclosing allocation. Native O0/O3 probes cover all views after relocation, a
nonzero physical state-base offset, and reinstalling the base state.

The cleanup entry is non-null only for a concrete polymorphic class that some
required body allocates as a unique-owner pointee (`dynamicOwnerAllocation`
over the admitted closure). It is that class's canonical complete recipe, or a
shared inert helper when the complete object has no observable cleanup. Each
such allocation site, not the drop site, demands and admits the recipe:
reachability follows its destructors and active-state bodies, and admission
preflights it, including the destructor-dispatch-observation gate. A dynamic
owner drop (`polymorphicCleanup`) loads the descriptor once through the owner's
static view, capturing the complete object and its cleanup before any lifecycle
transition (the recipe itself reinstalls base states), calls that cleanup
indirectly, then releases the complete object, which is the allocation. A
second failure while unwinding stops before release, as for static owners.
Owner upcasts select the verified static base view and keep the allocation;
null stays null. A polymorphic drop no longer forces the conservative closure.

The body call path consumes the named function instance's sealed root-family
rows and the receiver's exact concrete root identities. It loads the stable
slot through its physical pointer owner and uses the central root ABI, including
the original MIR Invoke failure edge and success-only result publication.
Direct member calls project an exact base path; inverse receiver presentation
is limited to the shared verified exact-receiver proof and readonly access.
No source overload/override selection or general downcast is reconstructed.
Private tests inspect this wiring independently of public admission.

Native required-body closure also follows exact selected source implementations
from required constructor active states, verified no-schedule generated default
events and static class cleanup recipes, even if no source virtual call occurs.
A shared pure enumeration reads the sealed active-class target rows and requires
each Source target's sealed executable body; the normal transitive worklist then
checks its helpers and generated dependencies. Unreachable classes and unrelated
methods are not new roots. A sealed virtual call also retains the conservative
union of source overrides belonging to its concrete root identities, including
their transitive callees. An identically named unrelated virtual family is not
a dependency. This is call-graph reachability, not devirtualization. Unknown
call/native/thread conservative triggers remain unchanged. Production dispatch binds the actual immutable
admission plan and checks the complete source-target demand before publishing
tables or adjustment bodies; final unresolved-definition checking is not an
admission substitute. Only the owning structural test can construct an unbound
private inspection probe. Representation and source demand alone do not admit
an executable polymorphic operation.

Source constructor bodies consume the verified constructor dispatch-state
schedule: entry activation when there is no state-bearing base, or activation
on the exact `InitializeBase` normal continuation. Base calls use the selected
constructor, physical destination and current shared ABI; a failed base never
installs derived state. MIR retains all base/subobject rollback publication and
ordering. Unstaged polymorphic source constructors remain unsupported.

An owned base argument, such as a moved or freshly created string, vector,
unique owner, payload enum, closure or class with a destructor, is staged by
MIR as a prepared parameter that the `InitializeBase` hands to the selected
base constructor (see the base-subobject family in
[MIR](mir.md)). LLVM lowers that stage through the same call path as an
ordinary construction with prepared parameters, including the polymorphic
form, whose dispatch state now has its base anchor.

A forwarded reference formal whose referent is a class or enum object without
borrowed state, such as `Point&`, `std::string&`, a payload enum, a
polymorphic class or an interface view, is staged as a borrow input and lowers
the same way.

MIR still leaves a base initializer unstaged when it cannot yet express the
base call: an owned argument beside a reference formal, a reference formal
whose referent holds borrowed state, a borrow carrier passed by value or an
array of owning elements passed by value. Such a constructor body evaluates
the arguments and hands
their obligations on, but contains no `InitializeBase`, because only a backend
that builds the base from the constructor record would run the base
constructor. LLVM never builds a base from the record, so
`UnstagedBaseInitializer` refuses any constructor with a class-base initializer
that has no `InitializeBase` in its body. Stateless interface bases are exempt.
Until 2026-10-27 LLVM lowered such a constructor without its base and read an
unconstructed base.

An exact generated ordinary default with no source schedule can initialize
fresh metadata-only class/struct storage directly: no declared fields or
state-bearing bases, only verified interface subobjects, and no foreign layout,
union or compiler capability. The body emitter checks the exact construction
result or selected targetless base initializer and its physical `This` base
destination. It initializes the empty storage, installs all exact class tables,
then arms its existing own-destructor state at publication. An empty base still
precedes the original derived activation anchor and field-failure rollback;
the whole derived destructor is not armed early. This path has no source
callbacks and is never used for assignment or generated copy/move destinations.
It does not eliminate interface headers or relax observable pure-phase gates.

The body emitter represents a source-sealed declaration-only instance-field
initializer row as storage only, with no value store, cleanup arming or reference
address publication. Source/HIR coherence proves the resolved initializer is
absent; the shared MIR predicate checks exact body, field and instruction shape.
Actual constructor writes, mixed declaration defaults/explicit overrides and
reference loans retain their independent contracts. This does not admit empty
local/global/static-field/constructor initialization or imply zero filling.
Unsupported conservative inventory uses, polymorphic dispatch and library/export
admission retain their separate gates; private complete-body lowering is not
public native-dispatch acceptance.

Static destruction recipes install their selected class state before observable
source/child cleanup only when an existing source-destructor active byte in the
exact recipe tree witnesses remaining observable work. The predicate is not
object liveness: entry is already guarded by a completed object/subobject
obligation. It follows only sealed field/base/fixed-array addresses, with no
owner/raw-pointer traversal. A cleared own flag cannot hide live children; an
all-inert shell suppresses header stores but still performs its original guarded
cleanup. Trivial children omitted by MIR do not acquire invented lifetime state.
Array descriptor destructor IDs summarize leaf effects, not an array-owned
active byte. Helpers short-circuit at the first armed source destructor and use
bounded native loops rather than code expansion per array extent. Source order,
first/secondary-failure handling and aggregate draining are unchanged.

Indirect unique/shared cleanup follows the canonical recipe rather than treating
every hierarchy-containing pointee as dynamically typed. An ordinary record
containing an inline polymorphic subobject has an exact static recipe. Its
owned children receive the same non-publishing hierarchy/dispatch preflight as
a root static object, including replacement restrictions; recursive owner edges
reuse their already-proved ancestor. A genuinely polymorphic pointee still
carries `polymorphicCleanup` and uses the descriptor-selected dynamic cleanup
described above.
Native component probes exercise real allocation/release of passive
hierarchy-containing records, shared last-owner release and repeated empty
cleanup. Public polymorphic owner construction and deletion are admitted by
`NativePolymorphicOwnership` at each allocation and dynamic drop.

Replacement cleanup of a complete object runs its exact recipe, and the
assignment then publishes the new object (`NativeHierarchyReplacement`).
Replacing a polymorphic base view inside a larger object stays rejected: its
invocation context would have to establish the receiver-state policy rather
than infer destruction from reuse of a drop recipe. Observable pure phases
remain a separate obligation.

The bounded public hierarchy profile uses exact per-operation admission proofs,
not a class-wide enable bit. `NativeStaticDispatchStorage` describes ordinary
hierarchies with recursively ordinary class/scalar fields and fresh whole-local
or constructor-field final destinations, selected base initialization and static
cleanup. "Static" describes the
representation, not permission for global or thread-local storage.
`NativeBorrowedDispatchView` describes checked selected class/base/interface
addresses with preserved access. A selected plain base alias is classified by its
presented place, even when its provenance loan protects a larger derived object;
forwarding that alias does not repeat the original base adjustment.
A range cursor can protect the container while an accessor selects the
element. For a local reborrow of that distinct call result, admission and
emission use the child loan's exact, type-matched source place. The selected
place still requires its own access and dispatch proofs.
A retained owned receiver may invoke a readonly or mutable member as well as
a consuming member. The caller retains its existing cleanup obligation through
the full expression, including failure. `NativeVirtualInvocation` requires the exact
sealed root, one evaluated receiver and physical adjustment, through the
root's shared ABI and MIR failure edge. Its signature is otherwise general:
arguments, results and their loans keep their own proofs, a reference result
is planned as a place of its referent, and a call-result loan whose
non-hierarchy referent a proved member call selected is proved by that call.
A following member can borrow that plain result in turn. Its staged receiver
must select the unprojected parent loan with matching source, type and access.
The parent protects the outer owner. The second call uses the first call's
returned address without adjusting it again.
By-value hierarchy arguments remain transfers. Abstract interface metadata is
not an executable pure active state.
`NativeFreshHierarchyPublication` admits an ordinary hierarchy construction or
by-value GTI call result published directly in its exact final storage: the
body's own ABI return destination when every return does so, a fresh whole
local, or its own full-expression temporary that is only borrowed through its
value-rooted places (including the verifier-owned argument loan) and dropped
there. The callee's own returns carry the proof for a call result. An exact
synchronous lambda invocation can publish through this same channel, including
when an erased callback's virtual implementation forwards the result. The
sealed lambda must match the invocation capability and result type, with a
receiver and no result loan. Async, native and thread adapters retain their
own contracts. Only the success edge publishes the result's cleanup. Copies
and moves still require independent transfer proofs.

Admission first records excluded transfers and complete required-body demand,
then independently preflights exact uses in an options/snapshot-bound temporary
session without publishing functions, tables or IR. Successful and unsupported
occurrences remain separate even within one body. Cleanup and generated-empty
preflights are shared with emission, which retains its own validation.
Ordinary construction uses one `freshConstructionDestination` query in admission
and emission. It binds the program-owned body and result definition, one exact
`Initialize` publication and the final place. A constructor field must match
its verified initializer ordinal, symbol and target type; a default field
initializer must match its exact declared-field binding, symbol, type and access.
Declaration-only field placeholders use the existing MIR predicate and do not
construct, transfer or initialize bytes. Field metadata itself grants no copy,
move, replacement or return permission. Field-projected borrowed receivers retain
the existing exact origin, access and loan checks.
`NativeFreshHierarchyTransfer` admits a narrower generated-transfer profile:
a borrow-free ordinary hierarchy or containing record, an exact Copy Load, targetless Copy Construct from
a checked selected source, or whole-binding Move, and exactly one Initialize
into a fresh whole local. The producer, publication, ownership event and source,
value and destination drop identities must agree. Explicit staged Move Construct,
source-defined special members, borrowed fields and active-copy lifetimes reject.
A conditional can also produce a complete class object in a hidden temporary.
The merge's Move names that slot. A single Initialize into a fresh local of
the same type relocates it when MIR reparents the exact value cleanup to the
binding. The generated relocation restores dispatch state in the destination.
An owning call result can also move from its whole value place when the call
published that exact drop obligation and the generated move transfers it to the
next owner. Propagating a checked factory result with `?` uses this path.
Scalar and ordinary record fields compose recursively; a function-pointer
handle field, one code address, copies as bytes. Each field retains its
own generated-member contract; an outer generated move does not bypass a
field's source-defined or deleted constructor. Fixed-array, payload and owner
fields retain their separate transfer prerequisites. Cleanup identity is checked
against the canonical MIR recipe, including nested fields, rather than a second
backend reconstruction of destructor order.

A move into a prepared by-value argument can also select a direct declared
field of an owned ordinary record with generated enclosing cleanup. The field's exact ownership event and
the initialization of the moved value prove the transfer. Generated
relocation disarms the source field while the enclosing binding retains its
cleanup obligation for the remaining fields. Publication into a prepared
by-value argument reparents only the moved field's new value obligation.

A whole-binding move used by one consuming receiver can also publish into
MIR's exact branch temporary. The planner verifies the moved-temporary
producer identity, initially unavailable destination, source/value drop
transition, and single receiver publication. Emission relocates into that
named temporary, so cleanup after a conditional merge observes the object
that was actually invoked. Other destinations and consumers gain no transfer
permission from this case.

The program-aware placement query binds only those proven hierarchy producers.
Body-only placement and ordinary nonhierarchy Copy/Move retain their existing
snapshot behavior. Typed copy walks logical fields and installs each complete
field object's independent dispatch state; bases use their complete object's
tables. A proven generated move reuses the existing typed relocation emitter,
which transfers actual cleanup permissions and clears their source flags after
publishing the corresponding destination state. No callback or failure point
can observe this non-failing operation midway through publication. It does not
copy headers or invent failure edges or arm moved destination flags
unconditionally. Source
copy state remains live; a copied base view gets the base's static dispatch state.
The cost follows logical payload, hierarchy headers and existing active flags;
this structural model is not measured allocation or runtime-cost acceptance.

The same planner now publishes a moved owned binding or a checked copy into
these destinations:
- the prepared storage of a by-value argument, or of a consuming call's
  receiver;
- an inline polymorphic slot (`NativeInlinePolymorphicSlot`);
- the caller's return destination;
- a constructor field, through its exact field initializer;
- its slot in a fresh array or payload alternative that is itself published;
- the place a restoring exchange vacates, from the value's own storage.

A cleanup that can fail may run between a returned binding's move and the
return, such as the destructor of a sibling local. MIR then reparents the
moved value's obligation once, unconditionally, into the body's return-result
obligation on the same value place. The planner accepts exactly that handoff
and the return's release of the return-result obligation. The object is
already in the caller's destination; when the sibling's cleanup fails, the
callee's failure path destroys it there, once.

`NativeConsumingHierarchyReceiver` admits several consuming-call receivers: a
moved binding relocated into its own value storage, a retained owned field
staged in place, and a fresh full-expression temporary. The caller keeps the
receiver's value obligation in each case.

`NativeHierarchyReplacement` admits assignment that replaces a whole object
containing hierarchy storage. The paired cleanup ends the previous object
exactly once. The generated relocation of a fresh or moved value, or the
generated logical-field copy of a checked view, then publishes the new object
with its own dispatch state. A polymorphic destination must be a complete
object: a whole binding, value or hidden temporary, a field or array element,
or an object of a class nothing derives from. An accessor result reserved by a
two-phase borrow store qualifies on the same terms. A mutable place returned
by the accessor supplies the reserved address through its call-result loan.
The backend uses that address when the store activates the loan. Replacing a base view
inside a larger object could change that object's dynamic type and stays
`PolymorphicTransfer`.

A verified `ObjectTake` publishes a fresh owned result directly into the
planned destination, including a caller's return slot. The source is one
initialized complete object in raw storage. MIR verifies the exact pointer,
result and failure-free relocation contract. The existing typed relocation
rebuilds dispatch state and transfers cleanup ownership. A consuming range
retires the extracted slot and remains responsible for its unread elements.

A restoring exchange or swap of objects containing hierarchy storage relocates
each whole object with the type's generated relocation, which rebuilds the
dispatch state in its destination. The moved replacement of `std::exchange`
waits in its own value storage until the exchange relocates it into the place
the exchange vacates, and the exchange takes over its value obligation. The
previous object is a fresh producer, relocated directly into the local the
exchange result initializes, as a taken thread result is. This local publication
contract also applies inside lambda bodies, including threaded workers:
constructors and by-value calls may initialize whole locals, but captures and
incoming parameters are not fresh destinations. Generated moves of owned
lambda locals use the same exact publication and cleanup-transfer proofs,
including moves into consuming receivers. As for replacement,
each polymorphic place must be a complete object. Inside the generic
`std::exchange` and `std::swap` bodies a place is the referent of a reference
parameter, which is complete only when nothing in the sealed program derives
from its class. Semantics rejects exchanging or swapping a polymorphic class
that another class derives from (`GTI-S2018`), so a valid program never reaches
an exchange of such a class; the backend still refuses it as
`PolymorphicTransfer` as a second line of defence. `dispatch.exchanged-transfers`
compares vector elements, fields and inline slots of user-defined hierarchy
classes, and erased transferable callables holding owned state, with the C++
oracle at O0-O3.

`NativeHierarchyArray` admits fixed arrays of hierarchy storage held in a whole
local or a class field. Each element is a fresh construction or by-value result
built directly in its slot of an aggregate. That aggregate itself publishes
into the final storage, nested arrays included. Elements are complete objects
selected through checked index projections. Cleanup runs each element's
complete cleanup in reverse order. Whole-array copies and by-value array
transport stay `PolymorphicTransfer`.

An inherited record can use ordinary value storage when its full base and
field graph has a generated byte copy and move. Physical and structural
bases must agree. Each record must be concrete, free of dispatch state,
borrowed state and cleanup, and have generated copy, move and destruction.
The storage query checks every inline identity and cycle before applying
this rule. Its cached `Passive` outcome still reports hierarchy storage
through containing records, enums and inline mutex storage. Only the transfer
query excludes these bases. Any other inline hierarchy still requires the
specialized path, and unknown storage fails closed in both queries.
A base initializer still requires its exact staged constructor,
destination projection and layout. Such a record can travel inside an
ordinary payload enum through copies, replacements, arguments and returns.
For remaining hierarchy payloads, a copy of the enum cannot use the class
copy plan. Unsupported transfers report `PolymorphicTransfer`.

An uninitialized storage capability reserves the size and alignment of its
payload without starting its lifetime. The hierarchy query still validates
the inline representation and propagates unknown storage. A reservation
alone needs no hierarchy transfer, including when an enum alternative owns
an erased callable. Admission requires a native representation or verified
hierarchy layout for the payload. The generated empty constructor installs
no dispatch metadata and starts no cleanup. Explicit operations on a live
object in the slot retain their own transfer and destruction checks. This
allows a vector swap to use a temporary slot without copying an owner.

`NativeHierarchyPayload` admits payload enums that hold hierarchy storage,
such as `std::optional` of an erased callable. Each payload field of an
alternative is published directly in its slot: either a fresh construction or
by-value result, or a moved object relocated there. The payload construction
itself publishes into a whole local, a class field or, as a replacing value,
its own storage. Borrows of the enum select it, and its checked borrowing
extractions select payloads as complete objects. Cleanup runs the active
alternative's field cleanup. Every payload enum place is a complete object, so
assigning a new alternative ends the old one exactly once and relocates the
fresh value.

A payload enum also moves as a whole value. The move may come from a whole
binding or from a field of the receiver of a consuming method, whose body owns
that receiver. A by-value enum parameter owns its binding from entry. Its
initially active cleanup may be the source of a verified move into a fresh
local, including the scrutinee of a consuming switch. The destination's
cleanup still starts inside the body. Each hierarchy-bearing field in the
selected alternative can move into its own fresh whole local. The consuming
arm's verified extractions take every field once. Only sibling extractions
may still read the subject, and the final extraction transfers the enum's
cleanup obligation even when that field is scalar. This covers by-move
switch bindings and `std::move(made).value()` on an `expected` or `optional`.
The type's generated relocation rebuilds each hierarchy
field's state in the destination. MIR's ownership event and its lifecycle
transition prove the source is neither used nor dropped again. That transition
moves, starts or ends the obligation exactly as the source owned it. A payload
enum's dependency set may record which alternative is active; it still names
no loan. Extracting a field without hierarchy storage transports only that
field. A by-value result taken from a thread result box and a consuming member
call are fresh producers that publish into their destination. This lets
`std::thread_result` of a hierarchy type join its result back through
`expected`.

A fresh hierarchy payload or a whole enum move can also publish into its
exact by-value argument slot. The prepared parameter takes the value cleanup
before the call. A callee can publish a fresh enum through a result slot,
including a consuming iterator's `take_at`. When targetless object construction
takes an already completed enum, the producer must be a verified move with
one consumer and an exact transfer of its cleanup obligation. The generated
relocation installs the active alternative at the final address. Pointer
arithmetic uses the sealed payload layout for the stride and gives no raw
dereference or transfer authority. Enum copies, whole moves directly into
returns and multi-field alternatives moved out stay `PolymorphicTransfer`.

A view that a body returns by value has a `Return` loan naming the view's
owner, not an address in it; text a virtual or static call returned is an
example. The loan is borrow metadata (`NativeBorrowMetadata`) even when that
owner is hierarchy storage reached through a reference. A virtual call's
returned view therefore keeps the loan source a static call's view has. Every
return that names the loan must return a value that is neither a reference
nor hierarchy storage. Its one `Borrow` must relay that value's own loan, and
MIR verification rejects any forged relay. Semantics still refuses a view that
would outlive its owner, and an owner changed while the view lives.

A call can select a result that is not hierarchy storage out of hierarchy
storage it borrows: a reference to a scalar or to an ordinary record, or a
view such as a span returned by value. That result is the callee's own checked
result, not a view of the storage (`NativeBorrowedDispatchView`). The rule is
the same for static, virtual and interface calls, and for storage borrowed as
the receiver or as an argument; an argument must borrow the loan's own source
place or forward a loan of it, such as a reference parameter's entry loan. The
call must be a GTI call with no intrinsic, and the result type must not be
hierarchy storage. A body that returns such a result relays it with one
`Borrow` of the selecting call's loan into its escaping `Return` loan on the
same source, and that relay, its `Return` loan and their operands carry the
same witness. A base or derived view of the storage is still proved as a base
subobject.

`NativeHierarchyCapture` admits closures whose environments hold hierarchy
storage. An init-capture such as `[held = std::move(local)]` moves an object
of a derived class, a polymorphic class or an interface implementation into
its slot of the environment. The move's one publication is that slot, as an
element of a fresh array or payload alternative is. The transfer planner
relocates the object there with its generated relocation, which rebuilds its
dispatch state, and the closure construction stores only its other captures.
The closure itself publishes into a whole local, or into a by-value argument's
prepared storage. A call borrows the whole environment, and the closure's body
selects each by-value capture in place as a complete object. Moving the
closure relocates every capture through the closure's generated relocation;
this covers a whole closure binding moved into a fresh local and a by-value
closure parameter moved into a managed-thread spawn. The closure's cleanup
ends its captures in reverse declaration order.

A concrete element of a by-value parameter pack can also be an owned closure.
When forwarding it directly, MIR moves the element's entry cleanup to the
prepared parameter without an intermediate value drop. The transfer requires
the whole pack element, its exact move event, a single argument destination
and matching cleanup recipes. Generated relocation rebuilds the captured
objects in that destination. Only the new owner runs cleanup on either exit.

A moved closure binding also relocates into a by-value argument's prepared
storage, through a return into its caller's destination, and into its slot of
another closure, whose body calls it in place as an owned capture. Each
publication must take the moved value's drop obligation: the prepared
parameter's, the return's transfer-out, or the outer aggregate's.

A constructor can also move a closure into its own field. The initializer
must name the exact field and closure type. For an active environment, the
field's construction rollback obligation takes over the moved value's cleanup
until construction succeeds. The wrapper can invoke that complete environment
in place through a direct field of `this`, including a retained receiver in
a consuming wrapper. Its captures still use the same layout, relocation and
cleanup checks as a standalone closure.
A once-callable closure can move a whole owned derived object or a captured
closure into a prepared by-value argument. For a nested closure, generated
relocation moves its owned fields and preserves existing borrow references.
The capture index, symbol, type and mode must identify the owned slot in
the consuming lambda. Its environment retains aggregate cleanup
while the moved value starts a separate obligation. If a later argument
fails, cleanup destroys the moved value and the remaining live captures
exactly once.

Copies of hierarchy storage use the generated copy and never transport bytes.
A by-copy capture `[leaf]` of a complete object reads a checked source. If the
class has a generated inert copy, the generated logical-field copy writes the
capture slot and installs the copy's own dispatch state. A closure copies
capture by capture: hierarchy captures with that copy, borrowing captures as
addresses, and other captures as passive bits. A closure with a capture that
needs active cleanup is move-only, so it never copies. The same copy publishes
in the following places:
- a whole closure binding or owned closure capture copied into a fresh local;
- a class or closure copied from a checked object into a by-value argument's
  prepared storage;
- a closure captured by copy into another closure;
- an element of a fresh array copied from a checked object.

A constructor field initialized from an inert by-value parameter has no
rollback obligation. MIR records no drop and no lifecycle transition for it,
so the planner publishes it without one. Before this change, admission passed
it and the planner raised an internal error.

Hierarchy metadata also covers classes that hold borrowed state, such as a
reference field beside an inline polymorphic object. A reference or view is an
address, and its loans are MIR facts with no runtime state beside the dispatch
metadata. A construction that stores a borrow is still a fresh object, so it
publishes in place. A carrier received by reference has a parameter loan with a
stored dependency, and the dependency has no representation, as for a call
result. The carrier's entry record of the borrow in its fields is borrow
metadata. A destructor that writes through its borrow runs as any other
cleanup.

A moved carrier relocates through the generated relocation, following an
owner decision of 2026-10-28 taken as the recommended option while the owner
was away. Each hierarchy field's state is rebuilt, and references and views
copy as addresses. MIR's `mirTypeMoveRelocationKind` decides the move, and the
moved value's loans follow it, so the transfer planner no longer excludes a
moving carrier's dependencies. A scoped thread task passed by value is moved
this way. Source-visible relocation (`std::relocatable` and relocating swaps)
still excludes carriers. Variant A, letting carriers satisfy
`std::relocatable`, would be a language change and was deliberately not taken.
An inert relocation stays borrow-free.

A base or interface view of a carrier borrows the carrier object: MIR gives
it a `Local` loan on the carrier whose stored dependency is the carrier's own
`Stored` record of the external owner it borrows (fixed in MIR on 2026-10-28).
That dependency is provenance only, like a parameter's entry dependency, so
admission accepts a non-escaping `Local` loan of a whole carrier binding whose
stored dependency is a `Stored` loan that binding carries, and an escaping
`Return` loan whose one `Borrow` relays a supported loan with the same source
and stored dependency. Any other stored dependency stays refused. A free call
that relays such a view to a non-hierarchy base, as `pickBase(plain)` does,
returns the callee's checked address, not a dispatch view, and so does a
function returning a non-hierarchy base reference to a carrier parameter
(`Base& up(Plain&)`): its reference return relays the parameter's loan like
any class reference return. `dispatch.upcast-carriers` and `tests/ui/borrow/carrier_references/`
run these forms at O0-O3.

A base or interface view of a carrier now takes a `Local` loan on the
carrier itself, with the carrier's `Stored` loan as its dependency, so the
carrier cannot move while the view lives (fixed in MIR on 2026-10-28). Native
lowering runs an upcast argument and an interface relay such as
`Gauge& view = pick(carrier)`. A local view bound directly to the carrier, an
upcast return and a relay through a base-class reference stay refused
(O-LLVM-05), as their same-class forms are.

`NativeProgramHierarchyStorage` admits a hierarchy object in namespace or
static-field storage that its program initialization step constructs in
place. Code borrows that complete object through its symbol. Program storage
carries no source or owning cleanup.

`NativeThreadLocalHierarchyStorage` admits a hierarchy object in thread-local
storage. Each thread's dynamic initializer constructs it directly in that
thread's slot as a fresh construction or by-value result, so every thread's
object installs its own dispatch state. Code borrows it through its symbol as
a complete object. At thread exit, its cleanup runs each destructor under the
lifecycle phase of that destructor's own class, as any other complete cleanup
does. A thread-local initialized by copying program storage is a generated
copy made in the slot.

A copy may read program storage in place: a namespace object, a static field
or a thread-local, named by its symbol. It may also read a class field of any
checked source, because a by-value field is a complete object of its declared
class. Moves out of either still take their own planned paths. A copied
fixed-array element, selected through a checked index, stays
`PolymorphicTransfer`.

A shared owner of a polymorphic object keeps one control block across clones
and verified upcasts. An upcast moves only the handle's view to the static
base subobject. The last handle, through whatever view, runs the complete
cleanup that the installed descriptor selects, then releases the complete
allocation.

The MIR relocation query accepts several lowered instances of one closure type
when they agree on captures, as happens with a field default's lambda. A
closure's relocation moves exactly its captures.

`PolymorphicTransfer` still rejects these shapes:
- unproved class-value copies and moves;
- replacement of base views;
- captures and non-generated wrappers;
- whole-array transport;
- copied array elements and nonlocal destinations;
- callback, native and thread combinations, including a moved erased callable
  consumed by a thread spawn.

A unique owner of a polymorphic view (including an interface or
abstract class) is one handle; its pointee need not be a complete object type.
`uniqueOwnerPointee` states that representation rule for placement, admission
and null-owner field publication alike. A `nullptr_t` value and a native
function pointer are also owner pointees: each is one passive address-sized
slot. Unique construction accepts them, and integral enums, as passive scalar
pointees. A reference to a `nullptr_t` value is a passive reference.
The shared inline-storage exclusion follows exact fields/state bases and array
elements, stops at references/raw pointers, and fails closed on unknown or cyclic
storage. It grants no layout or borrow authority. Body and memory-store guards
also reject byte transport before identity or memcpy shortcuts; copying a
checked borrowed address is not copying its object.
Placement asks the inline-storage exclusion only for candidate Load/Move or
nonordinary Construct transfers. Calls that return opaque borrowed referents
do not materialize that referent and do not require an inline layout merely to
publish their checked address. This preserves erased-reference operations
without admitting erased objects as value storage or relaxing hierarchy checks.

The isolated explicit copy through an evaluated base-reference Loan passes
independent verified source/MIR and native O0-O3 checks. The existing C++20/23
consumer rejects that exact operand with its incomplete generic destination/
cleanup-schedule diagnostic; the gate reproduces both failures explicitly.
Other generated hierarchy transfers keep their supported C++20/23 comparisons.
Normal move-chain cleanup and virtual failure after a move require exact,
exactly-once numeric destructor traces without observing destructor dispatch.

#### Guarded Native Dispatch Promotion

At O2/O3, the LLVM backend may promote a bounded indirect dispatch site to
pointer-guarded direct calls before ordinary LLVM inlining. The candidate
inventory comes only from actual constant tables emitted by `Dispatch::table`;
`loadCall` associates the physical slot load with its verified root. Every
direct edge compares the currently loaded callee with the exact existing
adjustment thunk and passes the original receiver, result and failure channels.
LLVM's call-promotion utility repairs the control flow and result merge. The
original indirect call remains as the fallback, including for an unlisted
active phase or view. This does not create MIR/HIR instances or change virtual
selection, lifetime, receiver adjustment, evaluation order or cleanup policy.

The initial cost boundary is at most four distinct candidates per site, four
sites per function and sixteen per module. Within one active class, logical
views share an adapter only when its root ABI, implementation identity and
receiver byte adjustment are identical. Every view is still independently
planned and validated before consulting this cache; different adjustments
retain distinct adapters. Promotion compares these exact emitted pointers,
without assuming runtime view or table equivalence. Each candidate and its immediate
implementation bodies total at most 128 LLVM instructions. Different physical
signatures/calling conventions, indirect invokes, personality-bearing bodies,
volatile/atomic callee loads, operand bundles, tail calls, convergence,
nonduplicable operations and returns-twice functions remain unchanged.
Ordinary LLVM inlining still owns further expansion. O0/O1 do not promote calls;
there are no guessed branch weights, `!callees` exhaustive-family assertions,
vptr invariance or added alias/effect promises. Temporary inventories are
removed after the decision so repeated emission does not promote a fallback
again. Mixed small polymorphic loops are the motivating family, not a source
name match; runtime and code-size acceptance remain measured obligations.

`llvm_dispatch_layout` checks admitted/rejected shapes, retained indirect
fallbacks and O0/O3 native effects while the slot changes between calls and an
unlisted callee executes. `llvm_dispatch_execution` retains phase, multiple-base,
replacement and cleanup controls, and adds mixed user-record sums with a
checked arithmetic failure after successful calls.

#### Lifecycle Dispatch

The backend-neutral lifecycle-dispatch contract, by owner decision on
2026-10-27, is "destructor's own class". While a destructor of class `C`
runs, a virtual call on `this` resolves as if the object's dynamic type were
`C`. That covers direct calls and calls through helpers the destructor
invokes on `this`. The rule holds from the destructor's entry, through its
body and the cleanup of `C`'s own fields. A destroyed derived part is never
reached. Each base's cleanup then runs under its own class, and so do
constructor rollback and owner-selected complete cleanup.

MIR owns the transition. Every source destructor of a polymorphic class
carries `MirDestructorDispatchState{activeClass}`, with the active class set to
the destructor's own class. The verifier requires that record exactly for
those destructors; the record entered the serialization at `mir-v117`. The
LLVM cleanup recipe installs the recorded class at each class step that
still has observable work; it never selects a destructor's phase itself.
`NativeLifecycleDispatch` witnesses each `DestructorDispatchObservation`
under that record. Only a destructor without the record would stay gated. An
abstract phase that selects a pure member stays `PureDispatchState`.

Constructors already follow the symmetric rule. This records existing
behaviour; it is not a new decision. `MirConstructorDispatchState` activates
the class under construction once its state-bearing base completes, or at
entry when there is none. Both backends lower it.

**Known C++ backend defect.** The C++ backend runs GTI cleanup as explicit
cleanup sequences while the C++ object is still whole. Base destructors and
constructor rollback therefore dispatch to the most-derived override, into
destroyed or unconstructed state. A minimal case shows it: `~Base()` reads
`this.read()` after `~Leaf()` has set Leaf's state to `-1`. The C++ backend
observes `-1`, while the contract selects `Base::read` and observes `1`. A
three-level trace gives `35353` on C++ against `35241` under the contract.
With a `std::unique_ptr` field in the derived class, the same shape stops the
C++ backend with an internal compiler error. Under ADR 031, C++ is not an
oracle for this shape, and the C++ backend is unchanged for now.
`llvm_dispatch_execution` profile `lifecycle-dispatch` checks independent
expected values at native O0-O3 and pins the divergent C++ results in
`CPP_DIVERGENCES`, so that a C++ fix is reviewed there. Shapes where the
observation does not change a result keep their C++20/23 comparisons.

Pure observable active states remain separately pending. Resetting a unique/shared handle to an ordinary record is
not in-place replacement of that record: its exact static pointee recipe retires
the allocation, including inline hierarchy fields. Canonical recursive recipe
and dynamic-cleanup checks still run before helper publication.
Exact pure GTI requirements may supply ABI-only owner/root/signature metadata
without an executable body. That per-use declaration witness does not excuse a
demanded concrete definition or promote the declaration family. Nonpure targets
and every reachable active state retain their independent preflight and demand.
Reference initialization presents its selected address using the destination's
exact class-reference type before storing it. The original complete-object loan
is unchanged; loading and forwarding an already selected interface/base alias
does not apply the offset again.
Ordinary source-function reference returns use the same selected-address
projection at the return boundary. Admission binds the actual `CallResult`
producer, result definition, loan and declared reference type/access; escaping
`Return` loans retain their verified origin and are not object-byte transfers.
Exact unique/shared owner-borrow capabilities publish their checked pointee
address through the same mechanism. Owner-handle representation does not grant
construction, cleanup, virtual reference-result ABI or by-value hierarchy
transfer permission. `examples/llvm/borrowed-hierarchy-owners.gti` exercises
readonly/mutable interface returns, nonzero concrete-base views, forwarding,
unique reset and exactly-once destruction; shared/failure variants are registered
in the same execution harness.
`llvm_dispatch_execution` owns real public native O0/O3 execution, supported
C++20/23 comparisons and artifact-preserving exclusions, including the shipped
`examples/llvm/inheritance-and-dispatch.gti`. A nested mutable-reference chain
has verified source/MIR and native execution evidence but both existing C++
standards reject its complete text vocabulary. The gate records those failed
comparators explicitly rather than counting them as execution passes; all
supported alias/base/method cases retain both comparators. The self-contained
failure-cleanup guard checks an exact digit trace and preserves only the original
failure/code/source/exit. A deliberately wrong expected trace must produce a
secondary failure and be rejected by the same positive assertion. The guard
uses checked scalar arithmetic so its failure oracle is independent of a
library assertion wrapper. Sealed virtual calls no longer force dormant
private standard-library type inventories into executable admission; reachable
library operations still require their own representation and operation proofs.
The loop fixture proves correctness. Measure dynamic-call cost and
allocations in optimized workloads on affected ABIs, including hosted
and standard-library consumers where applicable.

`Abi` centralizes signatures for definitions, calls and future adapters:

| Private GTI ABI v1 shape | Transport |
| --- | --- |
| Failure-free scalar/reference result | Direct scalar/selected address result. |
| Address-only result | Explicit result-storage pointer; native `sret` is not assumed. |
| Failure-capable function | `i1` success status; optional result destination, then failure destination. Result storage is published only on success. |
| Failure destination | `{ gti_failure_record_v2, artifact-descriptor pointer }`; copied owned message, pinned immutable descriptor. It is written only on failure. |
| Instance receiver | Explicit receiver address after result/failure destinations. |
| Caller attribution | Exact site index and pinned artifact pointer, after receiver. This is attribution, not permission to originate a failure. |
| Ordinary arguments | Source order, scalars/addresses directly and address-only values through already-staged storage. MIR owns moves, loans, cleanup and publication. |

For optimized whole-program code, a private direct-call function may transport
an integer (up to 64 bits), `float`, or `double` result alongside its success
flag in an LLVM aggregate return. The ABI planner marks eligible scalar result
destinations; the transformation independently requires every result-address
use to be an ordinary store immediately followed by a successful return, with
a store on every successful return. It rejects result-address reads, escapes,
early/volatile/atomic publication, indirect/address-taken targets, and open
signatures. Callers store the returned value only on the successful edge;
failure leaves their destination untouched. This removes private scalar
out-parameter traffic without changing MIR failure, cleanup, or public/native
calling contracts. O0 retains the original convention.

This table describes the **implemented** convention, not a final long-term
failure-transport decision. The reviewed
[C04 evaluation](../plans/archive/implementation-sequence.md#c04-failure-transport-evaluation)
compares current status propagation with native unwinding before dependent
callable/worker ABIs are extended. No transport change is implemented by that
approval; definitions and calls continue to agree on the convention above.

Whole failure-channel propagation uses a `Failures`-owned, DataLayout-sized
`llvm.memmove`, including the inline message and artifact pointer. Channels are
plain ABI storage, not GTI owners; this operation does not perform a source
copy or transfer a loan. Overlap-safe movement preserves the previous
load-before-store behavior without materializing the message array as aggregate
SSA values. The publication and cleanup edges remain MIR-owned and unchanged.
Emergency containment initializes the envelope's version/reserved fields and
bulk-copies each complete primary/secondary record into its distinct destination;
it likewise avoids materializing the two message buffers as aggregate values.
One internal cold, non-inlined terminal helper per emitted module constructs
that emergency envelope. The caller passes the two live channels; the helper
copies both records and their artifact identities into the existing runtime
handoff. Its non-returning contract follows the terminal runtime service, not a
new assumption about user cleanup. No `nounwind` promise is added. Keeping the
envelope in this helper prevents terminal-only dynamic stack storage from
forcing frame setup on ordinary successful cleanup paths; GTI body inlining
policy is unchanged.
The failure-cleanup enter/check/leave runtime declarations carry LLVM's `cold`
cost hint: they execute only during defined-failure propagation, not ordinary
successful cleanup. This allows target block placement and frame shrink-wrapping
without attaching a guessed weight to a source value or forcing an inlining
decision. It adds no `nounwind`, `noreturn`, alias or memory-effect promise;
ordinary startup/thread-local services do not inherit this classification.

Private GTI functions use `__gti_native_v2_fs1_<digest>` when their concrete
instance has a stable identity. Constructors, destructors, closure bodies,
record initializers, pointer adapters and LLVM record types use the same
suffix within their respective name spaces. Unrepresentable or ambiguous
instances retain the build-local numeric suffix. C linkage, imported bindings,
explicit module symbols and the executable entry point keep their existing
names. Only the sealed lowered program supplies these identities to LLVM.
Declaration planning retains source spans as private metadata and records
definition obligations before body emission, enabling recursion without name
lookup or upstream access. Unlowered required definitions cannot be emitted as
an object. Execution ABI version 2 is an internal invalidation identity, not a stable
public GTI binary ABI. No `nsw`, `nuw`, `inbounds`, `noalias`, `nonnull`,
`noundef`, lifetime or dereferenceability promises follow from these plans.

Version 2 adds the inherited-cleanup context runtime dependency without changing
ordinary value argument/result channels. A function enters one thread-confined
scope when its first defined failure begins a verified cleanup chain and leaves
it when propagating or containing that failure. Failed-operation edges check the
incoming primary before any callee-local cleanup; generated aggregate cleanup
sequences retain the same scope after their first failure. A body whose every
failure chain executes no instruction and only propagates, contains, continues
or jumps enters no scope: nothing inside such a chain can observe the context.
Permission-only instructions without lifecycle transfers also qualify; they emit
no runtime operation. A generated terminal source-destructor recipe without
children or allocation release likewise returns its first failure without
entering a scope that no subsequent cleanup could observe. Both paths retain
the incoming-secondary-failure check and exact record propagation. Aggregate,
recursive, allocation-releasing and native-unwind cleanup retain their scopes.
A binding drop with an exact inert recipe (no active cleanup, destructor,
children, array/recursive/dynamic cleanup or owner release) only retires local
activation state and also needs no scope. Additional lifecycle transfers keep
it outside this case. In the status ABI, a body with no observable failure
cleanup reuses its caller's failure destination for propagation records.
Successful paths never consume that output; a failed path still performs the
incoming-secondary-failure check. Bodies that run cleanup retain independent
primary/secondary buffers, as do native-unwind bodies. This removes fixed-size
stack buffers and copies from ordinary forwarding helpers without changing
failure identity, order, diagnostics or the ABI signature.
 Nested scopes cannot
replace the earliest record/artifact, and a secondary failure takes the existing
emergency protocol immediately. The runtime borrows the record only for that
synchronous scope; no allocation, public type recognition or successful-call
TLS lookup is required. Function names include the execution-ABI revision;
private global/body helper names retain their independent `v1` spelling.
The module execution-ABI identity owns whole-program invalidation.

The hosted/source checks exercise this context through ordinary source classes
and an explicitly transformed standard-library cleanup fixture. Because the
legacy runtime emergency endpoint can throw for a managed worker, programs with
managed task adapters keep this context in generated thread-local state and
publish a worker emergency to the worker sink with status abandonment, as
described under the native worker adapters. The context mechanism does not
select status returns versus native unwinding.

Native C planning is separate: exact scalar/pointer signatures and required
narrow signed/unsigned extension attributes are applied identically to calls
and declarations. Aggregate arguments and results require target-specific
classification and bidirectional C oracles. Field offsets alone cannot
authorize passing a C record in registers.

The runtime bridge declares only actual, versioned C services: TLS begin/drain,
failure validation, terminal ordinary/cleanup reporting and allocation abort.
It models text views and all required v2 failure/v1 descriptor records and
checks them against native C layout in tests. Initial containment uses the
existing `gti_rt_failure_terminate_v2`, not C++ exception transport. The new
`runtime_execution.h` begin/drain C hooks preserve startup/shutdown operations
when present in the sealed plan; O-LLVM-06 adds typed TLS storage and the C
registration bridge described below. Backend policy cannot remove a verified startup operation merely
because it considers that operation unnecessary.

`runtime_abi_inventory` asks Clang to inventory **every active C declaration**
in all runtime C headers, with exact signature, canonical parameter types,
symbol/version, header ownership, resource/failure/callback family and attached
contract comments. Its target-specific JSON is retained in the build as
`gti_runtime_abi_inventory.json`; new unclassified headers or missing services
fail the gate. This tooling does not enter the backend. The five legacy
`@runtime` bindings accepted by semantics remain explicit adapter obligations:

| Binding / GTI signature | Real C service / remaining adaptation |
| --- | --- |
| `stdout.write`: `void(text_view)` | `int32_t gti_rt_write_stdout(gti_c_string_view)`; C aggregate classification and checked write-failure conversion. |
| `stdin.read_byte`: `int32_t()` | `gti_rt_read_stdin_byte`; direct scalar status/value. |
| `file.open_read`: `int64_t(text_view)` | `gti_rt_open_file_read(gti_c_string_view)`; C aggregate classification. |
| `file.read_byte`: `int32_t(int64_t)` | `gti_rt_read_file_byte`; direct scalar status/value. |
| `file.close`: `int32_t(int64_t)` | `gti_rt_close_file`; direct scalar status/value. |

Those legacy unversioned C services are recorded as such, not relabeled v1.
Most current library operations already call source-defined wrappers over C
services. C++ inline/template helpers in `runtime.hpp`, `runtime_thread.hpp`
and the C++ preamble are **not** linkable C entries; typed lifetime, ownership,
thread handoff and synchronization require verified lowering and explicit
native bindings where needed.

The object test emits data and minimal C-ABI identity/call oracles, atomically
publishes and rereads the actual bytes, then links a separately compiled C
consumer through `NativeLinkRequest` at all four optimization levels. These
are infrastructure oracles, not a fake GTI `main`, instruction lowering, or
proof that a GTI program executes with LLVM. Separate O-LLVM-04 execution gates
now exercise real GTI scalar programs through the public backend.

### LLVM Scalar Execution

Native scalar returns consume the MIR-owned return-conversion proof and the
existing scalar representation converter. A permitted implicit initialization
conversion occurs before either a direct ABI return or a full-width result
outslot store. Exact returns add no conversion; non-scalar return authority
remains independent. These context-free conversions add no failure outcome,
while explicit checked casts keep their existing guards and source sites.
Cleanup and failure routing stay in MIR, and a failing invocation never
publishes a success result. Scalar-return fixtures compare runtime and existing
constexpr results and test both direct and may-fail ABI paths.

The native backend emits verified MIR scalar bodies directly, without C++
representation helpers or a second semantic analysis. `body.cpp` owns body-local
SSA/place materialization, edge arguments, direct calls, return publication and
MIR-selected failure continuations. `scalar.cpp` owns primitive representations
and instructions; `failure.cpp` owns immutable source descriptors and the
versioned failure channel. All are private consumers of the same session.

The admitted profile includes fixed-width integers, bool/char, binary32/64,
integral scoped enums, concrete generic scalar functions, ordinary recursion,
local scalar and staging slots, branches/short-circuit flow, switch and loops.
PHIs are declared before predecessor emission, and bodies emit in reverse
postorder so dominating SSA definitions are available. Edges carrying arguments
use transfer blocks, preserving distinct edge values even when a branch or
switch shares both endpoints; place-copy arguments execute only on that edge.
Scalar namespace/static
storage and ordered scalar initialization are implemented as a prerequisite of
the ordinary numeric and panic wrappers; no class layout or lifecycle support
is inferred from that overlap with O-LLVM-05/06.

Native functions use the centralized private ABI. A failure-capable direct call
returns status, never unwinds through LLVM/C++, and loads/publishes its result
only on its success path. Checked arithmetic guards originate only an exact
authorized, nondischarged MIR outcome and branch to its selected Invoke failure
edge. Signed and unsigned overflow are checked; division/conversion/shift guards
dominate potentially undefined LLVM operations. Signed minimum modulo -1 selects
a safe divisor and produces zero. Wrapping, saturation and overflow predicates
use separate intrinsic modes.

Checked add, subtract, multiply and negate retain their non-poisoning LLVM
overflow detector. A separate arithmetic result carries `nsw` for a signed
computation or `nuw` for an unsigned computation. It is computed alongside the
detector to permit shared machine arithmetic, but only the successful
continuation may consume it. Overflow can make that unused result poison on the
failure edge; it cannot poison the independent detector or failure cleanup.
This relies on LLVM's [deferred poison semantics](https://llvm.org/docs/LangRef.html#poison-values),
not speculative permission for trapping division or memory operations.
The flags apply at the computation width, before any separate checked narrowing.
They express GTI's successful-execution invariant; they do not replace the
detector, change failure routing, or apply to explicit wrapping, saturation or
overflow-predicate operations. This preserves facts for LLVM's ordinary range,
induction-variable and loop optimizations instead of feeding them the overflow
intrinsic's wrapping result lane.

Successful integer squares also retain a bounded result postcondition. For
`k*x*x`, where `k` is a positive constant and the first product is already
nonwrapping, the upper bound is `k*floor(sqrt(MAX/k))^2`. The backend computes
this bound with integer arithmetic and emits an assumption only after the
original overflow guard succeeds. It applies to ordinary signed or unsigned
integers through 64 bits. Operand identity must be explicit SSA identity or
repeated ordinary loads on one unchanged, nonsynchronizing path; intervening
writes, opaque calls, volatile/atomic accesses, and differing addresses reject
the memory form. Explicit wrapping products do not qualify. This lets LLVM
remove later redundant bounds and overflow checks, including small offsets
after a square, while preserving the original overflow and cleanup behavior.

After the normal LLVM optimization pipeline has used those facts, a final
arithmetic canonicalization reuses an existing overflow intrinsic's result lane
for an identical flagged add/subtract/multiply. The intrinsic must dominate the
replaced instruction; operand identities and integer widths must match.
Add/multiply may commute, subtraction may not. The transformation preserves the
overflow predicate and failure control flow. When SimplifyCFG merges checked
results, it can instead form a result PHI from matching checks on **every**
incoming edge; an incomplete match changes nothing. If InstCombine replaces a
constant arithmetic detector with an integer-range comparison, the pass may
reconstruct the overflow intrinsic only when LLVM `ConstantRange` proves the
comparison exactly equivalent over the full integer domain. Both success and
failure predicates are supported. A wrapping constant bias may be translated;
a bias with no-wrap flags, an approximate range, a different operand or a
non-dominating comparison is rejected. New detectors are restricted to the
result's block or its immediate, uniquely entered successful successor. For a
merged result, the comparison must guard that incoming edge directly. Checks
before intervening conditionals or loop traversals are left unchanged, avoiding
speculation from a rare arithmetic path onto a frequent guard.

Direct reconstruction additionally requires a nonzero wrapping bias in the
comparison; an already-cheap single comparison is preserved unless reconstructing
it enables complete PHI-edge result reuse. On the measured AArch64 target,
fusing simple conditional increments changed dependency scheduling and slowed
a counting workload despite reducing instruction count. This conservative
structural boundary is independent of types, public names and workloads; it
is not a universal target profitability model.

This avoids duplicate machine arithmetic after LLVM's result merging and range
canonicalization. Operand matches are rechecked after replacements, and cached
LLVM analyses are invalidated before sanitizer instrumentation. Reconstruction
only speculates non-trapping integer arithmetic; it neither adds failure edges
nor permits removing them. Signedness, wrapping behavior and source cleanup
remain unchanged.

When verified MIR has discharged an exact local failure outcome, the backend
also preserves that detector's falsehood with `llvm.assume(!detector)`. Only an
explicit discharge consumed through the verified lowering boundary permits the
assumption. Merely finding no origin is insufficient, live checks remain, and a
constant true detector contradicting its proof is rejected. No alias, memory,
fast-math or speculative safety guarantee follows from either mechanism.
Floating operations use ordinary IEEE LLVM operations under GTI's fixed nearest-
ties-even/gradual-underflow environment, with no reassociation or contraction;
NaN comparisons and truncation-before-range-check conversion are explicit.

Failure descriptors retain canonical bytes, artifact identity and source/outcome
tables. Every local origination calls one cold, noinline module helper,
`__gti_failure_originate_v1`, with the exact outcome, site and descriptor; it
writes the v2 record (including the descriptor's identity and the zeroed message
buffer) and pins the descriptor in the channel. Keeping that fixed-size fill out
of the checked body leaves a small checked function within ordinary inlining
cost. Panic capture follows the helper on the same edge. Channels carry a copied v2 record and its pinned descriptor through
propagation and shared continuations. Containment uses the runtime C reporting
boundary; class cleanup uses the same channels and emergency envelope as
described below. Plain `std::panic(string_view)` is
source-defined and forwards caller attribution through ordinary direct calls.
The scalar-ABI `gti_rt_failure_capture_panic_bytes_v2` is a thin form of the
existing bounded UTF-8-aware capture operation, not a foreign aggregate ABI
guess. Formatted panic and the currently formatting-based `std::assert` wrappers
still require their later class/storage/text families; scalar conditional
assertions calling plain panic need no new intrinsic.

Hosted `main` is emitted from the sealed NoArguments startup body and operations,
not manufactured from a special source example. Its program-initialization call,
entry call, exit value and containment are ordinary MIR. TLS begin/drain execute
when present in that plan (the current producer includes them when TLS storage
exists). The places/text profile below adds passive projections, references and
arrays; the class profile adds ordinary owning class arguments, cleanup and
TLS. Private ownership capabilities, indirect/virtual dispatch, general native
calls and native debug information remain explicit limitations. No mixed-backend
fallback is used. C++ stays the default.

The owned-argument bridge derives one native C signature from target
`int`, `char**` and `size_t` facts, keeping raw host inputs out of GTI parameter
bindings. Its count checks and byte-view helpers match exact verified startup
operation identities. A zero count permits a null argv without reading it;
positive counts require the host C contract's valid, non-null, NUL-terminated
strings. Counted views are copied by the already selected GTI constructors.
The real source-defined vector/string closure executes through the public driver
at O0-O3, including empty, multiline and UTF-8 arguments. C boundary tests also
exercise zero/null argv and negative counts with original main attribution.
The generated index update is ordinary verified arithmetic and assignment.
Construction-failure and secondary-cleanup execution remain separate promotion
obligations; successful argv tests do not establish them.

Hosted returns preserve GTI's portable status policy: values from 0 through 255
are returned unchanged and every other `int32_t` result becomes status 1. This
normalization applies only to the sealed startup `ReturnEntry`, never to an
ordinary GTI function return. The four source-location literal operations read
their sealed caller metadata directly; text retains its UTF-8 byte extent and
line/column retain their exact unsigned values. The source-defined owning
`source_location` wrapper composes these operations with independently admitted
string storage and checked references; its runtime case is tested separately
from isolated literals. Neither case establishes full hosted-library closure.

An unsafe source call's repeated permission marker on a scalar materialization
can be admitted only through the exact checked `CallResult` loan. The current
witness requires an unprojected loan place and a unique earlier same-block
source GTI call with matching HIR identity, result type, reference access and
unsafe contract. The call and callee body remain independently admitted; raw,
foreign and intrinsic operations do not inherit this witness. MIR loan-flow
verification still establishes active access. Possible owner origins never
substitute for the returned runtime address.
The same producer proof admits a direct same-block `CallResult`-to-`Return`
loan transfer when its complete dependencies, access, type and HIR identity
are unchanged and the return terminator consumes that exact escaping loan.
It does not authorize constructing a reference from a possible owner address.
A direct borrowed argument may stage that same live result into a read-only or
mutable reference parameter. It requires the exact unprojected loan place,
reference type/access, source producer and explicit argument input; owned,
temporary and receiver input forms do not enter through this proof. Normal MIR
call-input and loan-flow verification still prove the selected consumer and
loan lifetime. Staging forwards the result address without copying the referent
or adding a drop obligation. The unrelated user-type fixture and malformed-input
controls accompany the vector-clone regression. Mutable class arguments verify
write-back to the selected second object and exact destruction. A later-argument
panic verifies that the consumer is never entered and that local/TLS cleanup
precedes hosted reporting through the existing C observer. This no-argument
failure case is separate from pending owned-argv cleanup evidence.

An ordinary unsafe source reference return may also cross one immediate
`Invoke` success edge. Its checked `CallResult` loan names a unique typed call
result; that SSA definition must identify the exact last live call in the
predecessor, whose normal edge targets the return block. The complete escaping
`Return` dependency and access remain unchanged. Failure cannot enter the return
block or publish a result. Readonly and mutable unrelated user-type relays check
selected-owner identity, write-back and exact destruction; a panic relay checks
original attribution and local/TLS cleanup. Load and argument staging continue
to require their same-block producer.

A direct fundamental text return has a distinct bounded witness: its source call
publishes a `Stored` dependency and an SSA text value, then the return
publishes that exact value with the unchanged escaping `Return` dependency.
Only fundamental `StringView` and `CString` values enter this proof; owning values, parent-
derived stored carriers and other borrowed-value families remain outside it.
The direct ordinary unsafe source producer, complete owner dependencies and
live ordering are verified. The producer is in the same block or the immediate
`Invoke` success predecessor, where its typed SSA definition names the exact
last live call and the failure edge cannot publish the return. The return never
reconstructs a view from an owner address or recalculates its byte extent. Primitive-owner tests
keep the raw data address independent, distinguish different C-string addresses
with the same witness, and preserve embedded NUL bytes in counted text. A
failure-capable relay also checks original panic attribution, an unentered
consumer, and local/TLS cleanup through the existing hosted observer.
Raw text construction uses the same exact value/dependency return proof.
Its producer must satisfy the centralized `textAddressResultLoan` query for
`TextViewFromAddress` or `CStringFromAddress`, including the raw character
address, counted extent where present, ordered readonly owner witness and
checked loan identity. Native owner representation admits passive witnesses or
the same class boundary as raw references: a unique concrete class or struct
instance without compiler capability or foreign ABI layout, including a
complete polymorphic one through its exact dispatch metadata, or an interface or
abstract view of an owner with dispatch metadata, or mutex storage. The owner
address is an independent lifetime
witness; no owner bytes are read or copied. An unrelated owning user class
checks both text forms, selected-owner identity and exact resource
destruction; source escape, movement and mutation and unsupported witness
layouts remain rejected.
Raw and declared-unsafe source authority cannot substitute for one another;
both retain dedicated forgery controls. Parent-derived stored carriers and
unsupported owner representations remain outside this return proof.

Raw references to primitive or ordinary, independently represented native
class objects may use passive or ordinary native class lifetime witnesses.
One structural predicate covers both roles; their types and addresses remain
independent. Polymorphic, abstract, inherited, opaque, incomplete, union and
foreign-record class shapes do not enter through this extension. The centralized
`rawBorrowResultLoan` verifier query supplies the exact parent, origin and access
contract. The evaluated raw pointer supplies the physical address, even when
the witness owns a different address. This does not prove pointer membership,
admit other pointee layouts, or add runtime checks or alias promises;
the unsafe caller retains its alignment, initialization and lifetime obligations.
Raw assertions and unsafe source calls share exact earlier-live-producer and
direct-return transfer checks, but retain separate authority checks. Replacing
one permission family with the other cannot authorize a checked loan transfer;
the former broad passive-loan exemption is subsumed by those producer proofs.

### LLVM Bounded SIMD Execution

`simd.cpp` lowers the six verified floating-array capabilities for addition,
subtraction, multiplication, division, ordered equality and ordered less-than.
The MIR verifier owns their exact trusted intrinsic identity, float/double lane
shape, 1–64 matching extents, read-only input loans and mutable output loan.
The backend consumes those facts without recognizing public wrapper names.

The emitter loads both complete inputs before writing an output lane, uses
strict floating LLVM operations without fast-math/alias/alignment promises,
and stores comparison results as canonical byte masks. The target pipeline can
keep vector operations or scalarize them; lack of vector hardware does not
change the accepted source profile. Source-defined SIMD construction, indexing,
mask reductions and scalar reductions retain their ordinary MIR meaning.

`llvm_simd_lowering` checks representation and malformed-contract controls;
`llvm_simd_execution` checks strict native scalar oracles at O0–O3 and explicit
scalarization. `llvm_simd_source` requires real GTI arithmetic/masks/reductions,
lexically attributed lane and copy-range failures, semantic rejection and
preservation of existing destinations. Both Darwin AArch64 and Linux x86_64
are required. Check copy-range bounds independently of arithmetic admission.
A core-only probe covers only part of the source contract.

### LLVM Places And Counted Text

`places.cpp` owns body-local storage, selected loan addresses and evaluated
projections. Addresses are computed at their MIR stage, never hoisted or
recomputed from possible owner origins. Reference results use the ABI planner's
reference type, including pointer result destinations on checked-call success.
Verified permission/availability operations erase; no runtime loan manager or
LLVM alias attribute is inferred from source mutability.

The current added profile admits passive fixed arrays of primitive values or
raw pointers (including nested pointer slots and pointers to non-passive objects),
their multidimensional projections, by-value snapshots, primitive/array
references and constrained fixed-array range operations. Array bounds compare
the evaluated index before address selection or access. Constant global arrays
consume sealed recursive constants; dynamic initialization keeps MIR order.
Pointer elements store address bits at the target pointer size and alignment;
copies do not access or extend the lifetime of their referents. Expired-pointer
copies remain inert, while dereference, mutation and escape retain the existing
semantic provenance and unsafe obligations. Pointer-only array storage does not
admit by-value referent layout or array value equality. The registered
`llvm_raw_pointer_array_execution` gate retains the primitive-array control and
covers ordinary user arrays, the unchanged nested native slots fixture, exact
bounds-failure cleanup, strict-audit inert copies and artifact-preserving
rejections at LLVM O0-O3, with existing C++20/23 behavior as an oracle.

Read-only and mutable references to integral enums, including reference returns,
use the exact enum identity in the sealed integral inventory and its underlying
storage layout. This selected-address rule does not broaden enum-array or raw
memory admission. An integral-enum payload field uses the same reference rule,
but its enclosing payload storage remains independently gated by O-LLVM-07;
combined payload-field execution evidence is still required.

Counted byte views retain embedded NUL, UTF-8 bytes and their byte count. Text
literals, storage, PHIs and ABI values share the session's one text-view type.
Size/empty/index operations and byte equality require no heap allocation;
equality checks counts and never touches data for an empty view. The text loop
and array accesses add no `inbounds`, `noalias` or overflow promises.

Raw primitive/nested addresses, null state, casts through `void*`, pointer-slot
references, raw indexing, arithmetic and signed element differences use the
evaluated MIR operands. Integer-plus-pointer preserves source evaluation order.
Checked address assertions retain verified witness loans while returning the
selected physical pointer, never the witness's address. Checked erasure uses
the exact `ErasedObject` capability declaration identity; ordinary classes with
similar names gain no representation support. O-LLVM-09's represented-erasure
generalization includes cleanup-free integral enums: mutable restoration writes
the original enum place, read-only restoration preserves its access, and an
unrelated enum value remains untouched. This supersedes the earlier native
rejection of that shape; it does not admit a forged erased capability or relax
the source escape, overlap, or read-only rules. The opaque referent has no
by-value object representation. Restoration/return publication retains exact
source, producer, type and access facts. Ordinary unsafe GTI functions remain
calls to their inventoried source bodies, not intrinsic substitutions.

Literal storage includes a final NUL byte without changing counted length.
The C-string call-input adaptation requires a complete NUL-free source literal
or an immutable local alias traced to that literal. Dynamic views and embedded
NUL values reject before artifact publication. Current frontend call matching
is broader than the documented C-string rule; the native backend deliberately
does not copy the C++ backend's unchecked `.data()` conversion. Resolving that
frontend/MIR contract discrepancy is a separate prerequisite for broader
C-string argument admission, not authorization for an implicit conversion.

The registered profile and installed-consumer gates cover macOS arm64 and
Linux x86_64. A self-checking 256-element/1,048,576-round update workload on
macOS measures C++23/O3 at 85.19 ms and LLVM O3 at 77.27 ms (5 warmups,
20 samples); executable sizes are 33,440/33,512 bytes, direct builds
0.203/0.120 seconds, and peak compiler RSS 73.2/98.8 MB. The workload has no
GTI heap-allocation operations; process-startup allocation was not measured.
This is one bounded workload, not a general backend speedup claim.

Integral-enum/other nonprimitive array/reference composition and fixed-array value
equality remain explicit preflight limitations. Scalar equality does not imply
an array element comparison implementation. Ordinary class execution is described
below; private owning storage, payloads and native calls remain later milestones. Source restrictions
are unchanged: explicit array-reference declarators and conditional lvalue
initialization are not added by backend work. Constrained range references to
fixed arrays are the implemented source entry point for whole-array borrowing.

### LLVM Classes, Lifecycles And Storage

Ordinary non-polymorphic classes with no bases or special representation may
encode destructor activation in a direct raw-pointer field. The bounded proof
requires every data field to be a raw pointer and the complete source destructor
to be `if (this.field != nullptr) { ... }`, without an `else` or preceding/following
statement. No standard-library name, field count, allocation policy, or thread
capability grants eligibility. Semantics records the resolved field identity as
`inactiveDropPointerField` in `ClassLifecycleInfo` before executable body analysis;
concrete HIR and MIR preserve it. `requiresActiveDropState` remains true: logical
cleanup ownership is independent of whether the representation needs a byte.
MIR independently follows the destructor with that field known null and requires
a terminating path containing only the field observation, inert scalar operations
and empty lifecycle boundaries. Effects, calls, failure, uncertain branches and
cycles invalidate the witness. The witness is serialized in `mir-v121`.

LLVM omits the separate byte for this witness, uses the pointer for cleanup
observation, and nulls it after transferring all fields to a move destination.
A null live value and a retired value need not be distinguishable because their
complete cleanup effects coincide. This is not an object-liveness test: all
logical fields still transfer when the marker is null, including non-null data
in another pointer field. All fields are passive, so no child obligation
is hidden by this equivalence. Construction rollback remains authoritative:
only completed objects acquire a cleanup obligation, and constructor failure
does not invoke the incomplete object's source destructor. The null marker is
not a replacement for tracking partial construction.

Cleanup invokes the exact destructor on the original receiver. Its fields remain
unchanged by the compiler during the source body; the marker is cleared on both
successful and failed return before observing or propagating failure. The private
native-unwind evaluation path likewise clears it on its landing edge. Destruction
requires exclusive access and writable backing bytes throughout cleanup, and a
failed lifetime end never permits a retry. These existing contracts justify the
retirement store without introducing alias exceptions or moving the source body
to a temporary receiver. Arrays, nested fields, captures, payload alternatives,
raw relocation, thread transport and container elements use the same selected
type layout and recursive lifetime transitions, at every optimization level.

The source shared and weak owners expose their existing null-release behavior
with an explicit destructor guard. Both occupy two pointer lanes (16 bytes on
the supported 64-bit native targets), including array stride. Unrelated pointer
owners receive the same optimization; effects on the null path, owning fields,
bases and polymorphism retain the existing active byte. C++ retains its existing
representation. Native layout queries must consume the physical witness rather
than deriving a byte from `requiresActiveDropState` alone.

The O-LLVM-06 execution profile admits exact concrete, non-polymorphic,
classes, including immovable and concrete generic classes. `layout.cpp`
owns target-native field offsets and an additional active-state byte only when
the sealed class requires source-destructor state. Class values travel as
addresses through the private GTI ABI, not native C aggregate registers.
`places.cpp` projects fields by exact symbol identity. Constructor entry Stored
loans publish reference-field addresses rather than copying referent contents.

`body.cpp` emits selected constructors, direct methods, field/static initializer
bodies and explicit lifecycle transitions. `placement.cpp` plans a single
physical destination for each fresh construction/call result, following exact
MIR Initialize, Return, prepared-argument publication and aggregate-element edges.
Caller result destinations propagate through nested fresh returns; class fields
and fixed-array elements are constructed at their final address. This is not
optional named-return elision: a Copy/Move operand remains an explicit transfer,
and no named local is aliased to the caller's destination. Conflicting fresh
destinations fail closed. Class-containing arrays carry addresses, not LLVM SSA
aggregate snapshots. Their projections use the same typed address engine as
classes; a raw-pointer value must still be materialized as pointer storage when
its MIR place selects that value rather than its pointee. Copy operands
snapshot their values at the MIR stage, before a later argument can mutate the
source. Already-staged class parameters retain their prepared storage address.
Every `CallInput` with a destination publishes into that exact MIR place before
activating its prepared-parameter obligation. Address-only class results then
refer to that storage, so failure of a later argument and successful transfer
to the callee observe the same object. Merely activating the obligation without
populating its destination is invalid, including for moves from named locals.
Ordinary, direct/braced/designated construction, generated copy/move transport,
fresh immovable returns, returned movable values, replacement cleanup and fresh fixed arrays of immovable class
objects use the same operations; no native representation destructor runs GTI
cleanup. In-place scalar assignments use the existing promoted arithmetic and
checked conversion implementation before publishing the updated value.

`lifetimes.cpp` caches native move-state and cleanup helpers by exact layout or
sealed drop recipe. It follows the explicit source destructor and reverse field
or array-element cleanup order. Source state and body-local obligations retire
before invoking cleanup. A first ordinary cleanup failure drains remaining
subobjects; another failure terminates through the existing emergency protocol.
During unwinding the first new failure returns to the owning MIR failure edge.
Partial-construction rollback executes only the completed obligations; cleanup
recipes also add their selected destructors to native reachability.
The prepared ReturnResult obligation retains cleanup authority over a completed
caller-destination object until remaining local cleanup succeeds. Failure drops
that object before propagating, without relocating it. Passive fixed-array drop
recipes may have no active element recipe and produce no element-cleanup walk.
Explicit MIR `Construct` admits bodyless generated defaults for exact fieldless,
baseless objects with no required initializer schedule; it arms their own
destructor state without inventing a constructor call. HIR preserves the
semantic construction selection even for `Type()` syntax. Ordinary targetless
`Call` instructions remain invalid; backends do not infer constructors from
the result type.
Prepared class/array arguments use the same physical storage as their sealed
parameter-drop obligation. Fresh objects construct there before publication;
explicit copies/moves publish their snapshot before arming cleanup. A later
argument failure therefore destroys that exact object, not an uninitialized or
relocated stand-in.

Passive namespace/static class objects consume complete typed object constants
or the existing ordered initialization plan. Owning process globals remain a
source-language rejection, not a backend limitation to work around. TLS uses
its separate sealed storage and initializer inventory. Literal slots are native
TLS data; dynamic slots have explicit uninitialized/initializing/live/retired
state. A live-slot check precedes the cold initialization path. The cold path
checks recursive initialization, runtime attachment and shutdown, resets state
on failure, and registers exactly once after successful publication. Cleanup
marks the slot retired and follows its exact drop recipe. Already-live slots
remain accessible during drain; new initialization and resurrection reject.

`runtime_execution.h` now exposes the standard-layout C
`gti_thread_local_cleanup_entry_v1` record plus registration/attached/closing
services alongside begin/drain. The existing C++ helper name aliases that C
record; its intrusive registry and drain algorithm are unchanged. LLVM models
the C layout and callback signature directly, with no C++ cleanup-entry API,
exception transport, hidden allocation or native TLS destructor. A C17 oracle
and target-layout assertions check this boundary independently.

For active TLS cleanup, the LLVM callback scopes the registry's explicit
borrowed primary record and artifact around its generated cleanup call. A
secondary failure in a source destructor or a function it calls is therefore
checked before that function's local cleanup. An existing incoming context is
not replaced; returning callbacks leave only the context they acquired.
The primary artifact is not inferred from the TLS registration artifact.
Focused TLS execution checks cover ordinary cleanup, a first TLS failure,
body-failure drain, and an earlier TLS failure entering a later callback.
On a native managed worker, a program with managed task adapters routes the
callback's inherited context through generated state; a secondary failure
publishes the worker envelope and the callback returns, so the drain stops on
that terminal state without a C++ exception crossing generated frames.

Stored reference fields consume either their entry capability or the address
published by their non-entry MIR Borrow. The latter executes at its actual
initializer stage, including after a reference-return call's success edge.
`Places::selected` preserves the evaluated referent address even when the
protected borrow origin is an enclosing object. Field publication stores that
address, not a scalar load and not the enclosing origin's address. The backend
does not change permission, escape or loan endpoints.
Constructors and calls that produce a borrowed carrier publish the address and
type of that completed result on the successful edge. The loan's originating
referent still determines its lifetime, not its physical result representation.
A subsequent return/reborrow selects the carrier address; it must not reinterpret
the referent address as the record. This also preserves cleanup of an already
constructed return value when a local destructor fails before return publication.

Exact brace arrays now initialize fresh immovable elements without requiring
movement. Both backends preserve final addresses and MIR's per-element cleanup.
The C++ consumer uses external `mir_lifetime_slot` views into the final array;
the existing byte storage starts implicit-lifetime array/aggregate shells,
while constructors start each class element's lifetime. Publication releases
the element views without destruction or relocation and activates the aggregate
obligation. TLS initializer arrays use their exact ABI result storage, including
nested-element lifetime views. Cleanup-free aggregates without element lifetime
records retain the existing pure-construction/staged-value protocols; exact
constructor prvalues in that pure path need no move capability.
For array fields, the existing empty-state proof permits retiring
each disarmed native shell immediately before that element's construction.
No source effects are hoisted and no automatic native destructor owns rollback.
Internal lifetime slots retain their original storage size; only external views
carry an address and engagement state. Immovable by-value
arguments, named-local returns and conditional-value merges also keep their
existing semantic rejection. Bases/dispatch, union/payload storage and private ownership
capabilities retain their later milestones. Function-local TLS with compound
assignment and moving owner-bearing array fields out of a containing class are
tested natively; the C++ comparator currently rejects those specific
representation shapes. This task does not relax its gates. Recursive source
move-state clearing covers class arrays as well as class subobjects, while
passive arrays/classes emit no state-clear walk.

`tests/ui/memory/placement/` checks deleted-copy/deleted-move objects, fresh return
chains, branch-selected returns, constructor/default field publication, TLS,
class-array copies/movement and retained semantic rejections at O0-O3. Fresh
direct/nested/default/field arrays compare C++20/C++23 with native execution.
The C++ comparator still relocates nested/default scalar fields in
address-sensitive probes, and rejects the class-array argument/copy/move and
side-effecting reference-initializer fixtures in its representation vocabulary.
These cases have explicit native-only
oracles, not claimed C++ parity; only the hand-dispatched C++ job runs
supported comparators, at `c++23 -O3`.
`llvm_target_layout_abi` observes exact post-failure cleanup traces after real
checked field, array and prepared-return calls, not just terminal exit codes.

A self-checking eight-million-step class-field/method workload on macOS arm64
measured C++23/O3 at 15.60 ms and LLVM O3 at 14.36 ms (five warmups, twenty
samples). Executables were 16,848/17,016 bytes; direct builds took 0.213/0.096 s.
The program contains no GTI heap-allocation operation; process-startup
allocations were not measured. This bounded probe shows no material regression,
not a general class-backend speedup claim.

Generated GTI owner storage (unique-owner pointees, private shared-owner control
blocks, task boxes and `ObjectAllocation` raw storage) uses the existing sealed
GTI process-memory provider. Byte-aligned requests, and requests whose target
extent/alignment admit the source process resource's pointer-layout witness,
use `gti_rt_malloc_v1`; other POSIX requests use `gti_rt_posix_memalign_v1`.
Both release through `gti_rt_posix_free_v1`. Windows uses the matched
`gti_rt_aligned_malloc_v1`/`gti_rt_aligned_free_v1` pair. Target layout, never
host `sizeof`, selects the route. Nullable failure remains under the caller's
existing terminal or recoverable policy; verified MIR still owns construction,
publication, rollback and destruction.

The verified allocation edges inherit the existing provider's freshness and
removable-allocation facts. The status-writing POSIX adapter retains its output
contract. Ordinary foreign calls acquire no promises from a matching symbol
name. The former owner-only `new`/`delete` runtime pair is retired. This
2026-11-05 owner decision supersedes #200's cross-backend allocation-hook parity;
it retains #200's independent constructor cleanup fix. The legacy C++ backend
continues using its native allocation family. Explicit C++ interop continues
to pair foreign construction/allocation with its foreign destruction/deallocator;
LLVM does not reinterpret foreign storage as a GTI-owned allocation.

### LLVM Unions And Payloads

The native payload plan belongs to `Layouts`, keyed by exact concrete sealed
enum identity in one session. Safe sums use a 32-bit alternative index followed
by aligned overlapping storage; every alternative has its exact field storage
types, including byte-backed booleans. All consumers query that plan for tag and
field addresses. The reserved `UINT32_MAX` encoding is representation-only
inactive/moved state: the plan verifies that every source alternative index is
strictly smaller. No niche optimization or source-visible empty case is inferred.

Fresh payload arguments share destination publication with classes and arrays.
The complete tag is written only after the operands have completed. Cleanup
consumes the exact MIR alternative/field recipes, retires the active tag before
running children, and preserves reverse cleanup and primary/secondary failure
handling. Consuming extraction selects the original payload field rather than
moving a whole enum before each extraction. Borrowed extractions retain the
evaluated field address and upstream loan permissions. Native unions instead
use the sealed overlapping layout with no hidden tag or active-member guarantee.
Their existing one-input first-field construction uses the independent verified
passive-union proof. Native lowering consumes the exact selected field type at
the existing final destination; its sealed union projection has offset zero.
The ordinary typed store writes only that field's scalar or passive-copy width,
without clearing inactive tail or padding. MIR evaluates the input once before
publication, so a failing input does not initialize or activate the union.
Default zero initialization and generated copy/move keep their separate paths.
The nested passive-union first-field fixture retains an existing C++ text
vocabulary rejection as comparator evidence. Its acceptance instead requires
independent semantic/MIR verification, field-sized IR copy checks and actual
native execution; supported scalar union controls still compare both backends.
Ordinary non-passive record fields remain rejected by the language.

Verified consuming patterns extract every active field exactly once, with no
intervening user operation or failure, and transfer out the shell's cleanup
obligation after the last extraction. The drained shell is never dropped or
read again. A scalar owner's old payload bits therefore need no separate
clearing merely to prevent a second parent drop; MIR transfers that cleanup
authority. This is distinct from ordinary moves out of reusable owner storage.

Dependency groups and active-alternative conditions remain verifier-owned
permissions. Their native witness requires concrete native source places and
exact alternative identities; it does not select the first possible owner as
the physical address. `MirReferenceSelection` uses its evaluated MIR value,
and reference-binding payload extractions retain the field or stored referent
address. A place-category `Load` is still a value, including a loaded raw
pointer; source category alone never decides this physical distinction.

Static payload constants preserve the same canonical offsets, extent and
alignment. A packed initializer with explicit padding and typed field fragments
represents the selected alternative, including pointer/text relocations. Arrays
and containing classes preserve their canonical strides and field offsets;
global storage receives explicit canonical alignment. This creates no startup
evaluation or allocation and does not introduce another constexpr evaluator.
Tracked inactive-state failures use sealed caller-location metadata just like
panic, retaining source attribution through source-defined wrappers.

Concrete variadic parameters remain flattened in the existing private ABI.
Their MIR pack binding is metadata: each projected element aliases its own
incoming argument cell, preserving final addresses without a tuple allocation
or a second aggregate copy. `parameter_packs` is the single shared planner for
ABI lanes, body entry, place storage and admission. It proves exact owner
parameter types/bindings and coalesces compatible MIR views by their verified
identity, never advancing an argument cursor once per view. Even an empty pack
retains its source formal binding; the text dump's omission is not a different
owner contract. Absent empty bindings and unproduced zero-continuation forms
are rejected. Complete scalar pack views need not carry an ownership PlaceKey:
exact formal binding, constant index and verified element type identify their
physical lane. Any supplied key must agree; missing keys are never fabricated
and this mapping grants no loan or access permission. TypePack descriptors erase
only for exact function/constructor
formals, while runtime pack SSA values stay forbidden. Symbolic, nested and
non-trailing native packs remain unsupported. Direct consuming methods similarly use
their exact selected source target and verified receiver transfer; this does
not admit erased callables or introduce a separate invocation ABI.

The payload execution matrix covers nested and
generic alternatives, static/global/thread-local storage, ordinary source
optional/expected wrappers, stored references, source propagation, replacement,
consuming cleanup, partial-input failure and sibling cleanup after a destructor
fails. Check owning conditional results by value and exact destructor trace.
The optional library uses ordinary enums. `PolymorphicStorage` requires
concrete polymorphic layout, and heap-owned cases also require storage
support. Payload layout alone cannot establish those facts.

The private `PolymorphicStorage` representation now has a session-owned layout
plan, without admitting its operations. It retains an operations-descriptor
pointer, a cached interface address and inline payload bytes. The sealed
capability identity, concrete interface and bounded byte/alignment arguments
select this representation, never a public wrapper name. A zero-length LLVM
vector alignment anchor makes the requested alignment part of the storage type,
so ordinary containing records preserve it without allocation-site overrides.
Target DataLayout must agree with the requested power-of-two alignment. No heap
allocation or payload lifetime begins during layout. Relocation recomputes the
interface address at the destination rather than copying the cache. Public
construction, relocation, dynamic dispatch and cleanup remain separately gated
pending their complete body-local lifecycle integration. The component
layout oracle is not evidence that `std::function` or `std::inline_polymorphic`
executes on LLVM.

The next representation component, `Lifetimes::inertRelocation`, consumes exact
sealed types and generated-relocation facts. Its non-emitting preflight proves a
finite, borrow-free, inert record/array/payload graph and checks all complete-object
dispatch states. Emission transfers logical fields, recursively handles array
elements and nested records, and installs destination dispatch metadata from
the selected concrete class. Base subobjects do not independently install their
own complete-object state. Source headers and padding are not copied; no source
constructor, destructor, allocation or defined-failure callback runs. Arrays
use a counted loop rather than code expansion proportional to their extent.
Payload enums select the active variant, relocate its fields by their sealed
types, publish the destination tag after those fields, and retire the source
tag. Empty variants and inactive values access no payload bytes. An invalid
internal tag traps rather than selecting an arbitrary variant. All variants
are preflighted, so an inactive value cannot admit an unsupported payload type.
Borrowed/cleanup-bearing shapes and unimplemented structural capability or
union representations reject before helper publication. This is a
mechanism for already-authorized relocation into fresh storage, not permission
for a new source copy or move. The mechanism also handles private polymorphic
slots nested in ordinary records, including empty fields; fixed arrays of the
private capability remain prohibited by the frontend.

`Lifetimes::generatedRelocation` shares that emitter and exact-type helper cache,
but also transfers generated cleanup-bearing records and payload fields,
exclusive handles, and the sealed shared-owner capability. It copies each
own-destructor permission byte, including a suppressed byte, and clears the
source byte; it does not unconditionally arm the destination. Exclusive handles
and both shared-handle addresses move intact and become null at the source.
Neither reference counts nor pointee storage change. These operations invoke no
source constructor/destructor and allocate no storage. Pointee destruction still
requires its separate complete cleanup proof, especially after an upcast.
`inertRelocation` retains its stricter preflight even when the general helper is
already cached, so this extension cannot admit cleanup-bearing inline models.
Deleted/non-generated moves, checked-borrow record carriers and unimplemented
capability representations still reject. Closure relocation uses the sealed,
compatible capture inventory: owned captures transfer recursively, while borrowed
capture addresses preserve their existing loans without acquiring cleanup.
MIR-proven bitwise capabilities and passive unions retain byte transport; a union
never visits all its overlapping members as though they were separate fields.

The verified object-relocation memory operation now calls this same typed helper
for structural types. Only MIR-classified bitwise types use `memcpy`; range
relocation remains bitwise-only and its zero-count branch touches neither
address. No new source eligibility is inferred from the physical layout.
Object-relocation and storage/vector growth fixtures check actual destination
values, vacant-source reuse and exactly-once destruction. A closure/capability/
union composition additionally executes against an independent source oracle;
the C++ representation vocabulary currently rejects its closure forwarding into
`construct_at`, so that case is explicitly not differential evidence.
Ordinary body-value publication/transfer and boxed dynamic cleanup remain
separate integration obligations.

Raw class-pointer arithmetic call arguments retain the exact preceding MIR
producer witness during call-input staging, including mutable-to-readonly
pointer coercion. Staging is transport, not a second pointer arithmetic operation
or an additional unsafe permission. Missing producers, changed pointee types
and readonly-to-mutable coercions do not acquire that witness.

`NativePayloadRawAccess` is the separate raw witness for an exact payload-enum
pointee whose own storage is admitted as `NativePayloadStorage`. It covers
pointer add/subtract by an exact integer offset, which strides by the sealed
payload layout, its staged call argument, and checked `RawBorrow`/`RawBorrowMut`
reference formation, which transports the unchanged address. Pointer difference
and raw construction, relocation or cleanup through the pointer are not part of
it, and the storage witness alone never grants raw access. Reading and matching
the pointee (`switch (*p)`, `switch (p[i])`, payload extraction and borrowed
bindings) is a place access through the pointer: the same native raw place
proof that admits a class pointee's field reads admits it, under
`NativeClassRawAccess`. That proof also admits a by-value argument copied from
a field read through a raw class pointer (`f(p->field)`), the same read a load
of the field performs. A reference field can then be dereferenced and projected
further when its exact reference type has one represented referent. That step
intersects the reference's access permission with the enclosing path's
permission, so a read-only receiver never becomes mutable. It does not admit ownership-wrapper
dereferences or malformed projection types; the unsafe raw-access obligation
remains attached to the operation.

`PolymorphicStorage` now implements private construct, has-value, read/read-mut,
reset and relocation operations using instructions owned by the sealed session.
Non-emitting preflight checks concrete relocation eligibility and exact interface
adjustments before publication. Each concrete model/interface descriptor contains
an inert relocation helper and the interface offset, independent of slot capacity.
Construction publishes the descriptor after payload initialization. Relocation
branches on occupancy, uses that descriptor to relocate the payload, recomputes
the destination interface cache, and empties the source. Empty relocation and
repeated reset are valid; no payload allocation or source destructor is required
for this cleanup-inert family. The helper signature is owned by `Lifetimes` and
shared by direct and descriptor-indirect calls. Private slot invariant violations
retain MIR's trap contract rather than acquiring a defined-failure channel.

The slot's parameterless constructor is a selected source constructor, not a
generated-empty record constructor. Its entry initializes only the private
occupancy and cached-interface fields, then executes its original verified MIR
body. This hook requires the exact session-owned constructor and capability
identity; it does not replace the source body, zero the payload, or authorize a
copy/move constructor. The component test starts with nonzero storage bytes and
checks empty-state behavior before constructing a payload.

Public admission has not changed. The component oracle exercises actual native
storage and externally observes addresses/values; it does not substitute for
ordinary source construction, publication, transfer and cleanup integration.
Cleanup-bearing structural relocation, boxed dynamic cleanup, and full callable
execution remain prerequisites before admitting existing source wrappers.

### LLVM Async Frames

RFC 0015, slice 1. The LLVM backend lowers each frame-lowered async
function ([MIR async frames](mir.md#async-frames)) to two functions and uses no
LLVM coroutine intrinsics.

A task and a waker are one pointer to a frame: a heap allocation, or a
child-frame slot of the caller's frame when MIR places the call inline
([MIR async frames](mir.md#async-frames)). The frame begins with a 64-byte
header (on 64-bit targets) `{ptr resume, ptr next, ptr waiter, i32 state, i8
done, i8 flags, i8 park, i8 storage, ptr wait, i64 wait_token, ptr sibling,
i64 group}`. The compiler owns `resume` (the resume function), `state` (what
the resume function dispatches on), `done` (whether the body has returned)
and `storage` (offset 31, formerly padding: 0 for a heap frame, 1 for a frame
in its caller's frame).
Every other field is `std.async`'s, read and written only through the header
accessors and never interpreted by the backend: the run-queue link, the
waker to wake on completion, the cancellation flags, what a parked frame waits
for and its wait token, a sibling link and a group slot. A task group's token
(`AsyncTaskGroup`, slice 3g) is a pointer-sized word that holds the group's
registry slot: `async_group_make` is an `inttoptr` of the slot,
`async_group_slot` and `async_group_release` a `ptrtoint`, and
`async_task_release`/`async_task_adopt` pass the frame address through
unchanged. The result follows at
the header size rounded up to the result's alignment, then one slot per
frame storage (`Layouts::asyncFrame`). An async member
(slice 4) also keeps its receiver address in a frame slot: the ramp stores
its `Receiver` ABI argument there, and the resume function's entry block
reloads it on every resumption as the body's `this`. An async lambda with
captures keeps its closure's address the same way; its symbols end in
`lambda_<lambda id>` where a function's end in its id.

The ramp is the function's ordinary ABI entry. It allocates the frame with the
aligned allocation helper (`gti_rt_malloc_v1`; exhaustion terminates as a
contract failure), writes every header field (state 0, storage 0, every
`std.async` field zero or null), moves each by-value argument
into its parameter slot, calls the resume function once, and returns the frame
address as the task. A function some frame places inline also gets an inline
ramp, `__gti_native_v1_inline_<function id>`: the ramp's ABI with one more,
last, `nonnull` pointer argument, the caller's child-frame storage, in which
it builds the frame exactly as the ramp does but without allocating, and with
storage 1. A call MIR places inline calls the inline ramp with that storage;
every other call, including every call from a synchronous function, calls the
ramp. A child-frame slot is an entry-block slot of the caller's resume
function, `[size x i8]` aligned for the callee's frame, which
`finishAsyncFrame` places at the offset of its MIR storage like any other
resident slot, so child frames whose MIR storages are shared share bytes. Its
size is the callee's frame size, so `asyncBody` lays out every callee a frame
places inline before that frame; MIR's acyclic placement guarantees an order,
and the backend rejects a cycle as an internal error. The internal resume function
`__gti_native_v1_resume_<function id>` takes the frame address and returns
nothing. Its body is the MIR resume body emitted by the ordinary body emitter
over the CFG that `ResumeDispatch` and `SuspendReturn` present; afterwards the
backend installs the real control flow:

- the dispatch becomes `switch` on the loaded state: 0 enters `async.start`,
  where the body's one-time initialization (drop flags, the cleanup token, the
  publication of loans open at entry) runs, and `k` enters the `k`-th resume
  block;
- each suspension stores its state and returns `void`;
- a `Return` stores `done` and then always calls the MIR completion target,
  `std.async`'s `gti_internal::async_completed`, with the frame's own
  address, before returning. The backend reads no waiter and branches on
  nothing; a failure inside the hook terminates the process.

An SSA value that no longer dominates a use across a suspension is demoted to
a stack slot in the entry block. Residency is MIR's decision (RFC 0015
question 6, [MIR async frames](mir.md#async-frames)), consumed in
`finishAsyncFrame`: the storage of a binding or temporary root, a loan's
published-address slot and a value temporary (`temporaries`) live in the
frame exactly when MIR's slot table names them, at the offset of their slot's
storage; slots that share a MIR storage share frame bytes, sized and aligned
for the largest. Storage MIR leaves out stays an ordinary stack slot of the
resume function, created afresh at each resumption, so the optimizer can
promote it. The backend decides residency only for storage MIR does not
describe:

- failure channels (one per channel slot of the body's failure records, and
  the write-only scratch channel) stay on the stack when no suspension block
  or resume block lies on a failure's cleanup chain. A channel carries a
  failure only from the failing call along that failure's chain, which never
  rejoins normal execution, so no suspension separates a channel's write from
  its reads. Otherwise they stay in the frame;
- every other entry-block slot (by-value parameters, the receiver address,
  drop flags, the cleanup token, demoted SSA values, and helper storage the
  emitter allocates for its own operations) keeps a frame slot of its own,
  unshared. Drop flags and the cleanup token are initialized once in
  `async.start`, so they must survive every resumption; the demoted values
  are by construction live across one; helper storage is kept resident
  because nothing proves it dead at a suspension.

A backend slot that would hold two MIR storages at once (one alloca for two
MIR roots) gets frame storage of its own. A body that never suspends keeps
only its parameter slots in the frame. Lifetime markers on frame-resident
slots are removed. A deep `await` chain's frame (`chain` in the async
benchmarks) fell from 1336 to 144 bytes, chiefly the two 576-byte failure
channels that no suspension crosses.

Failure reports (slice 6d, RFC 0015 question 16). `async_report_begin` passes
the runtime the constant `gti_async_report_v1`, emitted once, after every async
body, and only in a program that calls `std::async::run`: one row per async
body with its resume function, source name and the location of each state's
await, and the cold function `__gti_native_v1_async_report`, which calls the
completion hook with the report header
([runtime](standard-library-and-runtime.md)). `async_waker_report` passes a
frame's resume function and state to the runtime.

Debug information (slice 6d). An unoptimized resume function describes its
source locals as a synchronous function does, from the lowered program's
readable ranges. A frame-resident local is an address record: the frame
argument plus the slot's offset, with one more dereference for `this`, whose
address the frame holds. `DebugInfo::finishAsyncResume` writes these once
`finishAsyncFrame` has placed the storage. They replace records on the entry
block's address computations, which instruction selection folds away; and they
are address records, not offset value records, because LLVM places the
dereference of a value record wrongly once the argument is spilled. An address
record on an argument takes effect at its position, so ranges still begin and
end where MIR says. The branches of an await have no line of their own, so a
breakpoint on an `await` stops where locals are readable. Optimized resume
functions describe no locals. None of this changes generated code.

The intrinsics operate on the header: `async_task_ready` reads `done`;
`async_task_frame` returns the task's frame address as a waker;
`async_task_take` moves the result out of the frame and releases it when its
`storage` byte is 0 (a heap frame); an inline frame is storage of its owner's
frame, reused once the take returns;
`async_waker_done` reads `done`; the plain accessors
`async_waker_{next,waiter,wait,sibling,flags,park,wait_token,group}` and their
`async_waker_set_*` counterparts are one load or store each; and
`async_waker_resume` calls the stored resume function. `async_failure_cleanup_active` reads the thread's
failure-cleanup context: the generated thread-local record under managed-worker
containment, otherwise the runtime's `gti_rt_failure_cleanup_active_v1`.

### LLVM code generation units

[RFC 0006](https://github.com/lang-gti-official/rfcs/pull/7) places code
generation units after the final whole-module LLVM verification. LLVM's
name-based partitioner assigns definitions to a fixed number of ordered units.
Private or internal definitions referenced across units get stable reserved
names and hidden external linkage. Local-only definitions keep their original
linkage and name. The partition keeps a single definition for text literals,
TLS, and startup and shutdown data.

A build that may later be
[extended with edited functions](build-and-driver.md#rebuilding-edited-functions)
defines its functions weakly and gives its program storage hidden external
linkage (`Session::publishBaseDefinitions`). An edit's object defines the
replaced functions strongly, declares that storage, and keeps everything else
internal (`Session::linkReplacement`).

LLVM reachability looks up lowered bodies by kind and owner. The completed
inventory supplies row numbers. Each lookup checks the row’s current address
and falls back to the inventory scan if the hint is missing or stale.
Each traversal indexes exact body addresses and generated identities for
membership queries. The worklist retains discovery order. Publication follows
the sealed inventory for bodies and discovery order for generated items.

After recording cross-unit uses, the owning thread prunes unused declarations
from source-partition clones before writing bitcode. Definitions, IR uses,
metadata references and attached metadata survive this early pruning. The
ordinary worker cleanup and linkage restoration still run. Bounded workers parse
one unit at a time into their own LLVM contexts and create their own target
machines. They run machine-code generation without a second IR optimization
pipeline. An incremental `-O2` or `-O3` executable instead
[optimizes each unit separately](build-and-driver.md#optimizing-in-units).
The driver links and caches the resulting objects in unit order.
Failures are reported in unit order after joining all workers, with no
partial backend artifact returned. Compiler validation checks definition
coverage, linkage and the LLVM verifier for each partition.

### Source function optimization policy

Semantics resolves function attributes to `FunctionCodegenAttributes`, containing
an independent cold hint and a default/hint/never inlining policy. HIR concrete
instances, MIR instances and sealed lowered declarations retain the same record;
phase-boundary verification rejects divergence, invalid policy values, or policy
on a non-source/native declaration. Body cloning and concrete instantiation keep
the source declaration identity; policy is copied from that semantic declaration,
not re-derived from a function name.
The deterministic MIR and lowered-program formats include the record.

LLVM ABI declaration emits `cold`, `inlinehint` and `noinline` directly from
verified MIR. `inlinehint` is advisory, never `alwaysinline`; coldness adds no
failure, termination or ownership facts. Other lowering and optimization paths
must preserve explicit policy and avoid conflicting LLVM attributes. This
initial slice changes no calling convention or runtime representation and adds
no C++ backend optimization implementation.

Source constructors and destructors carry the same resolved policy through
their semantic declarations, concrete HIR/MIR instances and sealed lifecycle
declarations. Native lifecycle body declarations use the shared attribute
application routine. HIR/semantic, HIR/MIR and sealed/MIR checks reject lost
policy; MIR rejects invalid policy values and annotations on generated or
non-source lifecycle bodies. Generated field/base cleanup retains its existing
schedule, and no attribute changes the status ABI, rollback or active-drop
obligations. Explicit default/delete declarations are rejected in semantics.

### LLVM Function Values And Closure Environments

O-LLVM-09 lowers exact function items, invocation-pointer capabilities and
concrete lambda instances from verified MIR. `callables.cpp` resolves only
sealed body identities and signatures. A function item is physically stateless;
a function-pointer capability stores a typed internal adapter address; a lambda
stores its captures in target-layout order. None of these paths recognizes a
public callable-wrapper name or falls back to generated C++.

Lambda bodies use the private GTI ABI planned by `Abi`. A capturing lambda has
its environment as the planned receiver; a captureless lambda has no mandatory
environment channel. Direct calls retain their exact ABI. Invocation pointers
use a checked adapter built from the same `FunctionAbi`, so failure-free targets
can participate without a function-type cast and failure-capable targets retain
the original failure record. Native C callback adapters have a separate ABI.

Capture construction consumes the MIR-owned capture types, order and copy/move/
borrow modes. Borrowed captures store only the selected referent address and do
not acquire cleanup. Owned captures use the ordinary typed storage, move-state
and reverse cleanup machinery. Move helpers invalidate the source payload tag
when an owned capture contains a payload enum, even if the captured value
requires no active cleanup. Returned closures, stored closure fields,
prepared consuming receivers and later-argument or later-field failure therefore
share the same final-destination publication and rollback rules as ordinary
classes. An ordinary closure environment stays in its caller-owned object
storage; the backend does not allocate merely to form or invoke it. Ownership
capabilities whose storage policy itself requires allocation still compose with
O-LLVM-08, and polymorphic callable wrappers still compose with O-LLVM-10.
When a wrapper copies its concrete callable model into owned storage, a
by-value integral enum capture copies its underlying integer representation.
A by-value class capture copies its fields when the class has generated copy,
move and destruction, no base, dispatch state, cleanup or borrowed state, and
only fields that copy bitwise under the same rule, recursively through records
and fixed arrays. No constructor runs for that copy. Any other class capture
keeps its own class-level contract.

Several instantiated lambda bodies may have the same fully concrete lambda type,
for example when a default field initializer is retained both as its own body
and through generated construction. They may share one physical environment
layout only when every instance agrees on ordered capture storage types, capture
modes and active-cleanup state. This representation check never selects a body:
formation and invocation retain their exact `lambdaTarget`, while cleanup
resolves the exact `MirDropType::lambdaInstance` before checking its capture
selectors and nested recipes. Body-local bindings, effects, borrow contracts and
source identity are therefore not canonicalized with storage.

Checked erased-reference transport is admitted from the verifier's exact
referent type, access, origin and loan facts. The LLVM backend accepts any
already-represented complete object, plus concrete closure and invocation-
pointer storage, and carries only the selected address through erase/restore.
For a class with base subobjects, the native layout and dispatch proofs
establish the referent's representation. Erasure and restoration carry the
address under the original access and lifetime checks. A constructor or
static factory returning a view of a hierarchy receiver may forward the
borrow carried by its argument, including a nested view moved by value. MIR
identifies the argument, its original owner and access, and the returned
value produced by that constructor or factory. The receiver's existing
borrow dependencies remain live through the view.
It does not recognize `std::function_ref` or any other public wrapper name;
wrapper construction and invocation compose from their ordinary source bodies.
An unrelated source helper can relay that address only when the central MIR
verifier proves its finite exact call chain reaches the trusted restore
intrinsic with the same opaque witness, referent type, complete field path,
access and argument origin. A complete scalar referent legitimately has an
empty field path; a summary flag, tombstoned producer, changed origin/access or
cyclic helper chain without the intrinsic endpoint is not authority.
Abstract, opaque, symbolic and unsupported capability storage remains rejected
even when a similarly spelled source wrapper exists.

An unstaged constructor-field record is also a distinct pending admission
requirement. One shared plan proves the exact constructor owner, field, SSA
result and unique record producer before the body may use the field as that
producer's final destination. A staged `Initialize` sibling suppresses this
route. The requirement is witnessed only by an independently admitted scalar
transport or concrete storage shape, so adding an owner representation does not
silently claim constructor publication for it.

That shared plan has two explicit transports. `ExactValue` retains the original
same-type scalar/class/callable route. `NullPointer` accepts only a source
`nullptr` literal with `NullPtr` value type and no operands, call/effect,
borrow, ownership, lifecycle, unsafe or target metadata. Its destination is
one C string, raw pointer, native callback or supported unique owner.
Admission checks the callback's canonical native signature and requires an
implemented storage shape for an owner. Native emission keeps the source
null SSA value and writes a target-typed null pointer to the field exactly
once. The source value supplies neither owner placement nor drop state.

A constructor `Stored` loan is not itself a representation decision. The
shared publication plan resolves the exact declared field and initializer. A
reference field publishes its selected referent address once; a class or lambda
field carrying nested borrowed state is provenance-only because its complete
by-value object was already published by the verified move/copy stage. Native
emission skips both a second field write and runtime loan-slot materialization
for that provenance-only handoff. Missing, ambiguous or type-inconsistent
field facts fail closed rather than treating every Stored loan as a pointer.

Concrete trailing parameter packs have no runtime pack object. One exact
concrete-parameter plan serves admission, body lowering and place storage. It
accepts the verified MIR forms currently emitted: the source trailing
`TypePack`, or expanded parameter types retaining one trailing source-level
pack binding. A per-lane binding vector with zero-valued continuations has no
sealed producer and is rejected. An empty pack has no physical lane, but its
trailing source binding remains in the owner's verified binding vector; a
body-local available pack root is not a substitute for that identity. Repeated
MIR views with the same verified binding, constant element index and type
coalesce into one logical pack or element root and never consume another ABI
lane. A projected view need not carry an ownership `PlaceKey`; every key that
is present must exactly extend the pack root with that element index.
Conflicting keys, types or formal identities fail closed. The body maps each
used projected `PackElement` to its typed ABI lane. Concrete packs embedded in
a lambda's enclosing substitution identity are inventory metadata rather than
executable storage.
Symbolic, nested, non-trailing and mismatched mappings remain unsupported.

`llvm_callable_execution` compares direct/indirect calls, read/mutable/once
invocation, returned/stored and nested generic closures, borrowed-carrier field
storage, checked erased source wrappers, failure propagation and cleanup with
the production backend where that backend has a matching representation.
Native-only wrapper controls exercise final-field placement and rollback after
a later initializer. Borrow rejection remains a frontend result.
The optimized owned-closure probe also audits the linked executable for GTI
allocation-provider symbols; performance and code-size observations are bounded
workload evidence, not a general speedup claim.

See the [historical callable measurements](archive/engineering-history.md#callable-measurements).

### LLVM Coverage And Admission

`llvm_admission.h` exposes `llvmCoverageLedger()` and
`planLlvmAdmission(VerifiedLoweredProgram, LlvmBackendOptions)`. The plan shares
ownership of the exact immutable verified snapshot and retains optimization and
debug policy; source identities and target come from that snapshot. It cannot
be constructed from a frontend, mutable MIR, an inspection print or an unverified
program. `src/compiler/llvm/` owns the private inventory and vocabulary.

`coverage.def` assigns every current type/capability, MIR instruction/operation/
terminator, place/projection/operand/loan/lifecycle, intrinsic, failure,
synchronization, native-runtime, declaration/generated-item and startup enum to
a named O-LLVM milestone. Entries distinguish pending lowering, implemented
lowering and verified nonexecuting facts. Scalar execution entries name the
`llvm_scalar_execution` gate; implemented places/text shapes name
`llvm_place_execution`; class/TLS shapes name `llvm_class_execution`. Only the
three exact bounded hierarchy witnesses name `llvm_dispatch_execution`; the
global class-base, polymorphic and virtual-call vocabulary remains pending.
A nonexecuting permission/provenance fact can be inventoried without a
runtime operation; a source-only query marked `MustBeAbsent` cannot silently
be erased if it appears as executable input. Neither classification grants LLVM
attributes or permits removing a runtime check.

A pending vocabulary family can have a narrower implemented shape. Each use
retains its original ledger row and an optional inventory-produced structural
implementation witness. Concrete primitive, C string or raw-pointer arrays satisfy `PassiveArrayValue`,
not the whole `Aggregate` family; admitted ordinary class arrays use the separate
`NativeClassStorage` witness. One-dimensional arrays of a sealed integral enum
with a fixed-width integer backing use `IntegralEnumArrayValue`: storage,
by-value transport and complete element-wise formation of exactly the underlying
integer array, never element projection or nested arrays. One-dimensional
arrays of counted text views use `TextViewArrayValue`: storage, by-value
transport, complete element-wise formation and element selection through
checked array projection, never element comparison, hashing or nested arrays,
because those compare text rather than view bytes. A reference to either array
form is selected by address like a passive array. `ArraySize` and
`ArrayRangeBegin` over any concrete array with an admitted representation use
`ArrayExtentQuery`, because emission yields the sealed extent or zero without
reading the receiver. Private capability/payload arrays remain rejected. Distinct
shapes have distinct inventory keys, so a supported occurrence cannot hide an
unsupported occurrence of the same enum in the same body. `MustBeAbsent` rules
are never overridden, and callers cannot supply witnesses. These facts live in
the backend admission plan, not in `LoweredProgram`.

The conservative class-inventory use may consume `NativeClassStorage` only for
ordinary `Class`/`Struct` instances passing the existing recursive concrete
storage proof, with native-record, opaque, union and private-capability layouts
explicitly excluded. This does not promote the global class-kind ledger row.
Every required field type, trait, body, cleanup, call and generated dependency
is still inventoried independently; representable storage does not certify an
unsupported method. Rootless ordinary object generation can therefore retain
and lower complete declaration inventory without admitting library/export
program kinds or polymorphic storage. A focused object consumer validates one
infallible signed-32-bit GTI/C scalar ABI equivalence through the shared planner
before linking actual public-backend objects at O0/O3. It is not a stable C
export or general library ABI promise.

The compiled switches reject new unassigned enum members, including enums with
no count sentinel. `input_fields.def` checks the decomposition of the central
input records, so new fields require coverage/admission review too. Literal and
declaration/generated payload variants have corresponding compile-time guards.
An executable implementation claim is written at its ledger row as
`LLVM_COVERAGE_IMPLEMENTED(test, profile)`. Bare `Implemented` is not a valid
claim and there is no milestone-wide scalar fallback. Pending rows carry no
execution acceptance. Verified nonexecuting rows instead name the structural
ledger assertion which verifies their rule. An already implemented row with no
matching executable fixture uses `LLVM_COVERAGE_IMPLEMENTED_GAP(reason)`; that
preserves the implementation classification but blocks promotion rather than
manufacturing evidence.

Migrated nonexecuting claims name `gti_unit_tests:llvm_admission_ledger`, the
family of the `gti_unit_tests_<i>` shards.
Execution claims may name the `gti_test_ui` family with an exact repository
path under `tests/ui/`. The audit resolves that family to exactly one actual
CTest shard carrying the `gti-test-ui` label, using its registered command and
working directory with `gti-test --list-evidence`. It never treats the base
runner self-test/tidy entry as execution of that source. The runner reports its
parsed mode and execution profile; only host-admitted, single-file runtime
cases whose configuration the hosted coverage probe reproduces are eligible.
Missing or duplicate shard ownership and unsupported configurations fail closed.
The retained provider inventory includes exact source hashes and shard owners;
the coverage probe must exercise the claimed row. Actual execution and output
expectations remain the owning shard's responsibility.

`llvm_coverage_evidence` reconciles those claims with the configured CTest
inventory and JSON evidence manifests derived from the execution tests' actual
runnable case dictionaries. Manifest schema
`gti.llvm.execution-evidence/v2` binds a test to named profiles, each profile to
stable source IDs and an explicit `execution-profile`, and each source ID to
its repository/inline origin and the SHA-256 of the exact UTF-8 text. Producers
default to `single-threaded`; concurrent profiles require an explicit
`concurrent` override. The test-only probe models hosted execution, enabling
thread capability only for a supported host target. It preserves that complete
target and the selected execution profile through frontend analysis and
lowering, and the audit checks the observed execution-profile key. Missing tags, unknown values (including `sequential`),
unknown override keys, v1 manifests, unknown fields, stale hashes and dangling
source IDs reject. Evidence producers register through the CMake-owned
`gti_register_llvm_evidence_manifest` service. Its deferred writer emits one
generated registry after the tests directory has declared every producer, so
the audit does not maintain a second hard-coded test list. Malformed, duplicate
or non-CTest registrations, missing scripts and scripts without the manifest
contract reject. The registered CTest command must execute that exact script;
naming an unrelated test is not evidence. A test-only admission probe lowers
each named source and
requires its plan to contain the exact row, including structural implementation
witnesses. This establishes that the test source reaches the claimed coverage
vocabulary. It does not establish that an unrun test passed, that cleanup and
failure behavior were correct, or that another platform ran the case. The
report therefore records exact source state, build configuration,
host/compiler/LLVM identity and separate `passed`, `failed`, `unrun` or
`unavailable` observation states. The compiled source identity must agree with
the live repository HEAD and cleanliness, preventing an older helper from
certifying changed audit code. Raw ledger reports start unrun; dirty source is
explicitly non-exact. Structural completeness and observed execution are
reported separately. Production promotion requires both on an exact source;
an all-implemented ledger with unrun tests is never promotion-ready.

The payload, callable and memory execution gates participate in that same
manifest registry. Their profiles are derived from the case dictionaries the
CTest commands actually execute, including payload pack/access failures,
public checked arithmetic, callable transfer/cleanup and the memory/lifetime
matrix. A checked source profile is therefore not a hand-maintained alias for
some other test. Admission inventories each verified callable argument
descriptor separately from the callable receiver's invocation boundary. The
MIR verifier binds those descriptors to an exact target parameter, boundary
and owned-transfer stage, so an owned carrier call cannot be inferred from an
adjacent closure or forged by a backend caller. Explicit raw-pointer conversion
reaches verified MIR as an effect-free `Compute/Convert`, not as an executable
intrinsic call. Admission reuses the central `rawPointerConversion` verifier
before attaching the `NativeObjectAddress` witness: both operands remain exact
raw-pointer values, the conversion cannot add mutable access, concrete
pointees must match unless one side is `void`, and each non-void pointee must
have a supported native representation. Numeric conversions and malformed
pointer conversions cannot borrow that witness. These are coverage
classification corrections for existing language behavior; they do not add a
callable form or cast, or widen either source rule.

The inventory records types and nested arguments, access and ownership modes,
exact instructions and their failure/cleanup/publication shapes, generated
dependencies, native signatures, program initialization and thread-local data,
initializer and lifetime operations. Repeated requirements coalesce by body and
context, retaining a count and the first source witness. Required executable
definitions remain separate from ABI/data-only bodies and uninstantiated source
declarations. The latter are inventoried as metadata without demanding that
their symbolic types have runtime storage.

`SealedEntryDependencies` roots the module and hosted startup plus source C
exports and TLS initializer bodies. It follows selected direct functions,
constructors, lambda/address-taken function identities, explicit body calls and
the sealed generated-item dependency graph. Required bodies retain inventory
order. All bodies are still scanned; dormant uses are recorded as non-required,
not erased from coverage. Reachable values independently require their concrete
types. Passive data without a use is metadata; ordered executable initialization
is never omitted. Sealed virtual root families retain all instantiated source
overrides and their transitive dependencies. Unknown indirect/virtual/callback/task dispatch,
declaration-backed generated dependencies, embedding exports and rootless
libraries conservatively select `AllExecutableBodies` and retain all generated
items. Each required use still needs its own admitted shape; a supported virtual
call does not hide unrelated unsupported bodies in that conservative closure. This is a bounded
omission proof, not speculative whole-program devirtualization.

Admission scans the full inventory before returning a result. The first
unsupported requirement is deterministic, preferring an instruction with source
provenance, then the first remaining required fact. Its diagnostic names the
ledger key, milestone, body and available block/instruction. Debug source rows
provide an instruction span when available; otherwise the owning body span or
driver entry fallback is used. The generic `BackendUnsupportedError` carries
that optional span through the existing driver diagnostic path. A forged
`LoweredProgram` still fails verification as an invariant error before admission.
No artifact is emitted or published on a limitation, and an existing output
file is preserved.

The configured dependency gate uses CMake's generated final target source list,
including sources introduced by included build files. The source-only lint
also checks literal root declarations. It discovers all public
`llvm_*.h` headers and private `src/compiler/llvm/` helpers. It follows private
project includes, rejecting frontend construction, optimizer and C++ helpers
even behind an innocently named local header. The sealed contract headers stop
that authority walk because they still cohabit with legacy value declarations;
public LLVM/Clang exposure is checked through their transitive includes too.
Mutation gates exercise added helpers, transitive forbidden includes, hidden
source ownership, public exposure, new enum members and new aggregate fields.

The behavioral corpus compiles/runs through `tests/backend_execution.py` with
explicit backend and optimization selection. C++ endpoints retain C++20/C++23
and MIR marker/ownership assertions. LLVM endpoints use native artifacts and
observable exit/stdout/stderr comparison without C++ representation options.
Current LLVM corpus runs must fail until their requirements are implemented;
unsupported builds are never counted as successful execution.

Readiness reporting keeps three different claims separate. The coverage ledger
classifies the complete compiler vocabulary, so its global `Pending` count
remains visible. Admission is use-specific: a required use of a pending family
is supported only when that exact `LlvmCoverageUse` carries an implemented
shape selected by the inventory. The test-only coverage probe serializes that
binding directly from the admission plan in
`gti.llvm.required-uses/v1`; seeing the base and shape keys elsewhere is not a
witness. Production admission and `firstUnsupported()` remain authoritative.
The report validator preserves the plan's diagnostic selection: the first
unsupported source-located instruction takes precedence, with the earliest
unsupported record retained as fallback. Malformed base rows, witnesses and
location records reject before that selection is evaluated.

`tests/llvm_readiness_baseline.json` is the versioned durable readiness
contract. It pins the frozen-baseline provenance, the canonical source
providers (identity, kind and manifest), supported-family obligations, shipped
target/profile identities and complete O-LLVM-16 gate names without copying
body/block/instruction inventories. Provider member counts and inventory
digests, like exact required-use inventories, are run artifacts tied to the
source, compiler, build and target that produced them: the audit derives them
on every run, after resolving every member to a repository file and digesting
every shipped stdlib source from the tree. Receipts for a different,
truncated or stale artifact do not apply. The normal focused evidence gate
emits `gti.llvm.readiness-run/v1` with an explicit
`focused-schema-control` scope and therefore cannot make a candidate promotion
ready.

Baseline structural readiness means every member of every canonical provider
has an exact admitted use artifact for each required target/profile, including
the actual implemented witness on each pending required use. It is still only a
prerequisite. General language-family review, registered positive and negative
execution, cross-family interactions, both shipped platforms, optimized cost,
sanitizers and installed-package gates remain independent requirements for
campaign promotion. Missing providers, unrepresented supported families,
unrun gates and unavailable platforms are reported as unresolved; they are not
converted into a count of missing features. The additive
`gti.llvm.coverage-readiness/v2` summary retains the preceding global-row fields
for consumers of the unversioned report while adding the distinct baseline and
campaign results.

`tests/llvm_readiness_collect.py` provides opt-in `plan`, `collect` and
cross-host `reconcile` operations. Collection reuses the census, registered
producer APIs and validated stdlib surface manifest, preserving declared case
context. Missing role, loading context or target/profile applicability remains
unresolved; filenames and fixture registration do not establish a positive
standalone program. The current census and execution-manifest vocabulary lack
reusable complete case-context metadata. The census now shares its source,
profile and loading facts through `example_case_context.py` and the validated
`gti.llvm.case-context/v1` vocabulary. Its sorted discovery, three concurrent
selections, environment defaulting and MIR observation remain census-owned;
LLVM target applicability and native outcomes remain unresolved. The collector
binds this context sidecar without changing the pinned source membership.
The scalar producer supplies a `gti.llvm.case-context-sidecar/v1` envelope bound
to its unchanged execution-evidence manifest. Its runtime-failure programs are
positive compilation obligations with exit/diagnostic and complete differential
assertions; historical unsupported-operation controls remain a separate set.
An explicit producer-declared partition policy binds each set's roles;
swapping a valid role across that boundary rejects rather than redefining the
source obligation. Unclassified roles require an explicit policy declaration.
Consumption compares that policy with the producer's authoritative contract;
coordinated policy/role edits cannot reinterpret the pinned sources. The full
context and policy bind the collection plan identity, invalidating earlier
receipts when the declared contract changes.
Source materialization, endpoint arguments, cwd/environment policy, time bounds
and assertion data come from the harness's own records and argument planner.
The sidecar is unrun metadata, never a passing execution receipt. Unresolved
host/runtime/environment context prevents the collector from guessing a probe.
Stdlib cases retain their declared context,
but missing target applicability still prevents a complete collection claim.
The stdlib provider's own plan now supplies fixture bytes, ordered native
inputs, compiler arguments/overrides and mode-specific build/runtime
observations to both its harness and the collector. Runtime environment
inheritance stays separate from the compiler overrides. Its implicit shipped
backend and opaque `native_fixture_build` boundary are recorded; the existing
C++ native-provider route is not LLVM execution evidence. Context role and
expectation data must match the authoritative validated manifest case.
An explicit frontend-rejection control can satisfy only its declared control;
it never establishes executable support.

Collection artifacts use `gti.llvm.readiness-collection/v1` and
`gti.llvm.readiness-member-receipt/v1`. Receipts bind actual bounded helper
output and required-use artifacts to the source, provider/baseline revision,
compiler binary/build and target/profile. Validation rechecks the actual
artifact and admission selection before trusting a receipt's status or digest.
Independent optimized platform builds may reconcile for the same source and
provider revision; reuse within a target requires the exact binary/build.
Attempts form append-only history: interrupted work is distinguishable from
failure, and retries retain the original logs and outcomes. Output directories
must be specific paths outside the source tree; collection never deletes them.
Structural observations always retain execution, cleanup, performance and
campaign signoff as unrun. The focused `llvm_readiness_collection_controls`
uses real scalar/callable/rejection probes and explicitly scoped miniature
recovery controls, never a full-provider or platform execution claim.

The separate opt-in `observe-host` collector operation selects explicit member
IDs, execution profiles and `O0`/`O3` levels. Its
`canonical-repository-actual-host/v1` contract deliberately observes the selected
source with the checked-out repository standard library; it does not replay an
inherited historical harness environment or custom hosted-library transform.
The test helper's `--observe-canonical-host` uses public toolchain discovery,
`AnalysisConfiguration(TargetInfo::host(), profile, RuntimeProfile::Hosted)` and
an immutable LLVM-selected `CompilationRequest` requiring executable entry and
definition closure. Public `compileWithBackend` owns loading, semantics,
optimization and verified lowering. A test-only inspection backend re-verifies
the detached program and serializes the existing admission plan/selection into
an in-memory JSON artifact. Observer success is not LLVM emission or execution;
source definition completeness does not force sealed native reachability.
The observer preserves the production choice between sealed entry dependencies
and all executable bodies for conservative/unknown dispatch.
Valid unsupported programs remain unmet admission obligations. Frontend, MIR
and observer failures remain distinct from unresolved setup and admitted-only
observations. The preceding `--probe`/`--probe-uses` paths are unchanged.

Canonical observations hash the actual loaded `SourceManager` bytes, including
entry, default prelude and resolved includes. Required input, helper binary and
additional resolved runtime resources have before/after snapshots. Missing
entry/prelude or changed required inputs prevents a valid observation; missing
runtime archive/header identities are recorded honestly as execution
obligations and do not block this no-link stage. Native inputs remain declared,
unresolved and unlinked; no native compiler, linker or program is invoked by
the observer. `O0`/`O3` select the normal MIR optimization pipeline, not evidence
of native code generation at either level.

These artifacts/collections/receipts use distinct
`gti.llvm.canonical-host-admission/v1`, `gti.llvm.canonical-host-collection/v1`
and `gti.llvm.canonical-host-receipt/v1` schemas. They cannot satisfy the pinned
historical baseline without explicit reconciliation. In particular, supported
hosted targets have `runtimeCapabilities.threads=true` in both execution
profiles, produced by `AnalysisConfiguration`; the historical manual helper's
single-threaded tuple has `threads=false`. Availability is not permission:
`SemanticVisitor::Impl::validateConcurrentSurfaceAvailability` requires both
the concurrent profile and thread capability, otherwise `GTI-S2084` rejects.
The `reconcile-host` check validates one retained run. It cannot establish
cross-platform equivalence, execution, cleanup or performance by itself.
The [original campaign table](archive/engineering-history.md#former-llvm-campaign-obligations)
records earlier implementation assignments.

### Native execution checks

Preserve success-only publication, partial construction cleanup, target ABI
agreement and thread and callback containment. A verified `Invoke` splits
success and failure without prescribing LLVM exception handling. In particular,
publish a moved argument into its prepared place before activating its drop.
Exercise later-argument failure and verify reverse cleanup and exactly-once
destruction across the call boundary.

<a id="llvm-readiness-audit-2026-10-24"></a>
<a id="llvm-execution-audit-2026-10-25"></a>
See [ADR 031](../decisions/031-native-llvm-backend-foundation.md),
the [readiness audit](archive/engineering-history.md#llvm-readiness-audit-2026-10-24)
and [execution audit](archive/engineering-history.md#llvm-execution-audit-2026-10-25)
for the original decisions and evidence.
