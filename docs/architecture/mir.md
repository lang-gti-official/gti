# MIR

Status: implemented structural CFG, scalar block parameters, verified
per-instance effects, ownership, synchronization, lifecycle, defined-failure
control flow, and sole production executable-body authority.

MIR lowers each concrete HIR body into body-local control flow, values, places,
resolved calls, ownership operations, and cleanup. Verified optimized MIR is
the executable component of the backend-neutral `LoweredProgram`; `MirProgram`
alone is not the complete backend API.

An exhaustive switch has a completing continuation only when an arm completes
normally or a `break` targets that switch. If all arms terminate, lowering marks
the unused exit unreachable, as it does for an `if` whose branches terminate.
Following statements are not emitted into a disconnected CFG. Nested loop or
switch breaks retain their own targets; partial switches keep their unmatched
continuation. Full-expression root/cleanup ordering remains independently
verified, including when a generic compile-time branch contains the switch.

## Checked package declarations

A locally checked package function can enter MIR as a declaration with
concrete parameter bindings. The package receipt belongs to the executable
HIR inventory and follows the same reachable prefix as its instance. Staged
evaluation cannot consume that receipt. MIR still constructs and verifies
the caller, including loans, cleanup and defined-failure edges. Temporary
arguments require provenance from a checked GTI definition. This fact is
distinct from the proof of no ambient storage access and is excluded from
staged archives. The ordinary producer, loan and result checks still apply.

An override can need a helper's proof of no external stores even when
the mapping of stored inputs is incomplete. For a function taking text
views or C strings by value with a partial relation and no mapped stores,
the package keeps the body available to verify that proof at the call site.
An empty partial relation alone establishes neither safety nor return origins.

MIR records absence of ambient storage access only for an entry whose
producer proved it for the complete call graph. A checked entry that touches
package scalar globals carries its transitive read and write set instead.
The consumer rebinds each named root to a current symbol. The call contributes
those accesses at the caller's live loan state, including through wrapper
calls. A read can overlap another read. A write conflicts with a live loan
of the same root. The exported set is the one the consumer would derive from
the same source body; an unknown derivation prevents export.

A checked entry carries no text-specific records: a text result is described
by the general returned-origin record, like any borrow. The retired text
contracts' records (`t:`, `r:`, `k:`, `h:`, L-OWN-02 phase 4) are no longer
written; the reader skips them, so earlier packages still load. A function
with a published or dependent text result is analyzed from its source by a
caller that relays a value through it, while its compiled body is still
bound. A function pointer to a definition with a
text result is checked where it is formed: its target must return ownerless
text whether it is a source or package definition.

The lowered program checks the final instance identity, matches both MIR
programs against the receipt and seals the function and storage mappings.
LLVM must find each binding in the admitted object set. The storage proof
is independent of the result's parameter and receiver loan dependencies.

Constructors and destructors enter the same way, keyed by their concrete owner
and checked source. A producer exports one only when the whole body stays local:
no storage other than constants, no dispatch state, no function pointers, no
returned or stored text and no owner whose lifetime carries a borrow. A bound
constructor's retention row says which arguments the object keeps, as a
function's does; a bound destructor has none. Generated and defaulted bodies,
and bodies proven unable to fail, are always built from source.

## Projected references and existing-value allocation

A local reference initialized from a projected address retains that exact
runtime address independently of its protected owner loan. In particular a
shared range element can protect its enclosing range while naming one selected
element; subsequent fields and selected operators project from the reference
carrier, not from the coarser range origin. The lowering query preserves this
distinction without changing access permissions, active-loan rules or endpoints.
When a call borrows a guard-protected field, its staged argument names the
checked field address. A base or interface parameter uses the corresponding
subobject of that field. The guard's stored loan continues to protect its
lifetime.

A text result whose owner is a reference to a borrowed carrier retains its own
producing loan. Its parent protects the carrier's physical storage, while the
separate stored dependency retains the carrier's external owners. A local text
binding is not a value copy of that differently typed entry carrier. Returning
text publishes its exact evaluated SSA value alongside the owner loan: the
value is the producing call's result or a copy from its retained local carrier.
The owner address is never a substitute for the text representation. A shared
reborrow through a receiver's nested reference field likewise retains the
abstract entry's selected permission; read-only access to the carrier shell
does not erase an exclusive field's authority or upgrade the shared child.
While that shared child is live, exclusive operations through the carrier
remain suspended, just as for a named borrowed carrier: a write, a mutable
method, an exclusive reborrow or a move through the carrier is rejected as a
parent use (`GTI-S2017`), for example `c.slot()` while `int&<o> v =
c.value()` is live. Shared uses are not. A loan counts as shared when
`mirLoanAdmitsSharedAccess` holds for it and for every loan between it and the
suspended dependency or reference: each is read-only through every composed
dependency and none was produced through exclusive access
(`MirLoan::exclusiveSource`). A read-only result of a `mut` method, and every
reborrow of it, is therefore not shared: while it is live the carrier admits
no read at all. While every live descendant of the suspended dependency is
shared, producing another shared loan through the carrier reads that
dependency, so a read-only method such as
`int& n = c.own_count()` stays callable while `v` is live, and a read-only
loan read through, or passed on as a plain scalar or text reference, keeps
working. A read that projects through the suspended dependency itself, such
as `c.box.value` while `v` is live, is still rejected. A reference parameter
or local reference to a borrowed carrier (`mut View& view`) is suspended like
a plain reference when a child reborrows through it. A read through it, such
as `view.h.count()` or `view.tag` while `Holder& p = view.peek()` is live,
overlaps only shared descendants and is accepted, as is a further shared
child such as `View& shell = view`. With `auto& v = view.items_mut()` live
instead, where `items_mut` is a `mut` method with a read-only result, the
same reads are rejected, as are shared methods on the carrier or its owner
that could replace what `v` points into. Its stored dependencies are still
checked separately, so the shell's read permission never stands in for an
external owner's. Direct access to unrelated owned fields retains its separate
permission. A suspended dependency is never treated as malformed MIR. A shared
local reborrow of an exclusive formal carrier, such as a reference binding or
the range binding of `for (x : formal)`, retains the formal's stored dependency.
A shared mapped result read through that reborrow selects the dependency as
its parent; the suspended formal shell is the reborrow's ancestor rather than
a competing sibling. The reborrow never selects it for an exclusive result,
and the formal itself stays suspended until the result ends.

A loan reached through a local carrier's stored reference field reborrows that
field's `Stored` group. For example, `o.v.get()`, with `mut Outer o{view}`
holding `mut View& v`, records `o`'s group as its stored dependency, and its
source `o.v.*` canonicalizes to `view` through that group. Using such a loan
does not conflict with the group it was reached through, and neither do its
own reborrows, the same way a child does not conflict with its parent. A
direct use of the referent or its owner (`view`, `holder`) still conflicts with
the group, which stays live. Through a `mut` stored reference, the loan also
borrows the carrier field itself (`o.v`, from the group's carriers and
designated fields), so a write or move of the carrier, or a call that mutates
it, conflicts with the loan while it is live. This carrier rule does not
consult `MirLoan::exclusiveSource`, so a read of the carrier or through the
group conflicts with such a loan too, even when producing it needed only shared
access. That includes a shared result such as `o.v.peek()`. Through a read-only stored reference, the group alone keeps the
referent borrowed, as a shared reborrow does in Rust: the carrier may be read,
moved, passed to a `mut` parameter and have its fields written while the loan
is live. Assigning the whole carrier still conflicts with the loan, although
Rust accepts that assignment.

A read through a read-only carrier and a further reference field is the
exception. `w.o.v.peek()`, with a read-only `Outer2 w{o}` holding
`mut Outer& o`, reaches `view` through two stored references. Rust decides
which carriers such a reborrow keeps borrowed by walking outward from the
innermost dereferenced reference: a `mut` reference adds the next outer one,
and the walk stops after the first shared one. MIR records one stored
dependency per loan and not which references on the path are `mut`, so such a
loan keeps conflicting with the group it was reached through, and the read is
checked as it was before this rule existed. An element read such as
`w.o.v.peek().items[0]` is therefore still rejected where it is made.

A call on such a result borrows the result, not the carrier field. In
`o.v.get().items[0]`, or `items[0]` after `auto& items = o.v.get().items`, the
element loan is a child of the `get()` result loan and is rooted at the place
the call borrowed (`o.v.*`). The same holds for a call result passed as an
argument: in `first(o.v.get().items)` the returned reference is derived from the
`get()` result loan. Lowering never replaces a call result's owner with the
storage that a carrier field currently names, because the result does not lie in
that storage. Only a shared call whose receiver is read through one read-only
local carrier's reference field, such as `o.v.peek()` with `Outer o{view}`,
borrows that field's current referent (`view`), as program verification replays
it. A receiver behind a further reference field (`w.o.v.peek()`), a `mut`
method's receiver, or a carrier that may be replaced keeps its selected place.

A receiver's field carrier, such as `this.o` in a method of a class holding
`mut Outer o`, has no local `Stored` group. Its reference is represented by the
receiver's abstract entry group, which designates `this.o.v`. A use of storage
enclosing that reference (`this.o` or `this`) does not otherwise reach the
external referent, so it is independent of loans of that referent. Through a
`mut` stored reference, however, the use reaches the referent: a mutable use,
such as `grow(this.o)` or a `mut` method of `this.o` or `this`, conflicts with
every live loan of the referent, and any use conflicts with a live mutable loan
of it. Through a read-only stored reference, shell uses stay independent.

A returned carrier assembled from independent reference-returning calls keeps
the parent of each additional input separately. Its second input is not a child
of the first input's unrelated storage. Field-mapped return verification also
preserves an owned receiver's explicit input borrow permission, without deriving
writable access merely from a mutable place. These are compile-time provenance
facts; they introduce no runtime loan state or allocation. A field mapping
that names the whole borrowed input selects its staged physical address, even
when that object stores several external references. A mapping naming a stored
field instead selects that field's referent. The input stage and complete-set
flow independently retain and verify the external dependencies in both cases.

A temporary view of a carrier's physical storage retains the carrier's
external authority as one stored dependency. If selecting the receiver also
selected that same authority as a parent, lowering removes the duplicate
parent edge. This applies to shared cleanup-bound owners as well as exclusive
carriers; it does not remove the dependency or shorten its cleanup lifetime.
The verifier continues to reject duplicate parent/dependency identities and
retirement of an independently owned provider before its dependent cleanup.

Unique allocation of an already-built class value uses the selected generated
copy/move policy. HIR stages a generated move as a consuming same-type value,
not as a callable shared-reference formal. MIR reuses the separate checked
`AllocateObject`, construction and raw-storage retirement protocol: exhaustion
precedes transfer into allocated storage and aborts without cleanup; a later
constructor failure drains the unpublished allocation and the applicable
still-owned inputs and caller cleanup. The private generated-construction
shape query is shared by lowering, verification and backend admission; program verification also
checks the exact class's generated special-member policy. No public factory
name determines language meaning or bypasses deleted/private constructors.

## Representation

HIR and MIR program catalogs own their derived class-type lookup indices.
Copy or move assignment discards cached row positions so the replacement
catalog retains first-match lookup semantics, including duplicate types.
Readers share an index only while its catalog is stable. These derived indices
are neither serialized nor part of staged-program identity.

Bodyless generated default construction uses an explicit ordinary `Construct`
with zero inputs and no constructor target. Whole-program verification requires
the unique concrete owner's generated default policy and absence of an
initializer schedule; ordinary materialization, publication and cleanup remain
mandatory. Temporary receiver/argument proofs and effect analysis consume that
same construction operation. A targetless ordinary `Call` cannot stand in for
construction; native/deferred calls retain their separate typed targets or
invocation capabilities.

The existing one-input passive-union family is proved separately: the exact concrete union,
sealed overlapping layout and first declared field type must match the input.
That proof grants no ordinary call target, default-constructor policy, cleanup,
borrow, failure or precise effect authority.

A passive scalar value return preserves its source operand type and declared
body return type. The MIR-owned scalar-return query proves an exact type or
uses the existing shared context-free initialization-conversion rule; it does
not repeat assignability or decide literal-dependent narrowing. Semantic
contextual typing must already give a narrowed integer literal its exact type.
Scalar results use value/constant/copy/move carriers. A copy/move's claimed
source type must equal its exact selected place type before choosing either an
exact return or an initialization conversion; ordinary operand and availability
checks remain mandatory. Address or loan carriers cannot stand in
for a by-value scalar. The query applies to the destination type: a reference
return can intentionally carry a referent-typed address operand and retains its
independent return-loan authority. Aggregate, enum, text, callable, raw and
ownership return families receive no new authority from this scalar rule.

Raw address conversion uses `Compute/Convert` with one evaluated pointer value.
The independent `rawPointerConversion` query is shared by body verification and
production backend admission: only typed/void or same-pointee conversion is
permitted, pointee constness cannot drop, and no loan, raw-memory access,
ownership transition or failure metadata can be attached. Semantic pointer
conversion intrinsics lower away before MIR. Existing numeric `Convert`
contracts are not relaxed. The current backend keeps a native typed pointer
slot inside its private raw-address carrier and copies its representation for
inert transport/conversion; it does not make an integer round trip the storage
authority. Conversion of an expired address stays inert and does not establish
permission to access it.

### Terminal calls and caller locations

Concrete functions and calls retain semantic `neverReturns` and `tracksCaller`
contracts. A terminal call has an explicit `Unreachable` normal continuation;
its defined-failure successor uses the ordinary failure record and reverse-order
cleanup. Enclosing expressions do not manufacture an SSA result or evaluate
later arguments after a terminal operand. The impossible normal continuation
may retain lifetime bookkeeping and the primary full-expression boundary, but
not ordinary computation or a return. Independent verification checks both
the selected declaration contract and that continuation. A terminal source
function cannot contain a reachable `Return`.

Caller transport is a separate fact from failure effects. A tracked MIR call
to a trusted intrinsic retains an immutable, AST-free declaration contract
issued by semantics, including its declaration identity, intrinsic identity,
control flags and semantic snapshot. HIR checks the source call that selected
that contract; MIR checks the flags and snapshot independently. Intrinsics do
not acquire an ordinary executable function target merely to carry attributes.
The sealed declaration inventory retains those selected intrinsic declarations
even without executable instances. The same semantic control witness seals
ordinary declaration flags, including declarations without a retained body;
each MIR intrinsic witness must equal its exact sealed declaration witness.
A tracked MIR call
contains the exact semantic `CallerLocationOrigin`, its canonical artifact-local
site ID, and whether the enclosing tracked function forwards its incoming token.
`MirBody::hasCallerLocation` must agree with its concrete function declaration.
`FailureMetadata` binds caller anchors separately from actual detector origins;
the artifact descriptor admits the union of genuine detector outcomes and the
bounded caller-tracked terminal outcomes and the checked local outcomes of
explicitly tracked intrinsic declarations at caller anchors. This includes
nonterminal condition checks such as missing-key detection. The metadata keeps
this reporting inventory separate from local detector assignments. A caller anchor does not
invent a local detector or make a failure-free wrapper fallible. Inline and
cold record publication both select that same verified caller token; the
detected category and detail remain those of the exact intrinsic.

The trusted `Panic` intrinsic reads one text view and is terminal, caller-tracked,
and a conservative optimizer barrier. At detection it selects the caller token
and snapshots the message into the version-two runtime record before cleanup.
The local detector origin remains independently verified. Calls, joins, and
cleanup propagate that record unchanged. No public `std::panic` spelling,
ambient thread-local caller state, native unwinding, or backend-inferred control
flow supplies authority. Deterministic MIR serialization records the declaration,
instruction, body, and caller-assignment facts (`mir-v113`, `mir-body-v91`).

Caller-token consumers are panic and the identity-bound inactive-result
failure operations used by source result classes. This does not change
`source_location::current()` to inspect an incoming dynamic token, extend
tracking through native function pointers, or implement a call stack.

### Constant-execution foundation

Immediate invocation results extend the existing constant-substitution inventory
with passive aggregate constants. A `Compute/Literal` stage marked as a
constant substitution has no scalar `literal` payload for an aggregate: its
unique HIR value identity selects the exact inventory value. It has no operands
or call/constructor target. Verification checks the publication schedule and
validates aggregate fields, element types, active sum alternatives and passive
lifetime against the complete program catalog. Native emission materializes the
proved value using target layout; scalar arrays remain SSA values, while records
and record-containing arrays use their ordinary object storage representation.
The C++ backend fails closed for aggregate body-constant publication.

Statement-level immediate completion leaves no MIR runtime call: HIR retains
the source-bound proof for a successful standalone `consteval void` statement
and lowers only the completed statement. A bare return selecting an immediate
constructor enters the same constant-substitution inventory as other passive
aggregate results. Its literal is bound to the return full expression; MIR
verification checks the typed constant, and LLVM materializes the proved value.


`mir_constant_evaluator` provides a bounded execution service over
canonical unoptimized MIR. It first runs ordinary whole-program verification,
then applies a bounded constant-execution profile at the selected function and
each executed operation. The initial profile covers by-value scalar functions,
local storage, checked arithmetic/conversions, branches, integer/character
switches, loops, recursive
constexpr calls, fixed arrays, and read-only text inspection. Fixed-array
`Aggregate` construction, default elements, by-value passage, size observation,
and nested `Index` places use exact typed constants. Binding and temporary
projections share one canonical root cell; writes replace the immutable array
along the selected path, preserving independent copies. Array materialization,
projection traversal, and backing-vector copies consume the shared step budget
before allocation. Index bounds fail at the executing MIR instruction.
A staged index check validates the selected place even if one of its fields
has been moved. Reads still check whether the value they access is live.
Conditional temporaries publish their values into the hidden slot selected by
the MIR cleanup obligation. A consuming call through a retained receiver
retires the original place so cleanup skips values the call moved out.
`GTI_TRACE_MACRO_STEPS=1` writes each step-charging evaluation's record to
stderr: a `macro-step-begin` line with its step limit, one `macro-step` line
per charge, and a `macro-step-end` line with the (steps, failure, message,
function, block, instruction) tuple the evaluation reported. `message=` names
the failure's detail text from one table in the evaluator; a procedural macro
prints that text as its diagnostic, and other constant contexts print their
bounded-limit text. Each charge line carries the tuple the evaluation would
report if that charge were the first to overrun, so the outcome at every
smaller limit k is the first line with `before + amount > k`, or the end tuple
when none overruns. Where a caller sets a failed charge aside, the charge that
then reports the limit adds nothing and overruns at the same count, so the
set-aside charge carries that report's failure and message. The record is
observational: it charges nothing and changes no result, and a traced
procedural request runs whole rather than replaying a staged prefix.
Passive structural records also admit by-value parameters, local copies,
field/index projection composition, field mutation, and returned values. Their
exact class instance supplies field-symbol/type identity; external constant
arguments are checked recursively for complete, exactly typed fields. Passive
drop bookkeeping retires local storage without invoking hidden user code;
active cleanup uses the transient lifetime profile below. Source constructors with explicit semantic
constexpr eligibility execute the same MIR body and produce one fully initialized
receiver. Each field must have one explicit, non-reference initialization stage;
trivial fixed-array fields now retain their exact `Initialize` write as well as
the constructor-stage boundary. Failure-effect proofs require that exact write
for both passive scalar and fixed-array fields; computing an aggregate value
without publishing it into the field is not proof of a completed constructor.
Declaration defaults and nested source construction expressions lower to this
same selected schedule; generated default constructors execute it too. Before execution,
the profile checks that every explicit field has its exact MIR initialization
write; a declaration-only initializer must not become a spurious
uninitialized-constant failure. Read-only and mutable constexpr
methods use an exactly typed receiver through ordinary `This` projections,
including nested fields, arrays, and further method calls. Only constructor
frames may initialize receiver fields. After those writes, a constructor body
or mutable method may edit a mutable field under the ordinary loan rules.
Materialized result receivers read the exact MIR `Value` root; their passive
storage is retired at the represented move/drop, not reconstructed as a binding
or kept alive independently of full-expression cleanup. A temporary produced
only in a conditional arm or a `&&`/`||` operand lives instead in its
CFG-promoted hidden `Temporary` slot. Its producer, as the shared
materialization query resolves it, publishes the result into that slot when it
completes, whether MIR retargeted the producer there or arms the slot's
obligation on its `Invoke` success edge. Argument and receiver borrows of the
slot therefore read the produced value, and the post-merge drop retires only a
slot that its operand produced.
Consuming method receiver preparation also designates that same materialized
root. A move-value receiver `CallInput` does not introduce a second owning
constant snapshot: field moves in the callee retire the caller's exact selected
paths, and subsequent receiver-shell cleanup skips those moved fields. Ordinary
by-value argument transport remains independent.
Entry string-view dependencies are backed by immutable constant bytes.
Checked read-only and mutable reference parameters, automatic bindings, and
returned projections use verified MIR loans. An executor-local location retains
the live frame/root cell, resolved field/index path, referent type, maximum
access, and storage epoch. Indices are captured at formation, not recomputed
after a call. Root, reference, receiver and field permissions cannot be elevated
by an expression's read-access annotation. Ordered borrowed call inputs preserve
the location through SSA staging; mutable callee writes update the caller's
cell rather than an argument snapshot. Internal reference results must retain
a live enclosing-frame origin. Borrow activation and `EndBorrow` retain their
ordinary reservation/endpoint roles; movement, initialization and drop retire
the relevant storage generation. No target address or persistent reference
identity enters `ConstantValue`. Source reference-return validation and ordinary
MIR verification still prevent local escape and conflicting loans.

Immutable aggregate storage is replaced on writes, so independent copies cannot
become aliases. Location path traversal/copying and backing aggregate updates
consume the shared budget. A `void` call completes as a unit result without
manufacturing a scalar constant. At the external service boundary a reference
result is its observed value and a mutable input is isolated executor storage.
Only a leading checked reference-binding dereference is transparent; arbitrary
pointer projections, stored-reference carriers and runtime calls remain
ineligible. Untaken runtime-only
calls do not execute. Rewritten/tombstoned instructions and optimizer-produced
control flow cannot determine constant eligibility.

Ordinary payload-free enums use the semantic enum catalogue's nominal identity
and exact underlying integer domain. `EnumConstant`, exact-type comparisons and
enumerator switch labels execute here, including enum locals, record fields and
array elements in mutable builders. Value reads of resolved enumerators lower
to constants; explicit place formation and source borrowing rules are unchanged.
A constructor whose text field publishes through the constructor record,
without an explicit `Initialize`, still executes in this profile: the field
takes its initializer's exact SSA value when the body completes, and the object
keeps declaration field order. The compatibility walker is required only when
an executed body holds a payload-enum place or value; a type that merely names
a payload enum, such as a reflected field metaobject, does not force the MIR
profile.
Payload enums retain their exact concrete type, active variant and ordered
active fields in immutable constant aggregates. Existing `PayloadConstruct`,
`PayloadExtract` and switch MIR execute their ordinary verified selection rules;
there is no payload-enum AST interpreter. Constant argument checking validates
the exact variant and every active field recursively. Checked observations use
executor-local locations including the variant and field index, so an inactive
or moved field cannot be read. Consuming receivers own their incoming snapshot;
active enum cleanup follows the canonical selected-variant recipe, including
transient exclusive owners. Neither stored references nor live allocations may
persist in constants. These operations share the existing work and lifetime
limits and cannot fall back to AST execution.

Constructor reference inputs use the same location transport as function
inputs, preserving source/access/epoch and writes through mutable arguments.
Generated defaults are structurally eligible, not implicitly source-marked
constexpr. The selected initializer inventory and each exact field write are
still verified; stored borrows and unrepresented in-place
constructor targets are not silently executed.

Transient exclusive allocation uses the ordinary `AllocateObject` followed by
selected construction, or the scalar allocation intrinsic. The request-local
heap assigns monotonic typed identities, not target addresses. Pointee loans
retain allocation identity, access, projection and generation; reset/replacement
cannot leave a live checked reference to freed storage. Projected movement
retires the exact path while preserving the surrounding object shell. Result
extraction retains its payload origin so propagation neither drops a moved
payload twice nor hides it in a copied SSA value.

Initialize/Move/Reparent/TransferOut/Drop lifecycle events drive active cleanup.
`MirDropType` supplies exact destructor identity and ordered subobject recipes;
execution does not rediscover cleanup from C++ representations or public names.
Source destructors execute their verified body, then the remaining subobjects.
An executed failure ends the constant request immediately and retains its body,
instruction and source identity; no resulting constant or heap is published.

Concrete pack roots remain grouped binding cells, while concrete call signatures
are expanded. The executor maps declaration bindings to those exact elements,
including empty packs, without changing MIR's call-input evaluation order.
Transient owner nodes are accepted only inside this executor. Inputs and final
results are recursively checked to reject imported or escaping owner identities;
active-cleanup result types and leaked live allocations are also rejected.
Allocation identities and live logical heap size have separate deterministic
bounds in addition to shared execution/depth limits. These profiles do not
extend the AST compatibility execution path.

The service returns `ConstantValue` or a failure carrying the concrete body
address, block, and instruction identity, including constructor failures.
One shared step budget covers instructions and
terminators across calls, with an independent call-depth bound. Integer,
floating-point, conversion, and text operations reuse `constant_evaluator`
kernels rather than host arithmetic or native C++ evaluation.

Semantic constant requests now use this service for completed function, method,
and constructor roots through staged HIR lowering. Direct calls do not need a
free-function wrapper. Tests assert execution
metrics with the frontend stopped at semantics: array extents, static
assertions, and compile-time branch selection do not wait for whole-program
HIR. Located MIR failures map back through the staged HIR source expression.
The source language still has a broader existing subset than this initial MIR
profile. Unsupported staging/profile cases retain the legacy evaluator;
executed work is charged to the same budget, and arithmetic/resource failures
never retry there. Concrete type/value generic bodies use ordinary isolated
semantic reanalysis. New checked-reference calls never retry through the legacy
driver. Remaining construction schedules, mutable references,
and returned-view loans remain migration work rather than new exclusions from
the source language.

### Native procedural execution

A procedural macro runs either in this interpreter or as a native library in a
separate worker process, described in
[Native procedural macro worker](backend.md#native-procedural-macro-worker).
`GTI_MACRO_ENGINE` selects the engine for the whole process. Both consume the
same verified, unoptimized MIR. Ordinary constant requests always run in the
interpreter. Under `GTI_TRACE_MACRO_UNITS` the `macro-execution` record names
the engine that ran a request, `engine=interpreter` or `engine=aot`.

The interpreter dispatches each instruction and terminator to an operation
specialized for its kind. A failed operation, an exhausted budget or an
exception ends the body there. There is no engine that generates code inside
the compiler process. The one that existed until 2026-12 was removed, and a
tool started with `GTI_NATIVE_MACROS` or `GTI_NATIVE_MACRO_TRACE` set stops with
an error.

A restored program needs current failure metadata and verification.
A restored ordinary constant program, with no procedural function, is trusted
without verification. `GTI_COMPILER_VALIDATION` also verifies it, with no reuse
session, so validation records nothing the build would not record without it.
A stored program that fails this check stops the build with an internal error.
Procedural staging skips the fixed-dependency shortcut without that metadata.
Normal staging can still rerun an authenticated dependency program after
reverification. Only a restored program with the same input key and root
counts as a replay. The application backend's admission rules
are unchanged.

### Runtime representation

A source `return expression;` in a void body evaluates the exact void-typed
HIR expression through ordinary MIR instructions and failure edges, followed
by full-expression and lexical cleanup. Its `Return` terminator has no value
or return loan. Verification rejects either payload in any void body; no
runtime void value or result-publication obligation is introduced.

Plain MIR records and deterministic model queries live in `include/gti/mir.h`.
Operational contracts are separate: `mir_lowering.h`, `mir_verifier.h`,
`mir_effects.h`, and `mir_editor.h` own lowering, verification, program-effect
derivation, and transactional edits. The implementation mirrors those
contracts: body-local verification remains beside the model primitives in
`mir.cpp`, while cross-body/program verification, defined-failure derivation,
optimization-proof replay, and shared private verification queries are
compiled independently. A scalar comma computation contributes no failure of
its own. Each operand contributes its ordinary effects before the computation
selects the right-hand value. Deterministic printing remains in `mir_printer.cpp`.

Lowering has three lifetimes. `mir_body_lowering.cpp` owns body-local IDs,
scopes, loans, drops, CFG, and ordered source lowering;
`mir_lowering.cpp` owns program inventory and publication in dependency order;
and `mir_hosted_startup_builder.cpp` owns the generated entry schedule. No
backend reconstructs hosted-startup policy.

Core MIR also owns `MirBodyAddress`, exhaustive deterministic body inventory,
and const/mutable body lookup. Inventory visits the module first, then each
class's field and static-field initializer bodies, functions, constructors,
destructors, and lambdas in concrete-instance order. Owner zero is valid only
for the module; a zero, out-of-range, or owner absent from the addressed kind
resolves to no body. Optimizers and coherence checks use this shared navigation
authority rather than maintaining their own body-family switches.

`LoweredProgramBuilder` consumes that exhaustive inventory exactly once after
optimization. It verifies source-to-optimized coherence and publishes each
address, place domain, definition provenance, body role, source identity, and
generated-item requirement beside the optimized MIR. The resulting value has
no AST or HIR pointer. An implicit initializer is data-only only for the exact
empty one-block `Exit` shape, except `Module/0`: its verified implicit-zero or
constant storage stages remain `DataOnly`, while any merged `Initializer` step
makes the module row executable.

Instance-field initializer inventory includes declaration-only `Initialize`
rows for fields without a resolved declaration initializer. The source/HIR
bridge binds each such row to the exact root variable statement, field binding,
SymbolId and concrete type, and proves both field and statement initializer
absence. The shared MIR shape predicate recognizes only this exact instance
body/field identity with no value, operands, constructor stage, failure or
lifecycle effect. It does not authorize erasing a real initializer. These rows
declare storage, not an implicit value or reference loan: the constructor's
separately selected `This`-field writes and their publication remain required.
No corresponding exemption applies to locals, module/static fields or actual
constructor stages. Conservative inventory retention need not imply execution
of a declaration-only row and must not be weakened to avoid representing it.

The private C++ whole-program planner subsequently consumes the sealed lowered
inventory. Its representation snapshot owns an exact canonical `MirProgram`
copy, so planning checks structural equality rather than treating the
deliberately normalized MIR printer as an identity hash. Coordinated omission
or staleness is incoherent even when the remaining copied graph is internally
consistent. This is a fail-closed representation plan, not a new semantic
authority.

The generic body emitter is the production text step established by
ADR 016. `buildCppMirBodyEmissionMapRows` copies deterministic
representation rows — type, field-symbol, body-name/call-target, and
enum spellings plus payload-variant lifecycle facts drawn only from the extracted
`cpp_representation` authorities — and `CppMirBodyEmitter::emitBodyText`
emits body text from MIR and those rows alone, with no Program, semantic, or
HIR input. The former scalar-leaf, scalar-direct-call, class-default-cleanup,
owned-lifecycle, and hosted-failure body families are dissolved into the
general route. Admission is analysis-driven: fail-closed readiness plus the
`supportsBodyText` vocabulary probe decide every body before output. An
unsupported body rejects the whole compilation; it cannot select an AST/HIR
writer. Receiver-place handling and operation order are derived from MIR, and
the body-emitter suite requires every reviewed corpus identity to be text-
ready.

The lowered-program builder derives one `ProgramInitialization` item exactly
when the verified merged module plan contains executable initializer work;
exact `Module/0` is its body root. Each exact entry body roots one hosted-entry
item, which depends on program initialization when required. Declarations that
do not live in MIR body inventory, including enums, aliases, ABI/opaque/union
types, and unused generic templates, are copied into the active lowered
declaration tree before the builder seals the whole contract. Public backend
callers cannot supply individual rows or claim support.

Before publication, construction requires semantic and HIR analysis seals to
agree with the supplied `Program` and target, validates ordered source-unit and
active-declaration provenance, verifies program initialization and hosted
entry, exact-compares HIR/MIR storage and initializer plans, and verifies the
optimized MIR. This coherence evidence is not retained as backend input; a
successfully constructed `LoweredProgram` is the backend frontier.

`MirProgram` copies the selected execution profile from `HirProgram` as
immutable program metadata. Body lowering and optimization do not rediscover
it from host/backend flags. The current profile fact constrains frontend
global/static validity. Complete-check lowering can include unused,
non-generic standard-library method bodies; artifact lowering skips unreached
compiler-trusted declarations. When an included compiler-trusted
body contains an exact private thread or atomic intrinsic, lowering marks
that body as a dormant synchronization wrapper. MIR verification exact-checks
the marker, rejects it on module/hosted bodies or unrelated synchronization,
and otherwise rejects represented synchronization in the single-threaded
profile. Thus unused `<std/thread>` and `<std/atomic>` imports remain valid
without granting a backend or transform executable concurrent authority.

The combined deterministic serialization is currently `mir-v125`/`mir-body-v96`,
with `lowered-program-v35` declaration metadata. Function, constructor and
destructor instances and their sealed
declarations retain the resolved cold hint and default/hint/never inlining policy;
verification rejects a mismatching or non-source policy. These distinct combined
identities retain both macro result-region/local-initializer authority and
thread-local initialization, cleanup and reference-pack proof facts.
Compiled scalar linkage records also seal each callable's result type and
compilation-local source unit alongside its persistent declaration key. Imports
also retain validated interface optimization policy in their compiled bindings;
source-body HIR/MIR policy remains distinct from an imported declaration's policy.
Export bindings must agree with their source function's policy. Imports
bind against their exact virtual facade unit; exported overloads bind against
the selected root module. Scalar wrappers retain the GTI failure channel and
forward a fallible implementation's original result, status and failure record.
When the existing MIR cleanup analysis proves a compiled producer body only
propagates failure, its LLVM code forwards the caller's failure destination and
defers the inherited-cleanup check to the importing GTI call site. It performs
no observable cleanup before that check. Bodies with observable cleanup or
managed-worker containment retain their runtime checks; the self-contained
object profile continues to reject unresolved runtime dependencies.
The producer's cold failure-origin helper uses guaranteed inline memory
operations to initialize the existing fixed-size record without a libc call;
exact failure-channel self-copies erase before native code generation.
Class records also preserve semantic-selected virtual root/target declarations.
HIR binds each selection to exact concrete function and owner identities plus
successive direct-base paths; MIR verifies complete root coverage, signatures,
final target coherence and paths independently. Abstract classes may retain pure
targets. Lowered declaration and instance records seal and serialize the same
selection. These are backend-neutral facts; this metadata alone does not admit
LLVM virtual execution or prescribe a table layout or physical call ABI.
Represented polymorphic constructor stages may also carry an exact active-class
plan anchored after successful `InitializeBase`, or at entry when no state-bearing
base exists. Verification checks the selected instruction and success dominance;
optimization preserves that identity. Absence remains valid core MIR for existing
base-call families whose staging is incomplete, and requires a native admission
gate rather than an invented entry transition.
Every source destructor of a polymorphic class records the lifecycle-dispatch
transition to its own class (`MirDestructorDispatchState`, `mir-v117`). From
the destructor's entry, through its body and its own fields' cleanup, the
object dispatches as that class. The owner decided this rule on 2026-10-27;
see [backend lifecycle dispatch](backend.md#lifecycle-dispatch). Verification
requires the record exactly for those destructors.
Declaration-bound computed
type projections retain logical callable results independently of native ABI
result channels. The combined schema retains
complete borrowed-dependency-set proofs alongside foreign-storage inventories
and place identity. Loan selection records distinguish an evaluated stored
reference address (exact extraction value and carrier) from the external places
that may own its referent. Consuming selections also identify the exact old
dependency group in `transferredFrom`; this is a handoff claim, not a live
reborrow parent. An access through a selection loan is the selected
address itself or a field or element suffix of it: every possible owner has
the selected reference's referent type, so the verifier applies the same
suffix to each owner, while a dereference below the selection would leave
that owner set and is rejected. Body verification requires an existing, distinct group only
for a transfer-mode producer. Program verification must separately prove the
closed field-transfer prefix and preserve external ancestry after the old
carrier retires. The records alone grant no borrowing authority: independent
complete-value flow reconstructs every selected external origin, access mode and
active-alternative guard. A passive carrier with several reference fields keeps
that complete fact only across its exact sealed extraction prefix, until the
last field is transferred; ordinary whole-value moves still invalidate it.
The declaration format also retains exact external storage
names. Earlier versions record
checked borrowing capture modes, each concrete environment's invocation
capability, per-dependency loan parents, and exact stateless GTI function-pointer
targets. Reference captures retain ordinary checked-reference storage and
carrier origins; mutable captures make the environment non-copyable and require
exclusive invocation. Composed carriers retain every dependency and ancestor,
including dependencies transported through generic parameters and fields.
No native address or public library spelling replaces those checked facts.

A cleanup-owning borrowed result uses the same success-only call publication
protocol whether its source type is a class or payload enum, and whether or
not that type is movable: an immovable object with a stored reference is
constructed in its final storage, which does not make its construction
infallible or its obligation active before success. A failure-capable
producer initializes its result obligation only on the Invoke success edge;
the failed call publishes neither the result nor its dependent reference.
Borrow metadata does not turn an owning result into a reference-only call or
permit unconditional result initialization. MIR independently rejects missing
failure edges and malformed result activation.

Function rows retain optional declaration-relative complete result dependency
contracts. MIR independently validates
each declared alternative's exact concrete type, tag and dependency-free
payload layout, then reconstructs facts at every reachable normal return. The
actual alternatives must be covered by the declaration contract; additional
well-typed dependency-free cases are conservative, so optimizer narrowing does
not change caller lifetime obligations. Unknown return facts and a function
with no normal return cannot prove this contract. A program-local memoized
query treats recursive/in-progress callees as unknown; declarations cannot
justify one another cyclically. Exact direct calls use only independently
verified target contracts, and failure successors receive no result fact.
Value-annotation and return-contract checks share the same producer/storage
dataflow reconstruction. These facts neither establish nor replace ordinary
loan, access, escape, movement or cleanup proofs.

When a read-only method returns a single-reference view tied to its receiver,
a payload constructor can retain that view under the active variant. MIR
checks the actual receiver stage, its stored loan and the concrete reference
field in the result. A method borrowing through a payload pattern binding
uses the guarded field path to select the external owner. The call still
produces the runtime address. Copying an owned record of inline scalar data
out of a fallible borrow carries its value independently of the access loan.

When a function returns a reference through an enum pattern, a field
owned by the enum can only lend the lifetime of the enum borrow. A stored
reference can instead lend its own lifetime. Semantics resolves the lifetime
arguments for each variant and records which parameter, payload lane and
field path can supply the result under all declared bounds. HIR and MIR
carry these rows with the function contract. The staged MIR format is 9.
Older programs must be rebuilt because they lack these rows.

For a projected stored reference, the return loan retains the owner while
the operand names the selected field's address. Body verification checks
the binding's unique dominating initialization and the projected access.
Program verification matches the extraction and field path to a supplier
for the active variant. Another field of the same type cannot substitute
for one whose lifetime satisfies the contract.

When a borrowing object moves into an enum payload, its stored loan
passes to the enum. For a guard, the transfer must match the staged
argument and cleanup handoff. The enum keeps the owner borrowed through
destruction. A pattern borrowing the object in place depends on the
enum's guarded loan. An empty local alternative can omit this dependency
only when its payload-free construction and absence of writes are proved.
A passive class result returned by a factory can also move directly into a
payload through `MoveBorrowedTemporary`. The body proof requires its exact
call result, materialized value/drop, single executable argument use, prepared
parameter and unconditional reparent/transfer events in the same full
expression. Every shared reference field retains its original source,
parent, access and path under the selected payload field and variant guard.
The program verifier independently checks the complete ordered field mapping;
this ancestry adapter supplies no proof for missing or unknown owners.

Moving a named class into a payload hands over every dependency with its own
source, parent and access. Independently supplied fields therefore keep
separate parents, and body verification checks each source against its own
parent. A local holding several separate groups, as after a store of text into
a class that also stores a reference, has no single payload dependency set.
Lowering rejects that payload as a borrow error
(`PayloadUnresolvedBorrows`); it never picks one of the groups. It reports an
argument whose owners it lost track of in the same way.

Control-flow joins and loop exits keep every group a local may hold. A group
may join when it is parentless or reborrows a formal's own entry loan, which
lasts for the whole body. Any other parent makes the join unrepresentable.

A class's reconstructed reference set survives a store to one of its fields,
or an exclusive borrow of that field, only when neither can change a
reference. Every step must be an ordinary field of one concrete record whose
type can hold no borrow and has no tracked alternatives. A store of literal
text also qualifies. Any other change makes the set unknown. When such a store
reaches a payload construction without the whole object being replaced in
between, verification reports the same borrow error. Other unknown payloads
stay internal errors.

A by-value conditional carrier formal, such as a payload enum with a reference
alternative, names no single stored reference. When such a function's complete
result contract is independently proved, the per-function return summary
admits that formal as its argument origin, as it does for a complete reference
result. When the function returns the formal whole, its `Return` loan must be
the one `Borrow` of the formal's guarded entry group, taken from the formal's
typed entry contract, with the same source, access, guards and paths. The
group's designated fields are then the source paths that the returned-field
contract of a class result is compared against. Relaying another function's
result for such a formal, as in `return relay(std::move(slot));`, is not yet
admitted: call lowering publishes the referent place while the call-result
check expects the argument's own place.

The shared context-free result-domain utility combines alternative suppliers
for one exact result field/guard/access as an OR. It preserves every available
supplier and treats an unresolved supplier as unknown even when another is
available. Only independently impossible suppliers can eliminate a case; an
empty required nested domain also eliminates its containing case. Eliminating
every case is a distinct no-normal-result state, never a complete empty result.
The utility only handles typed guard/domain relationships. Semantic analysis
and MIR must independently establish the actual argument origins and supplier
states; neither shares an origin interpreter or trusts the other's attached
facts. Nonempty call substitution preserves the complete guarded external
dependency group rather than selecting one representative origin.

A complete mapping may name static storage: its origin is `Global`, with the
storage symbol in `globalRoot`, and its source path is built from that
storage's own type. A capture-free `Symbol` place identifies that storage. The
completed module, initialization plan and hosted startup adapter participate
in independent whole-program verification after body lowering.
A carrier whose contract names a global borrows the global's storage-typed
place, not a place typed as the carrier. The per-input returned-field checks
skip `Global` mappings, which have no call input; the global-origin check and
the complete-set flow verify them. A mapping may also name caller storage that
contains the referent, such as an accessor receiver, an owned element buffer or
an owning handle's checked pointee, provided that storage is reached without a
stored reference and stores none itself. A dereference through a class ends
that path. Published dependencies keep a `CallResult` accessor as their parent
together with its exact source, as reference loan facts do; a parentless
referent names the exact input place, either the reference argument's place or
a by-value carrier's `Stored` sources. Dependency transport compares sources
structurally: distinct place ids with one root, binding, symbol, capture,
temporary, value, loan, projection path, type and access are one source, as
when two calls through one reference formal each create a dereference place.

A complete enum result maps access per destination field. A mutable input
can supply both a shared field and a mutable field in its declared region;
the shared field retains every supplier that region permits. Composed-call
verification must compare those complete field/access/guard tuples rather
than flatten each input to its formal parameter's permission. For this
mixed-access case, a lazy verifier-local reconstruction checks executable
normal returns transitively before using the full declared contract. Unknown
or recursive callees and unproved borrowing constructor chains provide no
evidence in that lane. Direct owned binding storage can prove its own checked
address; foreign storage, raw pointers, dereferences and attached result claims
cannot substitute for independently reconstructed reference authority. The
ordinary availability, parent-loan and owner checks still apply separately.

Constructor rows also retain complete result contracts. For a conditional
borrowed field, verification requires the exact `Initialize` destination and
operand, its independently reconstructed complete value fact, and a distinct
escaping Stored field group published after initialization. Publication must
preserve every origin, access, path and guard before retiring the producer's
group. That group is either the fresh loan of the producer that constructs the
value, or, when the value is a whole-value `Move` or copy `Load` of a by-value
formal, the formal's guarded entry group. The verifier takes that entry group
and its complete contents from the formal's typed entry contract, never from
the value annotation, and requires the transferred value to still hold exactly
that set, so a formal written before its transfer is not accepted. The
published field group remains active at every normal constructor
exit. Known-empty alternatives require positive typed evidence and publish no
manufactured loan. The current source constructor slice uses an empty body
and one common nominal field prefix; unrelated sibling obligations cannot be
dropped during projection.

A direct reference result supplied by several mutable parameters publishes the
result's declared access for every possible owner, rather than retaining the
call's temporary exclusive access. Returning a secondary supplier publishes a
fresh return loan with the same rule; it never reclassifies that parameter's
entry authority. The program verifier independently checks owner completeness
and access, while ordinary loan conflicts continue to protect every supplier.
Single stored-reference path discovery includes inherited class fields, with
multiple paths remaining ambiguous rather than selecting an arbitrary base.

A consuming receiver transfers its complete stored group through the ordinary
ordered call-input stages. A reference result may outlive the consumed shell
only when the independently checked callee contract derives it from the
retained external owners. Exact receiver entry identity and access, selected
alternative proof, group transfer and retirement remain separate requirements;
a receiver-owned origin cannot escape its destroyed shell.
Initializing a distinct direct field of the same exact non-union record does
not erase the retained field's complete fact. This separation is proved from
the concrete record and its declared field identities, not merely unequal
projection labels. Whole-object writes, unknown roots, union overlap and
unproved indirect projections retain conservative invalidation.

Program schema 111/body 91 also carries a call-local excluded-normal-result
flag for direct reference-result calls. This is distinct from a declaration's
`noreturn` contract: the callee can return normally for other inputs. Semantics
must establish that every supplier in the callee's complete normal-return
contract is excluded by these exact inputs; HIR retains the source-bound
selection proof. MIR independently reconstructs that exclusion from the
verified callee summary and the actual incoming dependency groups before
allowing a call with no result loan. Missing or unknown input facts cannot
establish exclusion. The call retains its effects and failure continuation,
while its normal continuation is unreachable. It cannot publish a result,
invent an empty reference dependency, or form later argument/receiver stages
after that terminal evaluation.

Program schema 110 also preserves whether a function's resolved
result-region constraint was explicit source intent. Concrete HIR and MIR
function rows retain that bit alongside the formal/receiver origin; an explicit
constraint for a reference-bearing result without a resolved origin is invalid.
A generic constraint can be vacuous for a concrete dependency-free result while
retaining its explicit source intent. Source-to-IR tests establish
preservation, while MIR checks the resolved contract against executable return
facts. MIR does not inspect the AST to rediscover a completely erased source
annotation. This distinction prepares conditional complete-result contracts to
retain explicit restrictions without inventing a dependency for an empty
alternative; nonempty conditional call transport is not yet enabled by this
metadata increment. Body serialization remains version 90.

Version 105/body 86 additionally distinguishes absent borrow-set evidence
from a complete producer-attached set, including a proven empty set. An empty
payload construction names its exact concrete enum alternative; MIR checks
every active field's dependency-free traits against the sealed type tables.
Typed nested alternative paths accompany the set, independently of the real
origin-bearing loans. Dependency-free complete sets also follow exact local
initialization, copy, explicit/implicit move, value stages and branch joins.
The existing forward-dataflow solver independently reconstructs that transport
from constructor instructions and physical carrier storage; it does not use
an attached claim as its premise. A join preserves every possible alternative;
an unknown predecessor, moved source or mutable call cannot manufacture empty
evidence. Existing availability/lifecycle/loan checks remain authoritative.
The semantic loop visitor conservatively forgets incoming exact-alternative
facts, rather than treating its single visit as a proof for every iteration;
a dominating construction inside the loop can establish fresh evidence.
Conditional nonempty loans, loop-carried conditional dependency contracts and
declaration-owned result-summary proofs remain implementation goals. This
infrastructure does not admit reference-bearing enum payloads yet.

Version 107/body 88 preserves typed active-alternative conditions on the primary
loan dependency as well as each additional dependency. Conditions retain exact
enum identities and nested subobject paths across semantic, HIR and MIR records;
they are not qualified as body-local origin places. Until the active-alternative
proof is implemented, the verifier rejects conditional primary and additional
loans symmetrically rather than silently treating the first field as
unconditional.

Checked erased-reference operations preserve the exact origin and access while
changing the referent type. Restoration is explicitly unsafe and retains its
checked lifetime witness. The GTI function-pointer operation records either one
safe function instance or one stateless lambda instance, with its exact signature;
invocation uses the same explicit failure and cleanup protocol as other GTI
calls. It is not a native C callback adapter. Reference-field initialization
through a checked helper verifies the actual returned reference and publication.
The native reference-initializer representation currently admits a no-failure,
single-reference-argument helper within a reference-initializer prefix; the
helper executes once, in order. Supporting fallible or later-field reference
initializers requires an explicit preparation schedule, not a substituted input
address or duplicated helper call.

Version 101/body 84 reconciles
the checked range endpoint parking/publication inventory and shared failure
cleanup with the scoped-task contract introduced on main in version 100/body 83.
That contract adds exact
scoped-task adapter/loan groups and each adapter's scoped operand identity.
The private synchronous `ThreadScope` call consumes each exact task once and
retains its checked dependency loan through the operation's normal and failure
continuations. Program verification replays the operand's actual origins,
field paths, access modes, structural scoped eligibility and exact callable
entry. Body verification requires all task loans live and rejects overlapping
exclusive sibling accesses. Neither an empty group nor borrowed transport
changes the ordinary owned-thread contract. Concrete generic and pack forwarding
preserve each task's exact entry origins, including multiple reference fields
and repeated types. The production backend emits the complete group through
the scoped runtime service; the source-defined `parallel_invoke` wrapper maps
its recoverable status after join-all and cleanup. Cleanup-bound borrowed pack
elements retain separate lifecycle loans through their exact element drops or
owned handoff. Whole-binding identity alone is insufficient to discharge a
different element's obligation.

Fresh-value transport distinguishes lexical loan lifetime from active object
cleanup. A freshly constructed borrowed carrier can have no destructor work
or cleanup slot. Its unique SSA consumption remains required, and the concrete
class's independently verified active-cleanup fact controls whether a slot is
necessary. Absence of a drop instruction alone never proves trivial cleanup.

Version 99 records each
failure record's kind, producer or shared-cleanup continuation, and adds the
`ContinueFailure` terminator; see
[shared failure cleanup](#shared-failure-cleanup). It retains exact concrete
integral and payload enum identities, including their type/value arguments,
alternative fields and lifecycle facts. Version 95 also records
generated-default constructor identity explicitly on each constructor instance
and the independent generated-schedule obligation on concrete class rows;
backends must not infer that identity from its parameter count. Version 15
retains both exact enum identity and that obligation in detached declarations,
so removing both a constructor row and its selected target cannot authorize a
native default call. The combined revision preserves the retirement of sparse
capability/intrinsic and initialized-slot proof identities and deterministic
per-function NUL-result policy. Older version descriptions below record their
original additions, not an alternative current schema.

Concrete class rows retain transfer/share policy and any substituted unsafe
capability condition. The verifier checks that a conditional policy retains
its condition and that its result agrees with the concrete MIR capabilities.
Conditions are bounded, topologically ordered graphs of typed transfer/share
queries and conjunction/disjunction nodes. Semantics resolves source concepts
and transparent queries into this graph; HIR substitutes every leaf's type, and
MIR replays the graph without consulting public names. The one-parameter unsafe
assertion is a singleton graph. Nominal facts remain frontend-owned, while real
builtin aggregate components compose those facts. Removing the condition or changing the derived
capability is invalid MIR. The declaration catalog preserves the generic
condition in `lowered-program-v17`, and optimization replay includes these facts.

MIR also copies the artifact program kind and a pointer-free
`MirEmbeddingPlan`. Each canonical row names the exact source
`MirFunctionInstance`, semantic declaration, signature, public symbol, and
request span selected by HIR. Program verification requires a non-empty ABI-v1
plan for a library, no plan for an executable, strict symbol order, unique
function roots, source definitions with GTI linkage, and no hosted startup or
process-lifetime callback adapter. Optimization coherence treats the entire
plan as immutable non-body policy. `LoweredProgramBuilder` exact-compares the
semantic/HIR/MIR chain and copies the rows into `LoweredEmbeddingPlan`, where
future wrapper and header backends can consume one sealed source of truth.

Exact generic enum identity and dormant embedding rows share the current
combined schema, which preserves embedding rows for dormant library snapshots
and uses the same current version for executable and library programs.
Storage ownership and conditional capability verification query enum traits by
the full concrete `SemanticType`, including type/value arguments. A primary
enum declaration ID does not identify a generic instance. Payload catalogs
provide the authoritative ownership, borrowing and concurrency facts folded
from actual alternative fields; nominal generic metadata does not become a
stored component. Missing exact rows remain invalid rather than granting a
storage or capability exemption.

Concrete parameter-pack elements retain the exact enum catalogue traits, just
as nominal classes and lambdas retain their resolved traits. Body verification
checks the pack root, element index, type, access and availability; program
verification checks enum traits against the exact integral or payload enum row.
Payload enum relocation and lifecycle facts must not fall back to the generic
scalar-enum defaults. This also applies to enum pack places synthesized while
lowering constructor arguments or loans. Owning payload enum elements in
by-value packs use the same semantic transport eligibility and individual
ownership obligations as ordinary by-value parameters.

The combined serialization is `mir-v113`/`lowered-program-v22`, preserving
embedding rows, exact generic enum metadata, and concrete class alias catalogs.
Each class alias row carries its primary semantic declaration identity and exact
concrete type. The independent detached verifier rejects omitted, duplicated,
foreign-owner, and wrongly substituted aliases; program verification rejects
open concrete types and duplicate identities. Declaration-bound value argument
expressions are serialized as owned typed metadata, never evaluated by a backend.
Those program/declaration additions did not change body operations. The
`mir-v97`/`mir-body-v81` cutover removes the private prefix semantic/intrinsic
family and construction-preflight instruction and field. Ordered call inputs
now have no private extra-use exception; source capacity checks use ordinary
control flow and general object-lifetime calls.
The program header retains the selected target's identity, pointer width and
execution profile. Every serialized type retains its native C primitive
discriminator separately from its numeric kind; equal-width `long` and
`long long`, and plain `char` versus signed/unsigned char, cannot disappear
from the snapshot. Program verification checks these facts against the selected
target across declaration, aggregate, callable, cleanup and body inventories.
Field-aware borrowed-return and construction contracts serialize each result
field path, selected receiver or parameter, source field path, and permission.
Calls preserve the semantic contract; program verification also checks the
callee's actual return publication or constructor initializers independently.
Matching forged caller/callee summaries are therefore not sufficient proof.
An abstract entry retains caller-owned field identities without treating the
carrier's physical shell as the external referent. Its complete value transfer
is checked against the returned SSA producer. Compact sole-origin carriers
remain representable when nested in an explicitly mapped aggregate; their
field names must not be projected onto the external owner's storage.
Whole noncopyable field-mapped call transfers retire the consumed caller loan
on success, while the returned carrier retains its independently verified
dependencies. Failure cleanup retains its existing explicit MIR edges.
When a forwarding call's result is discarded, its temporary loan ends at the
full-expression boundary. The consumed input's semantic endpoint continues to
acknowledge the input loan; it must not be redirected onto that temporary and
attempt to retire it a second time. Retained results continue to transport
their checked identities and dependencies normally.
An intermediate moved local can retain a carrier without a distinct semantic
loan annotation. Lowering records that retention separately from absence of a
binding, so the input identity continues through such locals while discarded
temporaries retain their own full-expression endpoints.
An immediate temporary carrier receiver retains the same complete dependency
set. Its materialized shell has a distinct call-only loan, while every stored
dependency survives through full-expression destruction of owned fields.
For a by-reference switch payload, the carrier's source may be the exact
place-valued `PayloadExtract` from a named enum. It has no separate drop: the
enum owns the selected field. Temporary carrier proof recognizes that exact
extraction and its enum binding; loan flow still checks replacement and scope
exit against the derived borrow.
Independent verification rejects missing dependencies, changed permissions,
forged shell authority and owner-loan retirement before cleanup. Shared-only
and mixed carriers use one schedule rather than a separate passive exception.
A temporary carrier borrowed only by argument-role `CallArgument` loans may
be consumed once those loans end; loan flow still rejects an earlier move. A
text call result without a retained group can supply a read-only temporary
argument when its exact static GTI target declares a by-value text supplier
contract and every selected staged input independently has known-empty live
and expired carrier facts. The supplier may be a receiver if the contract names
the one field the text comes from, or if the receiver is itself the view; a
contract without a field may mean text of the receiver's own storage. Missing
facts, expression traits and absence of a
result loan do not establish ownerlessness. The ordinary materialization,
consumer result, argument loan and full-expression cleanup checks still apply.
The same argument may take text that a call copies out of the one field its
contract names if the object is a parameter or the receiver, or lies inside of
one. The caller owns that text, so no loan of this body stands for it. The proof
fails if the carrier flow knows an owner in this body, or an expired one.
A temporary borrowed by a receiver stage or a call result keeps the drop-only
rule. A copied carrier argument relays the binding's retained `Stored` group as
the parent of a scalar reference result, and lowering maps a `Parameter` entry
loan's complete dependency to the key-matched place under its referent.
Borrowed-result operators keep their ordinary value receiver stage. When their
result protects the receiver's own storage, lowering and independent verification
select the exact producer-owned temporary and its full-expression drop, retaining
the external stored dependency separately. An exact stored-field return instead
selects that external referent; the two sources are not interchangeable.
A by-value prepared parameter can carry an unbound, cleanup-bound `Stored` loan
from a temporary owner. On a later argument's failure edge, MIR drops the
prepared parameter and ends that loan before the owner's drop. After call
transfer, the caller ends it once the callee has destroyed the parameter; a
result retaining the dependency prevents retirement. For a value-stage
receiver, the call-result verifier independently selects the exact produced
receiver value, materialized place and full-expression drop before accepting a
loan rooted in that temporary.
Source prefix-capacity checks are ordinary control flow. Their selected calls,
ordered inputs and object-lifetime operations remain visible to deterministic
inspection and replay; the retired private construction-preflight identity is
not serialized.
A class's stored-reference inventory includes each non-interface base's paths,
named by the declaring base's field symbols: an inherited field is a `Field`
projection of the derived place, so no separate base path kind exists. When
lowering a reborrow, resolve each field symbol through the concrete bases.
Only a unique path can select a stored referent independently of its siblings.
A base initializer whose selected constructor stores reference arguments stages like
any other base and publishes each stored argument as an escaping `Stored` loan
with no storage field; the constructor summary and field-origin replay follow
the base constructor's own origins for the same flattened paths. A reference
formal transferred into an exclusive stored field or base remains usable while
its initializer is evaluated. After the field's full-expression marker or the
base's successful `InitializeBase`, loan flow rejects another access through
that formal. Access through the constructed object's stored field remains
valid. Publication state follows CFG joins, so a path that has transferred the
formal cannot later regain its original exclusive access. A reference
read out of a stored field through a reference formal transfers that formal's
abstract `Stored` entry (after its shell ends), and one read out of a local
composed carrier publishes only the dependency its field path designates.
When that referent is itself a borrowed carrier (`X& f(Y& y) { return
y.x; }`, or `w.y.x` at any depth), the entry group owns the referent and every
reference it stores, so the group stays live and becomes the `Return` loan's
stored dependency: the formal's `Parameter` shell, whose stored dependency is
that group, publishes the `Return` loan and retires at the next instruction,
exactly as a by-value carrier formal's body-local loan does. Body verification
admits that shell only with the formal as its carrier and source, the same
nonzero group on both loans, and a runtime place read through the formal past
a stored reference. A local reference alias (`X& r = y.x; return r;`,
`Y& m = w.y; X& r = m.x;`) publishes the same `Return` loan; verification
composes the aliases' projections back to the formal and requires the first
indirection past the formal's referent to cross one of the group's designated
paths, so an alias that reaches past a stored reference cannot be passed off as
storage of the formal's referent.
The loan contract separates a physical carrier reference from its inherited
external-owner authority. Ordinarily `storedDependency` names one exact `Stored`
loan; unlike `parent`, it does not denote containment or suspend that loan. Dependency
identity, liveness, permission capping and child-before-dependency retirement
are verified independently. Dependencies may form an acyclic chain when an
adapter borrows another adapter. Protected-source and call-conflict queries
traverse the complete chain, and access authority is capped at each edge;
retaining an outer shell cannot lose protection for an intermediate shell or
the ultimate owner. Reference formals and receivers seed an abstract
`Stored` entry naming their concrete reference-field paths, separate from the
physical reference loan. When a method borrows an owned field of a local
carrier, the carrier's stored group cannot parent the physical result if
every designated path diverges from the selected field. The same test keeps
an unrelated receiver entry from becoming the stored dependency of a
reference into a sibling field of `this`. Both checks require exact named
field projections and compare the primary and all additional paths. An
unknown path, a shared prefix without a divergence, or an intervening
dereference retains the ordinary dependency rules. The selected field
remains protected for the lifetime of the result.

Program verification independently binds function,
lambda and constructor-reference-formal entries to the exact formal (or the
function/lambda receiver) and checks field access against
the concrete class layout. Concrete parameter packs retain a separate entry for
each opaque checked reference, including read-only references: the verified
element index, referent type, access, source, and entry identity must all agree.
A constructor reference initializer may execute a checked reference-returning
helper, then publish its result while retaining the original caller-owned
`Stored` dependency. The helper's body-derived origin, exact call result, and
field publication must agree; matching forged call/field metadata cannot invent
or erase the original owner authority. Each local value copy attached to an entry requires
an independently proven, dominating same-type initialization; merely adding a
binding to the carrier list grants no authority.
A lifecycle-bound stored result may obtain exclusive owner dependency from
its verified callee while accepting a shared address. Its incoming carrier
parent supplies the selected address permission and lifetime; it does not
supply mutable referent permission. A mutable parent therefore qualifies as
well as a read-only one, and the result's own designated field is provenance,
not a second dependency. For this sole-origin publication, body
verification retains the exact staged input, live parent, source containment,
Mutable result exclusion and cleanup endpoint. Program verification reconstructs
the parent from independently checked stored entry paths and binds publication
to the exact callee/constructor contract. Clearing that parent, changing the
input/target/access, or using the readonly ancestor while the exclusive child
is live remains invalid. Ordinary reborrows retain their existing permission
rule. Every finite normal return and constructor publication is checked,
including the structural trusted capability construction base; legal recursive
relays require no termination proof or new certificate subsystem.
Some invalid ancestor uses through stored readonly receivers still reach the
MIR safety firewall instead of a semantic source diagnostic; that diagnostic
frontier remains pending and is not satisfactory user-facing rejection.

Checked references to primitive text views use the same two-dependency model.
Their abstract `Stored` entry has no nominal field path: it represents the
opaque caller-owned text and grants read-only access only. Semantic analysis
creates that entry separately from the physical reference loan; HIR preserves
both identities and MIR lowering seeds both before body execution. Verification
requires the exact text-reference formal, independently checks every local
publication, and rejects missing, substituted or prematurely retired owner
dependencies. An empty field list is not evidence for an arbitrary carrier or
permission to omit the external dependency.
The call-overlap check reads an owned-content entry (the read-only witness for
opaque storage owned through a `this` or reference formal, such as a vector's
elements) through the loan that depends on it. When that loan's source lies
inside the entry's formal, the entry contributes no place of its own for that
call input: the dependent source, already recorded, is the exact owner whose
content it certifies. So `this.backend.inspect(this.entries[i].field)` does not
conflict with the mutable receiver `this.backend`. Reached any other way, the
entry still protects the whole formal.

For a field borrowed through a single accessor result backed solely by this
owned-content witness, the projected place already records the owner and
accessor identity. The overlap check retains that projection without adding
the unprojected container again. Sibling fields of the same result can
therefore be passed together. An overlapping field, the whole container,
or paths through different accessor results still conflict with a write.
Independent stored dependencies retain their own checks.
Reference-returning helpers preserve the physical view address and its stored
owner separately, including when their result is immediately used to construct
a cursor or another source-defined adapter. A retained adapter keeps the exact
accessor-result chain alive; a read-only chain may terminate at the matching
live reference formal with the same verified external dependency. When an
adapter stores a named reference, semantics retains that reference as its parent
even for shared access; its endpoint must outlive the adapter and dependent
copies. MIR preserves this parent separately from the backing owner. Literal-backed
locals may omit an external owner only when verification proves their literal
initialization through write-free copies or read-only local reference aliases.
For an alias, both its supplied address and its loan origin must prove that
same static-lifetime property; clearing borrowed-state flags is not proof.
Checked restoration of an opaque reference has a separate explicit proof:
the concrete restored field paths and access must match a verified restore
operation or body-proven helper summary. Its hidden dependencies remain bounded
by the original checked witness rather than becoming invented `Stored` owners.
A named restored-reference return may retain that exact caller-parameter witness
only when its source and access agree, there are no additional, designated, or
cleanup-bound dependencies, and every local reference carrier has a unique
typed initialization from the original call result. Producer, initialization,
and return publication must occur in that order on every path. The pointer
carrier cannot be reseated, moved, addressed, or forwarded through a CFG edge.
The fresh `Return` loan preserves the witness and immediately retires the
body-local call result; ordinary origin, liveness, escape, and permission checks
remain mandatory. An alias identity proof alone grants no escape authority.
An abstract entry describes declared field access, not a capability-produced
loan or the caller's cleanup ownership. In particular, borrowing a guard does
not acquire its lock-release obligation. Local bindings of stored referents
retain their concrete reference-field dereference; semantic overlap identities
are not substituted for executable projection chains.
Constructing a cleanup-owning child from an incoming carrier's reference field
uses that same abstract entry as its parent authority. A concrete field borrow
need not be spelled as a `Loan` operand: verification requires an active entry,
its exact declared reference-field/dereference path, sufficient access, and an
argument place identical to the child's recorded origin. A different field,
carrier shell, read-only authority for a mutable child, or merely overlapping
place cannot satisfy the proof. This rule applies equally to ordinary methods
and nested scoped jobs; it does not grant the parent any cleanup ownership.
A call result borrowed from a receiver behind a stored reference field records
that exact selected receiver place as its source, as a `this` field receiver
does. The field may belong to a formal, a local carrier, a local reference
alias, or a holder that another call returned by reference
(`holder.box.slot()`, `teller.account.balance.lock()`,
`outer.inner().box.slot()`). The carrier's own loan source
would name the object that holds the reference, or another of its referents,
instead. A formal's alias loan parents such a result only while its access
reaches the receiver through every stored reference on the way; behind a
read-only stored reference, that reference's abstract entry is the parent, as
exclusive publication requires. The alias that selects the receiver through
the stored reference its parent entry describes is that input's path, not a
competing sibling; every other overlapping loan still conflicts. Semantics
records a carrier with one stored reference path as a compact sole-origin loan;
MIR lowering names that path in the loan's designated fields when the
reference's referent type is the loan source's type, so canonicalization
resolves a borrow through the field to its referent rather than the carrier
shell. The path is named only while every carrier is a value of that one
class. When a carrier of another type joins, such as a view of the referent
copied out of the holder, the loan returns to the compact form. A named path
is still a single origin. An input that is the inner object holding the
reference reaches the same referent: lowering selects through the input's own
path, and program verification accepts the input's path as the tail of the
carrier's. A result behind one field of a mapped carrier depends only on that
field's dependency: lowering does not copy the carrier's other owners onto it,
and program verification expects only that dependency. A derived loan is
contained when it lies in any place its parent protects, as a direct reborrow
already is.
For a composed result's additional dependencies, a projection through the exact
reference field of a borrowed carrier retains that carrier's abstract external
entry, not its temporary physical reference. Canonicalization keeps the formal's
leading reference dereference separate from the stored field's dereference.
Whole-carrier access and owned-field projections still retain the physical
loan, and a direct reborrow without the explicit stored-dependency edge keeps
its immediate parent. Verification rejects ending the external entry before
its forwarded fields, even when the physical reference has already ended.
An additional input can also borrow an independently owned local, without an
incoming loan. A non-escaping stored result may combine that direct binding or
owned-field source with a primary getter-result parent; the local is not required
to lie inside the getter's protected storage. This containment distinction
requires an unambiguous binding-rooted source without dereference or inherited
loan authority. Exact call/constructor field mappings still establish the input
identity and permission; ordinary ownership, conflicting-access and scoped-task
checks protect it until the carrier ends. Borrowed or pointer-derived inputs do
not acquire owned-local authority through this rule.
Cleanup-bound nominal carriers are classified from concrete borrowed-state and
active-cleanup facts, independently of the trusted mutex capability. Exact
by-value entries own a binding drop; owning call/constructor publications own
their result drop and subsequent typed transfers. Verification rejects missing
lifecycle markers as well as invented ones. Ending such a loan requires the
exact carrier drop, failed producer, consuming call, constructor-field
publication or owned return transfer. Field publication must reparent the same
SSA value into its exact construction-rollback obligation. Ordinary receiver
and reference entries do not acquire this ownership.
In particular, publishing a reference field to a cleanup-bound object retains
its checked owner dependencies but does not transfer the object's destructor or
create a construction-rollback obligation for the referent. Marking such a
reference publication as lifecycle-bound is rejected independently.
An explicit nested constructor may instead supply that completed SSA value.
Its result loan retains every child field dependency through the successful
value-to-field reparent, then publishes the field's escaping dependency and
retires the consumed child loan. Constructor verification derives each outer
field-to-formal origin recursively from the selected child `Construct` and its
actual prepared operands; matching caller/callee field maps alone are not
proof. Reordered and multi-owner inputs preserve their individual paths and
permissions. The native backend erases this proven publication without
changing the existing field construction or rollback schedule.
A fresh payload enum stored in a source-class field follows the same rule:
its exact `PayloadConstruct`, field `Initialize`, escaping `Stored` publication,
and immediate producer-loan retirement preserve the entire conditional
dependency group. The native enum value already carries the selected reference
payload. Publication emits no separate pointer and never reads an inactive
alternative to reconstruct provenance.
A passive enum moved from a whole named binding into another payload may
retain that binding's local `Stored` authority. Complete-set reconstruction
recognizes the exact value-stage/`Move` chain and recovers one retained group
only when all its owners, parents, permissions, field paths and conditions
match the independently reconstructed input contents. The existing binding
index bounds this lookup. Field and variant prefixes are then applied by the
ordinary typed payload mapping. Missing or ambiguous witnesses grant no new
authority, and ordinary loan activity and retirement checks remain required.
Owned transfer stages and fresh class results keep their existing proofs.
Source stored-reference selection still requires its separate complete
external-dependency and active-carrier proof.
When another alternative owns cleanup, constructor staging may use the enum's
private inactive native state: it has no active payload and therefore no borrow
or cleanup to observe. Containing classes qualify only through recursive exact
field empty-state checks; direct reference fields do not qualify. This is a
construction-only representation facility, not a source default constructor,
assignment permission, or substitute for field publication and rollback proofs.
The child formal itself may receive a fresh ordinary constructor result.
Origin replay peels its exact prepared input and follows the selected field
through that result's executable constructor before reaching an enclosing
formal; a primary loan source is not a substitute for this field-wise proof.
The replay is bounded by the body value and concrete constructor inventories.
For a fresh owning argument, body verification also requires its active stored
loan's exact source, access and parent ancestry, plus the checked moving
parameter slot and that slot's transfer into the consuming constructor.
If this constructor fails, its callee has already drained the consumed
parameter. Lowering retires the caller-local child capability before draining
its external parent, without adding another object drop. Copied or borrowed
arguments keep their existing retirement schedule. These are compile-time
loan/publication facts, not runtime lifetime metadata or new allocations.
An owned return may publish a distinct dependency before intervening fallible
local cleanup. Its result must belong to the original carrier's exact typed
drop-transfer chain. If that cleanup fails, the exported dependency remains
live through destruction of the unpublished pending result; it cannot end
merely because the return was abandoned. Independent verification checks the
exact pending-result drop and rejects an early endpoint.
Concrete HIR class instances also specialize generated copy/move member
availability from semantic traits. MIR rejects a generated member whose
concrete trait forbids it, including generic owners of reference-bearing fields;
the backend does not decide whether a GTI assignment is legal.
Semantic last-use analysis includes cleanup uses and retains ancestor loans.
MIR normal and failure drains interleave carrier destruction with
child-before-parent dependency retirement; a failed producer retires its
provisional result dependency without inventing a successfully constructed
object. Cleanup boundary verification accepts those dependency-end markers
without changing the exact reverse-order drop sequence. Loan and lifecycle
dataflow independently reject premature retirement or forged transfers.
An owning field provably disjoint from all stored-reference paths is not an
access through that external dependency; an ordinary physical receiver loan
still protects its shell. An adapter may consequently own its buffer while
borrowing another carrier. Publishing a carrier-reference constructor field
retains both its physical shell and exact abstract dependency through successful
construction. Failed construction rolls back initialized fields before ending
published loans child-before-dependency. Missing or forged dependencies are
rejected by program verification.
This applies to read-only as well as exclusive carrier-reference fields.
A reference obtained through an owning accessor also retains its exact
transient call-result ancestry until the adapter's endpoint; a coarse owner
identity is not a substitute for the selected constructor input's loan chain.
A by-value carrier that a call builds from a reference argument naming exactly
what an accessor returned (the call's own result place, as in
`b.get().begin()`, or a reference binding initialized from it) has a `Stored`
loan whose source is the place rooted at that accessor's `CallResult` loan and
whose parent is that loan. It holds exactly the accessor loan's stored
dependency, which is none for ownerless text. A temporary accessor result's
carrier is rooted at the returned referent, and a binding that retains the
accessor's loan does not move the carrier's source back to the owner. The program verifier admits ownerless text at that exact referent only
under its result loan.

For an indexed inline array receiver, verification follows the typed field and
index projections from the binding. A shared field returned through another
accessor stays relative to that accessor's referent. The verifier checks the
unique producing call and the child's exact path and parent. For a temporary
carrier constructed from a shared reference field of a parameter, lowering
retains both the parameter loan and its stored dependency. Verification
reconstructs the field path from the formal type and the staged argument.
Replacing the owner while the child is live still conflicts with the borrow.

The entry inventory includes every unconditional stored reference, with each
field's own permission. Reading a mutable stored reference through a shared
parameter yields read-only access and retains its lender. Return-flow
reconstruction consumes the exact staged field address, independently of the
parameter loan's whole retained group.

For a result field written in a named region, a reference parameter's physical
storage supplies it only when the written outer region supplies that region.
The stored fields are checked separately against their own regions. Elided
result regions and unresolved parameter syntax retain conservative suppliers.
A whole-input mapping through a local reference alias uses its verified
physical address; the alias's external stored dependencies remain separate.

Scalar reference arguments retain their executed referent loans when getters
supply aggregate fields. The physical-shell mapping for a reference to a
borrow-carrying object does not replace that scalar referent with its staged
reference place. Nearby owner-expiry checks still reject the returned borrow.

Copying an exact, independently rooted shared field does not acquire a mutable
sibling's parent authority. Conditional mappings, aggregate ancestry and a
selected dependency with its own parent retain the existing conservative chain;
this rule cannot erase an exclusive ancestor.

A result naming a receiver lifetime maps every nested stored-reference path
through the declaring classes and their lifetime substitutions. An unknown
path retains its conservative supplier. A receiver contract that excludes
other stored paths requires independently reconstructed return flow, even
when its class-bound lifetime is not an explicit argument contract. Missing
flow cannot authorize the narrower summary, including when every receiver
supplier is omitted from a receiver/argument union.

Precise return reconstruction materializes the full typed external-reference
inventory of receivers and by-value formals, including single-reference
carriers. A staged entry loan's executed address selects from the carrier's
current complete contents; an entry description never restores facts after a
write or an unknown mutable call. Equivalent place IDs must retain the same
typed formal path, permission, storage identity and availability.

Return-loan observations are recorded when their borrow executes, before
cleanup can discard the carrier read at that point. Control-flow joins retain
all observed owners and become unknown if any incoming proof is unknown.
A retained carrier may protect several observed owners, but coverage comes
from its current independently reconstructed contents. Owned class-field
projections of a call result retain its complete observed owners; a new
reference crossing, unknown result, missing owner or permission upgrade does
not receive this proof.

When an owner-aware accessor lends a carrier, a subsequent getter may
return that carrier's external referent rather than storage inside the
container element. The compact stored-reference path requires the first
invocation's independently reconstructed, known singleton live contents,
its exact retained group, and a complete typed singleton reference inventory.
Direct chains and named reference aliases then use the same source and lender
checks. Unknown contents or an unrelated retained group cannot select this
path; ordinary physical projection checks remain in force.

A view of a materialized owning temporary borrows the temporary's allocation.
For example, a span of a temporary vector of string views expires when the
vector is destroyed, even if the strings remain live. Lowering preserves the
receiver's exact materialization as the source so the lifetime check can
distinguish immediate use from retaining the span.

Conversely, a completed call with no reference or borrowed-state result can
retire an unretained transient accessor loan even when its receiver is an
owning member projected from that accessor. Lowering uses the already
materialized place's exact loan root, not a guessed owner identity. Escaping
loans, attached carriers and live children still prevent early retirement;
borrow-returning calls retain their normal full-expression or carrier endpoint.
An ownerless text element reached through a reference argument retains the
same physical owner as a receiver-based accessor. The verifier unwraps the
owner's reference type and proves its record has no stored-reference paths;
it does not infer ownerlessness from missing loan metadata. A lowered range
iterator retaining an exact local owner uses that owner's layout for this
proof. The physical source, parent and call contract remain independently
verified, including raw borrows' explicit unsafe owner witness.
A call returning a text-view reference (`std::string_view&<o>`) is a Place
result, never the by-value text field relay that `textFieldResult` describes;
lowering keys that rule on the call's value category. When the result is
mapped through a stored reference field of a local carrier, it borrows the
view object in that field's external referent: its `CallResult` loan is a
child of the carrier's non-entry `Stored` group, holding that group's stored
dependency, so writes through it use the group's authority and writes to the
owner conflict with it. An abstract entry group remains the separate stored
dependency instead. A shell loan whose source is a record's text field or a
text array element, as in `return this.box.text;` through a stored
`Box&<o>`, keeps its stored dependency as any borrow does (L-OWN-02 phase 4;
the text field no longer counts as ownerless storage): storage reached
through the receiver holds what the caller that supplied the receiver holds,
an external dependency reached through the receiver is the caller's own
entry, and a local's text storage holds what the carrier flow tracks, whose
unprovable reads are rejected.
A free function returning `T&<o>` through a reference formal to a borrow
carrier (`int&<o> pick<lifetime o>(View<o>& view) { return view.get(); }`)
relays a call result whose parent is that formal's abstract `Stored` entry:
the external region the signature names, not the formal's own shell. Return
lowering accepts that entry as the chain's tail, as it accepts the receiver's
entry for a method. A by-value carrier formal still relays only its exact
stored referent (`GTI-S2085`), whether the result is written as a projection
or obtained from an accessor.
A reference return preserves both its physical source and stored dependency.
A copied by-value return instead publishes a fresh external-owner loan from
the exact copied SSA value. Its original entry remains live until physical
references retire child-first, and must end on both value-return and failure
exits. These rules are verified before backend admission. Optimizer
protected-source queries include dependency edges. Constant evaluation
remains conservative.

### SIMD and structural relocation

SIMD intrinsic identities and structural relocation traits share one program
contract.
The contract includes six identity-bound SIMD arithmetic/comparison intrinsic
kinds. Their operands retain three exact immediate array borrows (read, read,
write), with concrete matching float/double lane shape and a bool output only
for comparisons. The verifier rejects stale extent/access/result facts and
normal place/loan verification prevents overlapping read/write operands.
Program v82/body v69 serialize structural relocation eligibility in type
traits and preserve pointer-only native class identity. Class-table
verification compares the semantic fact against exact generated movement,
concrete bases, fields, borrowed state, and cleanup; interface bases contribute
dispatch requirements, not stored value state. Passive primitive kinds are
explicitly admitted; an unknown or newly added type kind is unavailable until
classified, including when nested inside a fixed array. General typed
relocation selects its implementation only from this verified proof. The
former private prefix-relocation family is retired: source owners now prove
their capacity/live-prefix preconditions before general unsafe relocation.
The separate bulk-range operation additionally requires independently verified
bitwise-relocatable elements; a source concept chooses bulk or structural
per-element relocation. Both preserve source/destination lifetime behavior.
There is no backend-only relocation operation, and native representation traits
never grant language eligibility.

### Borrow-carrier moves

`mirTypeMoveRelocationKind` derives the relocation that a generated value move
performs. It equals `mirTypeRelocationKind` except for borrow carriers. A
carrier whose borrowed state is references and views into storage outside the
object relocates structurally, as the addresses it holds, and its loans follow
it as they follow any value move. No carrier holds a live borrow of its own
storage, for two reasons. MIR forbids moving a borrowed place, and semantics
never lets a carrier borrow storage of the object it is built into. The body
verifier rejects a moved carrier that carries a non-entry `Stored` loan of its
own binding. An opaque entry loan is exempt: it stands at a by-value
parameter carrier for its caller's external referents. Program verification
re-derives every class's move relocation. A class that is not a carrier must
match its relocation trait. A carrier may relocate only when it is a movable
ordinary record with a generated move. Source-visible relocation is unchanged:
`traits.relocation`, `std::relocatable` and relocating swaps and exchanges
still treat carriers as unavailable. The alternative, letting carriers satisfy
`std::relocatable`, would be a language change and was deliberately not taken.

Restoring exchange and swap are separate sealed call intrinsics, bound to
private prelude declarations. Semantics requires exact matching relocatable
types and initialized writable places. HIR/MIR retain the ordinary exclusive
loans, prepared replacement, owned result and lifecycle tokens. Program
verification independently proves failure-free relocation and the exact
reference/value/result shape; an owning replacement must transfer its prepared
drop obligation. The result activates the old value's distinct obligation.
Neither instruction drops a resource, invokes user code or has an internal
failure edge. Replacement construction and later cleanup retain their ordinary
failure paths outside the indivisible transfer. Optimization treats the
operations as explicit mutable-memory/ownership barriers. The C++ consumer
uses verified result slots and generated relocation; it does not grant
reference consumption or use native move assignment as semantic authority.

Ownership and scalar-initialization dataflow follow only the executable edge
of a typed literal boolean branch, including its exact same-typed identity
chain. Structural CFG edges remain intact for dominance, loan endpoints and
cleanup validation. This prevents an impossible natural exit of `while (true)`
from changing a post-break moved-state assignment into a live replacement.
Unknown conditions still join both edges; this proof does not evaluate calls,
loads, arithmetic or constant contexts, and does not relax loop-backedge or
use-after-move checking. Ownership dataflow first solves the complete executable
CFG, then validates each instruction against stable block-entry states. This
retains exact `Available|Moved` reinitialization facts at a conditional break
without rejecting an intermediate worklist state before its other predecessor
arrives; transfer states remain derived from MIR operations, not asserted event
results.

Lifecycle cleanup publication still uses the complete structural CFG: guarded
temporary drops and their exact conditionality must remain valid even when a
literal makes one a runtime no-op. Only an ambiguous consuming source's
`Available` precondition can additionally use feasible lifecycle availability.
This lazily reuses the same literal-successor proof, lifecycle event transfers,
invoke-success initialization and join lattice. Unknown branches remain joined;
unclassified/dead blocks retain structural validation. Destination initialization,
drop conditionality, loan retirement, full-expression/lexical boundaries and
terminal obligations are never relaxed by that refinement. Ordinary bodies
need no second dataflow or allocated callback; a queried block's event prefix is
advanced incrementally rather than rescanned for every consuming source.

Checked indexed swap is a sealed intrinsic over one mutable fixed-array
reference and two staged `uint64_t` indices. Source prefix storage instead
uses general object-lifetime operations; it is not another intrinsic operand
kind.
Its one local `IndexOutOfBounds/PrivateStorage` outcome preflights both indices
before mutation; valid equal indices are a no-op. MIR verifies exact storage,
access, relocation, result and failure facts. Effects explicitly include
mutable/unknown memory, ownership transfer and trapping. It never calls an
element destructor, user comparator or custom movement operation internally.
Comparators and their failure edges remain ordinary source-defined calls in
the algorithm's MIR.

Owning fixed-array aggregates used as exact by-value constructor arguments
retain their value-rooted lifetime slots until the consuming call. Production
lowering checks the aggregate's element transfers and result initialization,
unique use, exact parameter type, and consuming `TransferOut` before taking
the slot. This also applies to unrelated source-defined constructors. It does
not default-construct or copy an array to transport it, and a missing ownership
publication proof rejects the backend representation instead of falling back
to passive scalar emission.

Restoring call results use those same explicit object lifetimes. Owning
payload-enum results activate the existing result-slot identity;
fixed-array results construct the caller's uninitialized output storage and
publish only after success. A cleanup-free move-only element still has a
lexical lifetime and cannot be transported through invented default
construction or assignment. Its exact binding initialization replaces a
temporary cleanup-token reparent, since no active temporary cleanup exists.
Pending array returns retain their verified return-result cleanup recipe if
another local's destructor fails before return completion. Independent
mutation tests reject removed result publication records.

Raw-array call results also reuse the existing placement-result forwarding
and value-rooted call-result proofs when returned directly, explicitly
discarded, or consumed by another call. The success edge activates the exact
result obligation, and a consuming call transfers it only after later
arguments finish. A failure in those arguments cleans up the already-created
array result. Cleanup-free record arrays instead reuse the representation-only
SSA lifetime slot: no semantic cleanup obligation is invented, and no default
construction or copying is introduced. The recursive MIR cleanup facts, not
native type traits, distinguish these two cases.

Cleanup-free fixed-array fields, including arrays of passive records, retain
the same explicit constructor field-write stage as cleanup-free class fields.
Their lexical type alone does not imply active cleanup. Program verification
requires that exact stage and field identity; staged constant evaluation can
therefore execute the ordinary MIR move and initialization without falling
back to a separate AST interpretation of movement. Active-cleanup arrays still
use their rollback-armed owning stages.

Not every field initializer has an explicit stage. Borrowed-state scalar
fields such as `std::string_view`, and other initializers outside the staged
families, are published by the constructor record alone: the record's
initializer names its single HIR argument, the body defines that argument's
MIR value, and the backend writes the field from it with no `Initialize`
instruction. `mirRecordPublishedConstructorInitializer` identifies these
record-published values, and an explicit `Initialize` carrying the same
initializer index suppresses the record so one source initializer never
publishes twice. Such a value is live for the record even though the body
records no use of it; the verified dead-instruction rewrite refuses to remove
it, and the C++ emitter publishes from the same query.

The initializer index on an instruction names only that initializer's
publication, its `Initialize` or `InitializeBase`. A temporary that ends with
the initializer's full expression, such as a method receiver materialized for
`Meters lap = Feet(30).to_meters();` as a field declaration default, is
dropped by an ordinary `Drop` with no index before the initializer's
full-expression boundary. Verification rejects the index on any other
instruction, because program verification counts the instructions carrying it
as that initializer's publications.

Program v80/body v68 also serialize the resolved caller literal on each private
source-location intrinsic. MIR verification requires the exact zero-argument,
effect-free call shape, matching scalar/text result, and attached literal;
optimizers and backends therefore cannot substitute their own native build
location. This combines source-location metadata with the constructor const
eligibility and completed-body staging metadata described above.
Program v79 retains semantic constexpr eligibility on constructor instances;
lowered snapshot verification rejects disagreement with the HIR declaration.
Program v77/body v67 preserve complete shared-carrier dependency sets and
the strong-owner intrinsic/cleanup contracts, including exact recursive
array cleanup recipes.
Program v76/body v66 replace a stored carrier's single designated field symbol
with its ordered `designated-fields` path. The complete concrete nominal path
retains one external dependency through nested carrier construction and return.
The combined format also adds exact `payload-variant`/`payload-field` selectors to
aggregate cleanup recipes. Enum roots retain finite active-alternative recipes,
including concrete-class recursive back-edges. Program verification independently
derives and compares the complete recipe. Borrowed `PayloadExtract` values are
places, not owning copies: the verifier checks the exact selected switch edge,
payload type/access, and source loan; backends spell an address into that original
variant. Switch lowering copies value bindings first, then selects all borrowed
payload addresses before publishing any sibling loan. Address selection uses
the original subject authority; an exclusive sibling may suspend it once its
loan is published. Each subsequent `Borrow` still proves its exact parent and
selected field. Distinct fields of the same checked alternative are disjoint;
each payload loan conflicts with replacement or movement of the whole enum.
Projected payload reborrows name their immediate live parent loan as the
`Borrow` operand, rather than a read of the parent's value. Identity-only
canonical containment follows place-valued reference forwarding while still
checking the selected variant/field. A shared local child may reborrow a shared
parent without gaining mutable access; parent activity, CFG containment,
non-escape and child-before-parent endpoints remain mandatory and independently
verified. A payload borrowed through a reference parameter is such a child of
the parameter's entry loan. Returning it publishes a fresh parentless Return
loan from the child and retires the child at that boundary, as a returned
payload selection does. The child is never reclassified in place, because its
own `Borrow` still reads the entry loan.

Native emission tail-forwards a cleanup recipe only when its verified schedule
contains one possible action: a class with no source destructor and exactly one
aggregate child, or an enum whose every alternative has at most one cleanup
child. It passes the original failure record and unwinding mode and returns the
child's result; an empty alternative returns success. A cleanup sequence does
not establish a failure context before its first action. After the sole action
fails, the otherwise-created context would be activated and immediately
destroyed, with no later action able to observe it or raise a second failure.
Child sequencing, source-destructor and multi-child recipes remain unchanged.

Canonical storage identity preserves the concrete executable place and its
field projections through address-preserving place-valued SSA operations.
This is distinct from a lifetime dependency origin, which may deliberately
refer to an enclosing owner. A call's receiver is not automatically its result
storage. Traversal is bounded by the place/value/loan graph it follows;
cyclic forged forwarding remains ambiguous and is rejected. Exact enum
relocation traversal similarly distinguishes concrete instances rather than
treating every occurrence of a generic primary as the same recursive type.

Canonical checked-place forwarding does not cross `RawDereference` or
`RawIndex`. Such projections designate pointee storage, not the storage holding
the pointer; a read-only carrier shell therefore does not make the raw pointee
read-only. Ordinary pointer type/access and lexical unsafe obligations remain
separate from checked loan ancestry.

Program verification independently resolves Value-rooted raw class field
projections through the exact MIR class catalog and checks their final type.
It reuses the ordinary field/base/array/reference projection query; a missing
root, invalid selected field, or contradictory final type rejects the owning
body/place before lowered sealing. Native admission retains its independent
supported-layout and final-type checks. This program-level check does not yet
extend through Lambda capture-field selectors, whose exact environment identity
requires a separate proof; it does not declare those paths universally valid.
Class projection prefixes are still checked before that boundary, and each
independently materialized prefix place retains its own final-type check. This
is the current verification coverage, not a permanent source-language exception.

Program v74/body v64 serialize signature receiver capability in semantic type
metadata. Read-only, mutable, and consuming signatures cannot share a serialized
identity. The lowered declaration seal includes the same field in
`lowered-program-v9`, rejecting a changed class-pattern qualifier.
This revision also includes `retained-receiver` call inputs and the
distinct `ConsumeReceiver` ownership event: consumed availability does not
imply a physical field move or lifecycle transfer. Function rows also serialize
`owned-pointee` accessor summaries with exact field identity and private borrow
operation, independently checked against their source MIR bodies. Declared
class-field rows retain their read/mutable access independently of executable
places so the proof can reject a mutable borrow of immutable storage.
Program v73/body v63 add `polymorphicCleanup` to unique-owner cleanup recipes.
The root retains the static pointee class identity but selects cleanup of the
complete allocated object dynamically; it must not substitute that base's
static destructor or field recipe. Aggregate recipes can contain these leaves.
Lowering and effects conservatively retain a defined-failure boundary for this
dispatch, including element cleanup and replacement. Program verification
reconstructs the canonical recipe and rejects erased dispatch flags or forged
pointee identities. Static subobject cleanup remains statically selected.
Fixed-arity lambda invocations lower their HIR call plan to an ordered MIR
`CallInput` receiver followed by argument stages, so a base-reference
parameter receives a prepared borrow of the exact base type rather than a
direct borrow of a derived place. Lambda invocations with an expanded argument
pack retain an explicit HIR receiver and lower to the same receiver stage
followed by concrete argument stages. The call keeps its exact lambda
identity, capability and flattened signature; ordinary program verification
rejects a missing receiver or forged parameter type. No native pack matching
selects the GTI call. A parameter-derived reference result retains the selected
formal and declared result access. Returning an entry reference or a local
child reborrow publishes the result's access, which may preserve mutable
authority or weaken it to read-only. The ordinary ancestry proof still reaches
the exact parameter; verification rejects changed argument indices, detached
parent loans, missing return loans and access stronger than the retained loan.
It also checks that the return summary access matches the declared reference
type. No new MIR instruction or runtime lifetime state is introduced.
A cleanup-free moved environment has no full-expression
obligation, so its receiver is a `Value` stage of the exact Move rather than a
`MoveValue`; the once-callable receiver proof follows that stage to the Move
and still requires its exact ownership event.
Scoped HIR result regions lower entirely to existing MIR operations: an exact
typed temporary, per-return initialization and lifecycle transfer/reparent,
local cleanup, and an ordinary join transport. Their returns cannot produce
the surrounding body's Return terminator. The result is active in failure
cleanup before local destruction begins, and keeps the enclosing expression's
lifetime after successful local cleanup. Class and closure results retain a
Value lifetime obligation even when cleanup is trivial: every return activates
the same typed slot, and independent lifetime flow proves availability before
movement or argument preparation. No backend reconstructs multi-return
initialization from control-flow patterns. Region joins reconcile outer loan
bindings, transferred endpoints and temporary states, rather than inheriting
the state of the last visited return. Borrowed region outputs remain rejected
until their provenance/loan-transfer join contract is implemented. No backend
interprets macro syntax or invents local-return cleanup.

Initializer expressions use these same lexical lifetimes. Each merged
program-initialization step separately records its persistent storage and the
exact binding/symbol/place identities of its lexical locals, plus their nested
full-expression identities. The HIR initializer-reachability query supplies
that inventory; MIR verifies disjoint storage/local identities, local use and
markers confined to their owning step, and unchanged dense storage ordering.
Full-expression canonicalization repairs the step metadata together with drop
obligations and markers, including cleanup-sharing fallback. These locals are
not persistent program storage or constructed field rollback obligations.

Program v72/body v62 add the generated `ReturnResult` drop obligation. A
completed owning return operand is reparented out of its full-expression into
this pending lifetime when callee cleanup can fail. It retains the exact
operand place, HIR value identity, and cleanup recipe, with no independent HIR
obligation or full-expression ID. Only the final instruction before the
matching Return may transfer it to the caller; failure continuations clean it
before older temporaries and locals. Verification rejects early transfer across
an Invoke, missing reparent/publication, wrong failure-cleanup phase, and a
fabricated full-expression lifetime. Failure-free continuations need no extra
obligation. Exact owned-callable return/field transport proofs recognize this
same pending return lifetime. A failure-only drop of that exact result is not a
second successful use; reparenting alone is insufficient without its final
matching publication. Body lifecycle verification still owns activation and
failure paths, including rejection of missing publication and incorrect cleanup
phase. An owning conditional or propagated success can retain its pending return
in the existing Temporary-rooted join rather than inventing a second value slot.
Verification requires one exact same-typed, source-identified Move transport
from that temporary, and binds final publication to that SSA result. Prefix
`?` error returns use the same pending-return protocol as explicit returns.
Failure cleanup drains temporary, lexical and pending-return obligations in
reverse construction order. A binding can be initialized before destruction
of its initializer's older temporaries. If a temporary destructor fails, the
newer binding is destroyed before the remaining older temporaries. With
lifecycle-bound loans, lowering merges overlapping lexical drops into the
temporary cleanup sequence. At each such drop the inner and declaring
scopes release ordinary aliases child-first, keeping dependencies of live
temporaries. Each observing binding retains its loans through
its own destructor and is then excluded from the remaining scope cleanup.
Uncarried lifecycle loans still end after the last temporary.
Program v71/body v61 retain zero-based capture projections in aggregate
cleanup recipes. A closure recipe contains each active capture exactly once
in reverse capture order; its source-destructor targets contribute to normal
and secondary-failure edges just like class fields. Program verification
reconstructs the recipe from the concrete capture inventory and rejects missing,
reordered, or forged projections and erased cleanup effects.
An `owned-value` callable parameter contract describes exact owned entry rather
than an exact-return/field transport shape. Its verifier checks the concrete
type, parameter binding/place, availability, and lexical entry-drop obligation.
The ordinary body lifecycle and loan verifiers govern the remaining control
flow; invocation inputs must still prove ownership transfer. Confined callable
contracts retain their separate invocation/forwarding restrictions.
Concrete pack contracts index the flattened signature while bindings retain one
source pack root. Verification resolves each contract to its exact element and
replays closure traits from the concrete captures. Lexical elements require
entry-active projected drops. A forwarded closure has a distinct prepared
parameter obligation: copies initialize it without consuming the pack, while
moves transfer its entry obligation. Invocation transfers that prepared lifetime
exactly once, including failure-capable calls.
Program v69/body v60 add exact C-thread condition initialization, destruction,
signal, broadcast, wait, and timed-wait declarations. The wait calls retain
`ConditionWait` (atomic enrollment/release followed by reacquisition), and
signal/broadcast retain `ConditionNotify`. Notification is not an independent
shared-data publication edge. Both are non-removable/non-reorderable runtime
barriers; their verifier rejects erased, replaced, or atomic-order-bearing
records and forged native signatures. Ordinary native-call emission consumes
the contracts without a new backend body path.

Program v68 extends the exact private C-thread declaration vocabulary with
manual mutex initialization, destruction, lock, try-lock, timed-lock, and
unlock. The three acquisition calls retain `MutexLock`, and release retains
`MutexUnlock`; their language edges are conditional on successful acquisition
or final recursive release. The verifier binds records to exact native
signatures and rejects erased/reversed operations and forged native targets.
The ordinary native-call body representation is unchanged.

Program v67/body v59 make checked fixed-array replacement preparation own its
exact local bounds origin as well as its complete old-value cleanup. It checks
the destination before beginning cleanup, consumes no RHS ownership on either
failure path, and routes through `Invoke` even when the destructor cannot fail.
The paired `Assign` has no local detector or propagation: only successful
validation and cleanup reach its non-failing commit. Each dimension of a
chained array place is checked before accessing the next dimension. The
verifier rejects missing or displaced bounds origins, early ownership
publication, unpaired replacement, and altered success routing.

A source destructor whose receiver can hold borrows observes the dependencies of
the old value at both scope exit and replacement. This includes nested
subobject cleanup and polymorphic dispatch. The ordinary borrow checks apply
before the old contents are discarded. Passive disposal of a view alone
does not read its referent. For indirect polymorphic values, a borrow-free
classification requires complete knowledge of the selectable types. Cleanup
effects include the union of their destructor targets. An async waker is a
trivial scheduler handle. Frame dependencies stay with the task or group.
The compiler-owned polymorphic slot has a narrower construction contract:
MIR verifies each concrete payload's fields and bases hold no borrow, so
invocation-only reference parameters do not count as stored state. An opaque
native handle pointer is address-only; it contributes no checked borrow to a
containing value. A separate view or reference field still contributes one.

For a read after a local loan ends, or an initialization or assignment to
represented storage, an abstract view may have no implementations in the
program. A complete base graph proves the selection empty. The view's own
fields, bases and type arguments still require proof. Known expired reads
still reject. In particular, cloning an empty shared handle from a vector
requires no dummy implementation, and swapping two such vectors does not
store a borrow of the object that owns them.

The loan receipt records when a read or store depends on that class inventory.
A package or incremental client can introduce an implementation that holds
borrowed state even if all existing implementations are borrow-free.
Such reads, stores and their transitive callers stay available for
source verification. The reverse direction matters too. Bodies that mention
an implementation with checked dependencies or its abstract view cannot
hide that implementation from the client. The dependency follows callback
and function pointer formation as well as calls, without counting the
deferred target's storage effects as an immediate invocation. The closure is
decided by strongly connected component, callees first. A body's own carrier
flow is solved only when nothing it reaches already requires the inventory. An
edit asks only about its edited bodies and what they reach. Every other summary
row then says it requires the inventory.

For an owned initialization, a proof that the exact completed source type
cannot hold a borrow makes the stored dependency set empty, including in
symbolic call summaries. Copying such an element from a span into a vector
therefore does not turn the span's access into a receiver store. Borrow-carrying
elements still retain their source dependencies.

Program v66/body v58 split represented plain owning assignment into
`CleanupBeforeAssign` and its paired `Assign`. The preparation carries the
independently derived destination cleanup recipe, but consumes no RHS ownership
and ends no representation lifetime. Fallible cleanup uses `Invoke`; only its
unique success successor may commit the replacement. The destination remains
live but disarmed/empty if cleanup fails, so subsequent scope cleanup is safe.
The staged RHS stays active until `Assign` publishes it. Pair identities,
adjacency/success routing, complete destructor effects, and generated non-failing
assignment after cleanup are verifier-owned. The v67 extension adds the
built-in checked array-element destination to that protocol; unrepresented
cleanup and destination families still fail closed.

MIR instructions store their optional cleanup recipes, object-layout query
types, and native callee signatures out of line. Each instruction allocates
only the payloads it carries. Copied
instructions own independent values, including nested types and cleanup
recipes. Verifier comparisons include their full contents.

Program v65/body v57 make recursive ownership recipes finite. On re-entering
an enclosing class instance, lowering records an exact `recursiveCleanup`
back-edge instead of expanding that class again. The back-edge has the same
class/type identity and no body or children; it is never a root recipe. The
independent MIR derivation exact-compares the complete tree, including these
edges. Every reachable source destructor still occurs in the expanded root,
so effect composition remains complete without following a cyclic graph.
The backend calls the already selected class cleanup helper through the
owning pointer or collection representation; it does not rediscover the
schedule from native fields. Empty owners stop traversal. This is a cyclic
*type* graph, not permission to construct cyclic exclusive ownership at runtime.

Program v64/body v56 compose a class's guarded source destructor with its
ordered active-subobject recipe. The body runs first, then reverse fields and
the admitted base recipe. Its failure summary is separate from the complete
recipe: a failure-free body can still have fallible fields. Lowering and the
independent MIR derivation retain both the exact destructor and every child;
the verifier rejects missing/retargeted bodies, missing guards, and incomplete
or reordered children. The backend uses the shared cleanup sequence, preserving
the first failure while draining children and stopping immediately on a second.
Direct values, unique-owned values, nested source-destructor fields, and
storage/vector scope destruction and removal use this same recipe.

For acyclic non-polymorphic classes with generated move assignment and recursively
empty-representable fields, the private native empty-state constructor explicitly
disarms the source destructor. This is not a source-language default constructor.
MIR publishes each completed field and rolls it back before constructor
parameters. Body-ordered parameter publication may be suppressed only when the
same complete native initializer binding also suppresses its move. Plain
constructor emission must prove the ordinary callee actually exists; a
status-only nested constructor cannot be called through an invented overload.
No-failure analysis is not itself proof that a plain constructor body exists:
the representation snapshot retains a contained status wrapper when the exact
field-publication schedule requires in-place construction.

Cleanup-free class construction still carries its selected constructor's
failure edge. Absence of a result-drop obligation does not suppress Invoke,
including in a constructor field initializer. The exact success continuation
publishes the field; failure propagates the original record and drains earlier
completed fields. The C++ field-placement proof also admits a failure-free
owning constructor followed immediately by publication of its initialized
value obligation, retaining the same field rollback for later failures. Neither
case invents a cleanup obligation for a cleanup-free result.

Source-defined prefix owners invoke general `ObjectConstruct` for final-address
construction, retaining selected reference/value parameter roles after concrete
pack expansion. Capacity and logical-prefix checks are ordinary GTI control flow;
there is no private construction-preflight instruction or extra-use exception.
Every prepared `CallInput` is consumed exactly once by its ordered invocation,
or abandoned through its represented terminal failure cleanup. Owning arguments
remain active until the construction handoff. The source owner publishes its
initialized length only after construction succeeds.

An operation-free `CallInput(Value)` forwarding one already computed SSA value
does not inherit the source expression's unsafe-operation classification.
The executed `Load`, pointer `Compute` or selected unsafe `Call` keeps that
classification and its actual memory effects. This suppression requires exact
typed SSA forwarding, no place access, destination, receiver, loan, target,
intrinsic, lifecycle, synchronization or prepared-owner/drop metadata. Explicit
stage metadata and owning, borrowed and retained-receiver stages are unchanged.
Source spans and ownership events remain attached; preparation does not execute
the earlier expression a second time or relax its lexical unsafe obligations.

Copying or borrowing a place returned by an already-evaluated call likewise
does not repeat that call's local failure effects on `CallInput`. Place
dependency lowering executes the producer and its checked `Invoke` before the
prepared input is published. The producer retains its detector, source location
and failure cleanup; the later copy/borrow retains only its own staging and
ownership events. Unexecuted place selection checks remain on their owning
operation, including the existing checked array-address prefix schedule.

The backend's passive generated-class representation proof composes through
nested concrete record and fixed-array fields. Every visited record must retain
generated destruction and no active cleanup/drop state; copy publication also
requires generated, available copying at every nested record. User destruction,
borrowed fields, state-bearing bases and non-passive storage do not become
passive merely because an enclosing type has a generated special member.
The exact constructor parameter-to-field schedule remains unchanged. Recursive
proof state rejects cycles and memoizes shared nested records, while the
existing scalar/array-leaf path requires no proof-state allocation.

MIR independently checks the selected target, typed inputs, dominance, failure
sites and cleanup transfers. The object-lifetime operation's effects compose
with the selected constructor's effects, and the original failure record drives
field rollback and caller cleanup. Source drain guards continue remaining
element destruction after the first failure using ordinary destructor bodies.
Reference, owner-dependent text and raw-pointer inputs retain their existing
access/escape obligations; native copyability grants no borrowing permission.
Concrete pack flattening uses the same bounded `CallInput` type-compatibility
predicate as independent MIR verification. It retains the source operand type
and exact selected parameter type for existing null-pointer and pointee-const
conversions, rather than rejecting a valid conversion or changing the selected
constructor signature. Removing pointee constness and changing pointee types
remain invalid.

Generated same-type raw copy/move construction has no source-constructor target.
Direct
arguments and concrete pack expansion retain the same ordered `CallInput`
preparation. The backend must not introduce a native block-local owning
temporary outside that schedule: on capacity failure its destructor could
otherwise hide the original failure instead of using MIR's secondary-failure
cleanup path. Capacity success/failure and failing destructors are checked for
both spellings, without introducing a public container-name rule.

The optional-storage publication capability consumes exactly one completed
element of its exact payload type, with no source-constructor target. Public
emplacement resets the old value and constructs its replacement in ordinary
GTI/MIR before publishing it. Constructor arguments, partial construction and
first failure therefore use the existing construction protocol rather than an
unchecked native constructor hidden inside a storage intrinsic. Whole-program
verification checks the exact element and transfer contract. The inline slot
does not encode external-owner loans: semantic admission rejects borrowed-state
payloads even without an accessor call, and MIR independently checks the
concrete payload's movability and borrowed-state facts, including actual fields,
bases, aggregate components and captures. Neither assignment capability nor a
public container spelling grants admission. Source sparse and prefix wrappers
retain their own payload constraints and general lifetime/borrow obligations;
they no longer have private MIR storage types that recognize those public
container names. An empty optional storage value is not an exemption from its
independent payload check.
Publication also rejects an owner-dependent text expression, matching sparse
and prefix storage. Text parameters conservatively retain that dependency even
when a caller passes a literal; the generic optional value constructor cannot
store them until its contract can distinguish static text from an owner loan.
Empty optional text storage remains permitted.

Reset of the same inline capability uses the shared element-removal cleanup
recipe also used by general raw destruction. MIR independently
derives the payload recipe and its destructor failure effect. Fallible reset has an Invoke
edge, with no new local failure site: the payload destructor's original record
propagates through caller cleanup. The representation retires engagement
before running that recipe and ends the disarmed native shell afterward;
failure cannot make the containing owner destroy the payload twice.

Source prefix erase uses general destruction and relocation in ordinary GTI.
MIR independently proves generated relocation into an empty element slot,
including guarded source-destructor state, every field and base, and recursively
movable capture/aggregate state. This is not an assignment proof: overwriting a
live value still requires its cleanup. Declared/deleted moves and missing guards
cannot satisfy the contract.

Erase detaches the suffix from the prefix before running the selected element's
cleanup. On success, proved-failure-free moves close the hole and restore the
contiguous prefix. On failure, the operation drains the detached suffix in
reverse order, then returns the original record through `Invoke`; ordinary
caller cleanup owns the untouched prefix. A second failure while draining the
suffix terminates before native teardown with both source records. Local bounds
failure changes no live state and retains the erase site's ordinary diagnostic.
The collection matrix covers first/middle/last removal, append after success,
direct leaves, owning aggregates, nested collections, and inherited elements.

Source sparse and prefix storage use `ObjectDestroy`. Lowering derives the
element cleanup recipe from the concrete operand. Verification checks the
recipe independently. Proving a local check safe still leaves every source
destructor's effects to account for. See [retired removal operations](archive/engineering-history.md#retired-storage-removal).

`ObjectConstruct` records unsafe final-address construction with the exact
selected constructor, concrete input types, prepared-parameter handoffs and
constructor-failure edge. It reuses the ordinary constructor body and rollback
schedule. It has no container preflight:
alignment, extent and vacancy belong to the unsafe caller. The verifier rejects
unrelated allocation metadata, borrowed destination authority and mismatched
constructor/failure metadata. Scalar construction and generated transfer retain
their exact typed selection. The backend supplies the address to the selected
verified constructor; it does not infer lifetime permission from C++ traits.

The declaration-bound `UninitializedStorage` class capability supplies only
layout and inert representation. Concrete semantic traits derive copy/move
eligibility from the payload's bitwise relocation contract and propagate its
concurrency capabilities. MIR independently verifies those facts, empty field
shape, generated special members and absence of payload cleanup. The backend
implements a byte representation with no engagement state; source wrappers
use ordinary address formation and existing typed/erased pointer conversions.

`ObjectRelocate` is an unsafe, failure-free `Call` over two identical writable
complete-object pointer types. Verification checks the exact metadata shape
and rederives failure-free relocation eligibility from concrete MIR type facts.
It permits no constructor override, cleanup recipe, storage preflight, loan or
failure edge. Its effects conservatively read/write unknown memory, move and
initialize a value, forming an optimization barrier. The backend performs the
verified generated transfer, then ends the inactive source representation;
it must not invoke source GTI cleanup or acquire/release a byte region.

`ObjectTake` transfers one writable raw complete-object pointer into an owned
result. It carries the same explicit `ObjectLifetime` permission and verified
failure-free relocation facts. Its exact shape permits only the ordinary
initialization event for the result's cleanup obligation, which lifecycle
verification binds to the result and its consumers. There is no checked source
obligation: retiring the raw source in its enclosing storage inventory is the
unsafe caller's responsibility. Unknown-memory read/write, movement and
initialization effects prevent removal or reordering across storage effects.
LLVM uses the verified type's generated relocation into the ordinary result
destination; it does not construct a replacement or invoke a custom move.

`ObjectDestroy` generalizes this exact `elementCleanup` contract to one writable
raw pointer. Semantics requires explicit `ObjectLifetime` unsafe permission and
an inferred complete pointee type. HIR seeds the concrete lifecycle declaration;
MIR independently checks the raw operation shape, rederives its entire cleanup
recipe and preserves destructor propagation. It has no local bounds/vacancy
detector or storage owner: raw validity is the caller's unsafe obligation.
The backend invokes only the verified recipe, retires the disarmed native
representation, and returns its boolean cleanup result through `Invoke` without
replacing the original failure record. No byte release occurs. Effect analysis
includes the same exact destructor targets and synchronization effects; the
optimizer classifies raw lifetime end as a conservative memory/cleanup barrier.

Source-defined sparse policy uses private boolean checks for vacancy, liveness,
relocation capacity, source initialization and destination vacancy. Source GTI
computes each condition; the intrinsic only raises its exact existing
`InvalidStorageState` detail when false. The shared intrinsic failure mapping
feeds semantics, MIR verification and lowering, just as the key/container
argument checks do. These calls have no storage inspection or lifecycle side
effects. They remain trapping optimization barriers without a supported
discharge proof, and forged outcome families are rejected independently.

Explicit removal retires the sparse live byte or prefix length in source
before cleanup, ends the disarmed element representation once, and uses the
ordinary MIR `Invoke` failure edge. Source checks create local records at the
removal site; general object destruction propagates a destructor's already
complete record without overwriting it. Caller cleanup drains the remaining
live elements. Source-defined vector/storage `clear()` loops use these same
operations. Version 63 records the earlier private arbitrary-index prefix
erase protocol, not an additional current storage engine.

The former `StorageTryAdopt`/`StorageAdoption` capability and its private
sparse destination type are retired. Descriptor validation, two-region lease
publication and metadata initialization are ordinary source operations.
The unsafe binding contract establishes provider obligations; general
`ObjectLifetime` calls establish typed construction, relocation and destruction.
No MIR instruction adopts a sparse bitmap or implicitly allocates bookkeeping.

Source collections traverse live elements in reverse and use `ObjectDestroy`
for element cleanup. Check the exact child recipe, destructor propagation and
failure cleanup. Exercise sparse slots, moved and empty collections, nested
owners and inherited rollback in `tests/slow/memory/collection_cleanup_failure.gti`.
The [former private storage walkers](archive/engineering-history.md#private-storage-walkers)
record the earlier protocol.

Program v60/body v52 extend v59's single-owner descriptor into an ordered
aggregate cleanup tree. Generated classes retain every active field in reverse
declaration order, then their active base; unique-owned generated aggregates
retain the pointee schedule before allocation release. Terminal leaves include
lifecycle-guarded source destructors and cleanup-free scalar ownership/storage,
so ordinary `std::string` can coexist with fallible resource owners. The HIR
lowerer constructs the schedule and the MIR verifier independently derives and
exact-compares it. Effect composition retains every source-destructor target,
not one representative leaf. Releasing owned allocation remains a runtime
effect even when those source destructor bodies are empty. Raw allocation
obligations do not gain pointee cleanup.

The outer `Drop` uses the existing `Invoke` and primary/secondary record
protocol. Within the ordered schedule, a first failure is retained while the
remaining children drain. A second failure terminates immediately with both
records. A schedule entered during failure returns on its first new failure,
without native teardown running any remaining children before the terminal
MIR edge. Generated C++ helpers consume the selected steps and eventually tear
down empty representations; they do not consult AST/HIR to reconstruct cleanup.
A private runtime scope can carry an incoming cleanup-failure context through
calls, but the verified MIR record and schedule remain authoritative; it is
not a second source-level failure system. `aggregate_cleanup_failure_runtime` and
`unique_pointee_cleanup_failure_runtime` own the focused runtime evidence.
Program v58/body v50 add `InitializeBase` and a constructor-only `Base` place
projection, selected by exact concrete base identity. The operation invokes
its selected constructor in place and arms one `ConstructionRollback` only on
the success edge; it never publishes a standalone class value.
Program v57 adds exact C-thread runtime declarations, registered callback-entry
policy, and hosted startup/shutdown calls. Program v56/body v49 introduced the
resolved `requiresUnsafe` function contract and
`DeclaredUnsafeCall` instruction marker. HIR checks the declaration flag
against semantics, MIR checks direct calls against their exact targets and
rejects unsafe targets in native/managed adapters and function items, and
lowered construction preserves declaration/instance agreement. The detached
lowered serialization advanced to `lowered-program-v6` for the additional
declaration flag. This is caller-permission metadata, not a new execution or
failure mechanism: ordinary calls and existing cleanup still execute from MIR.
Program v55/body v48 add `AllocateObject`, the generated `ObjectAllocation`
drop obligation, and the instruction's exact `object-allocation` identity.
These separate raw allocation from selected ordinary class construction; raw
storage is not a live source value or a source-address capability.
Program v54/body v47 add the nominal function ID to function-item semantic
types and serialize the new zero-state `FunctionItem` operation with its exact
concrete namespace target. Program v53 adds the closed payload-enum lifecycle
table: exact enum identity, folded traits, enum-wide active cleanup, dense
variants, ordered field types, and per-field active-cleanup facts.
`PayloadConstruct` exact-checks that table, transfers every active owning
operand once, and initializes one enum value
obligation; `PayloadExtract` and switches observe an active enum place without
copying the enum, or, for a consuming switch, move fields out of its hidden
subject binding with one final `TransferOut`. Nested enums, fixed arrays and
result payloads use structural success/error drop recipes, not class-only transfer
rules. Program verification rejects recursive inline enum/class/array layouts
before invoking recursive trait or drop queries; owning indirection is not an
inline-layout edge. A prepared move identifies its source/generated drop in
the correct HIR/SSA identity domain and preserves the exact place and slot;
missing or substituted identities do not authorize publication.
Program v52 serializes ordered type and `uint64_t` value arguments on every
concrete function row. HIR-to-MIR lowering and the detached lowered verifier
exact-compare both vectors, so a nondeducible value-only function or method
cannot collapse into another instance or delegate identity recovery to native
parameter types. Program v51 extends the version-28 benign-event rule to the
trivial-commit
assignment: a `Reinitialize` that leaves an always-available, trivially
destroyed destination available on a reachable edge is equally
state-preserving, because the checked write helper leaves the destination
untouched when it fails. A dynamic fixed-array element write therefore keeps
the `Invoke` edge that publishes its `index_out_of_bounds` status; before
v51 the eligibility predicate rejected the write's `Reinitialize` event, the
edge was never routed, and the emitted checked write discarded its failure
status — an out-of-bounds write silently no-opped while the matching read
raised. Program v50 adds the bounded two-phase mutable loan for plain
source-defined subscript and dereference stores described below. Program v49
and body v45 add the explicit early-exit full-expression
marker role used by `?` propagation, which through `std::tryable` branches on
its `has_value` call and returns the residual's construction or registered conversion. Each propagation
failure edge retains a path-exclusive boundary alongside the one ordinary
continuation boundary, so verification can prove exact temporary and lexical
cleanup without reopening HIR. If propagation leaves nested result regions,
the residual path unwinds each region from the inside out. Each region's locals
end before the enclosing expression's loans and temporaries. The success path
keeps its original scope and temporary state. Program v48 and body v44 serialize the exact
designated stored-reference field on a by-value carrier's `Stored` entry loan.
Verification binds that field to the unprojected formal-parameter source and
uses it to prove the exact runtime referent or returned carrier transfer without
backend reconstruction. Program v47 and body v43 exposed the lowering-owned
dormant trusted-wrapper marker on every body header. Program v46 added the
ordered managed-thread task-adapter inventory. Each row
binds one exact task type and once-invocation contract to its HIR spawn value,
MIR body/instruction, and mandatory worker-failure/native-exception firewall.
Verification requires every concrete private thread-spawn intrinsic to retain
its adapter reference, so deleting both that reference and its inventory row
cannot create a self-consistent forged program. Synchronization records remain
backend-independent operation identities rather than private-intrinsic tags.
One shared constexpr validity table admits relaxed/acquire/seq_cst loads,
relaxed/release/seq_cst stores, all five read-modify-write orders, and exactly
nine strong-CAS success/failure pairs. Semantic resolution selects the record
from exact private declaration identity, HIR copies it, MIR lowering retains
it, and both program verification and backend preflight consume the same
operation-specific legality contract.
Missing, duplicate, reordered, retargeted, or inexact adapter rows are rejected
before backend entry.
Program v45 adds concrete fixed-array drop schedules: every array drop retains
its ordered extents, exact leaf type, and leaf class instance when applicable.
This lets verification and backends consume reverse element cleanup without
recovering array lifecycle meaning from a source type or target spelling.
Owning payload-enum array leaves use the existing aggregate element recipe
with the enum's active-alternative children. The program verifier requires
the exact array extents and leaf identity, and rejects a missing element
cleanup recipe. Completed initializer elements transfer their temporary
obligations into the array; failure before publication retains cleanup of the
completed prefix. Element movement retires the source enum's active payload,
so subsequent reverse array cleanup does not destroy it twice. This admission
requires no new MIR operation or backend-specific ownership inference.
### Verifier records

Instructions and transformations carry the exact safety discharge and local
failure origin. Independent replay relies on block, instruction, value and
place identities. [Optimization](optimization.md) describes the active proof
families. Effect summaries cover functions, constructors, destructors and
lambdas. The verifier checks block parameters, edge arguments, instruction
tombstones, edge-value provenance, and the access and parent/child loans of
range iteration. Constructor identities retain ordered local type and value
arguments. Call inputs preserve temporary loans and default-argument provenance.
Constructor initializers retain the explicit argument count.
See the [earlier schema changes](archive/engineering-history.md#verifier-records).

A source function whose signature gives its carrier result static origins may
return only alternatives without stored references, even without a complete
input-dependency contract. Complete-borrow verification independently reconstructs
all reachable normal returns and may reuse their well-typed empty dependency
set at callers. Unknown, recursive, non-returning or reference-bearing results
cannot establish this empty proof. This supports source error adapters returning
reference-capable result types without weakening the successful reference's
owner contract; the non-returning mutation in
`tests/unit/from_propagation_contract.cpp` protects the proof boundary.

Every optimizer rewrite carries replayable proof in the rewritten node
itself, so a backend consumes optimized MIR without recovering
transformation authority from HIR. A literal produced by an identity
fold retains its dominating source value (`IdentityFold`); a literal
produced by folding a comparison or logical operation retains the folded
operation and its exact operand values (`ComputeFold`), and the verifier
re-evaluates the fold through the single `evaluateMirComputeFold`
authority — the same function the optimizer used — over the dominating
operands' literals. A `Branch` rewritten to a `Goto` retains its
condition value (`BranchFold`); the verifier re-reads the dominating
literal condition, and the optimization-coherence replay re-selects the
taken target from the exact source branch and recomputes block
reachability, which the body verifier keeps truthful at all times. The
local fold client checks its eligible literal/identity/compute rewrites under
shadow agreement with the HIR constant-analysis replacement for the same HIR value;
other MIR passes use their own independently replayed proof records. The
fold pass iterates queue-and-apply rounds to a bounded fixpoint so
comparison, identity, and branch folds cascade inside one verified
transform report. Branch folds are currently scoped to function bodies
without loans, drop obligations, cleanup boundaries, failure records, or
frozen program-initialization steps; widening into those schedules is
recorded work, not an implied capability.

Safety-check optimization does not erase the checked source operation from
MIR. `MirInstruction::safetyDischarges` records only the exact local failure
outcomes proved unreachable by canonical body-local analysis. Verification
requires sorted unique records, a matching failure origin and outcome, and an
operation/family combination supported by the MIR contract. A checked
instruction remains failure-capable for every outcome not listed. Canonical
source MIR must have no discharges; optimization coherence derives each one
again before the optimized program can be published.

Every destructive rewrite also emits a sorted typed `MirTransformRecord`.
The stable instruction address is `{MirBodyAddress, MirInstructionId}`, not a
block-vector index. Records retain the pass, affected identities, source
provenance, proof kind, required analysis facts, and, for a safety discharge,
the exact outcome and related places. They remain untrusted:
`verifyMirOptimizationCoherence` independently replays every record from
canonical source MIR and exact-compares the result before
`LoweredProgramBuilder` can seal it. Instruction removal preserves its
identity as a canonical inert tombstone, while unreachable-block removal
retains the stable identities named by its record.

Block parameters provide the first explicit normal-edge value merging
vocabulary. Each parameter owns a new typed MIR value with source provenance;
`Goto`, `Branch`, `Invoke`, and every `Switch` edge carry ordered
arguments. Verification enforces scalar non-owning parameter types, exact
arity/type, predecessor-edge coverage, definition/use indexing, and dominance.
Class, owner, reference, array, closure, and storage parameters are rejected.
The current scalar-promotion client is deliberately acyclic and excludes
failure, ownership, loan, raw-memory, synchronization, cleanup, and lifecycle
state.

Each concrete callable instance also stores one `MirEffectSummary`. The
summary spans memory/place access, allocation, runtime and user-code calls,
traps, moves, drops, loans, synchronization, and receiver/argument escape.
`deriveMirProgramEffectSummaries` uses a deterministic call-graph fixed point.
Exact acyclic static calls may consume proved target summaries; recursive
components, virtual dispatch, declarations, native boundaries, and unresolved
calls remain conservative. The one declaration exception is the declared
process-allocator runtime contract below: its exact classified declarations
carry a precise local summary that callers consume like a source summary. Verification independently derives the least
summary, rejects under-approximation, and accepts conservative
over-approximation.
Version 20 introduced function-definition provenance and the first MIR-owned
defined-failure effect summary. Each concrete function records
`DefinitionKind::Source`, `RuntimeBinding`, or `Declaration` and a
`mayRaiseDefinedFailure` bit. Version 21 extends definition provenance and that
bit to concrete constructors and destructors and makes
`MirDefinedFailureEffects` the canonical three-kind result. Source constructors
and destructors are distinguished from declarations; a runtime definition kind
is not valid for either lifecycle body. Program lifecycle state records an
explicitly defaulted default constructor or destructor as `Generated`.
That policy does not create a user-authored body. A selected generated default
constructor whose fields or base need execution now has its own exact MIR
schedule; trivial targetless construction and structural drops retain their
verified generated operations. Neither policy authorizes a native body walk.

Version 22 adds the pointer-free merged program-initialization unit/step plan
and serializes each block's exact
`ProgramInitializationStepId` tag. Version 23 adds the pointer-free
`MirHostedStartupPlan`, the compiler-generated `HostedStartup/<entry>` body,
its dense operation inventory, and exact generated-entity provenance tags on
places, values, drops, instructions, and terminators. It also serializes the
source `main` anchor and the exact target and program-initialization calls used
by that hosted boundary. Version 24 adds that boundary's Stage-E containment
operations -- `RouteOperationFailure`, `DropFailureCleanup`,
`RouteCleanupFailure`, `EndFailureCleanup`, `ContainFailure`, and
`TerminateCleanupFailure` -- together with the generated failure-record and
cleanup-boundary provenance tags each one owns. Version 25 makes checked
failure-edge eligibility position-independent: the same verified
Invoke/record/cleanup contract that covered full-expression roots and
prepared-call-argument detectors now covers every eligible checked scalar
computation, load, and ordinary call in any nested value position of a
failure-control-flow body, and the verifier requires exactly one edge wherever
the shape is eligible. Version 26 lowers a same-domain scalar compound
assignment or increment/decrement to its ordered read/operate/commit schedule
-- `Load` of the place, the exact checked arithmetic `Compute`, then an
ordinary `Assign` commit -- instead of one closed compound instruction, so the
update uses only MIR's primitive vocabulary and its check routes through the
ordinary failure edge. Version 27 gives an ordered `Construct` the same
failure-edge contract as an ordinary call: a failure-capable construction
carries its own `Invoke`/record/cleanup edge, and a full-expression-root
construction with a cleanup-owning result initializes that result only on the
success edge, so failure cleanup can never drop an object whose construction
did not complete. Version 28 stops treating an ownership event as a blanket
disqualification: a state-preserving read (`Read`, available to available, on
a reachable edge) leaves nothing for a failure edge to unwind and no longer
blocks routing, while any event that moves or reinitializes ownership still
does. Version 29 admits a checked assignment whose destination is trivially
destroyed and which runs no lifecycle event: a failure writes nothing and
leaves no state to unwind, so its edge needs only the ordinary temporary and
scope cleanup. This covers the narrowing compound forms that keep a closed
instruction. An assignment that replaces an owning value still requires the
destination's own unwinding rule. Version 50 completes that admission for the
element write: a `Reinitialize` ownership event on a trivial-commit
assignment that leaves an available destination available on a reachable edge
is state-preserving in the same sense, so a dynamic fixed-array element write
routes the `Invoke` edge that consumes its checked helper's
`index_out_of_bounds` status. Version 35 records the exact binding place
for a failure-capable lexical result used as a direct initializer. Its
`Invoke` success successor must contain the unique matching `Initialize`,
which arms the binding only after the call succeeds; the failure successor
therefore cannot observe or drop an uninitialized destination. This is not a
general owning-result exemption: results without that exact destination proof
still require their own success-edge drop obligation. The defined-failure bit
deliberately covers only GTI
defined failure; it is not a summary of allocation, arbitrary user code,
synchronization, or the other dimensions of the separately implemented
`MirEffectSummary`.

Version 36 makes local reference initialization self-contained. A `Loan`
operand used by a binding `Initialize` retains both the provenance loan and the
exact runtime address-source place. These facts may intentionally differ for a
borrow-carrying value: the loan protects the owner while the place names the
object being aliased. Verification requires the source place to be available,
type-correct, and paired with the destination carrier. Backends consume that
place directly and do not reconstruct source expressions from loan parents,
full-expression roots, or carrier order.

Version 37 makes a by-value stored-reference carrier return similarly
self-contained; version 48 completes its independent proof. Lowering gives the
carrier parameter one body-local entry `Stored` loan whose unprojected formal-
binding source is the opaque identity of the external dependency proven by
semantics, and the loan retains the exact ordered designated field path down
to the reference leaf. Each step is checked against the concrete class fields.
The current field-aware contract permits any number of shared and exclusive
paths. Its entry loan retains each designated path and permission; at a call
boundary its result loan retains every independent caller source in `source`
plus typed `additionalDependencies`. Constructor and function summaries retain
the complete field-to-formal-origin map. These are checked dependencies, not fabricated
storage under a single merged owner. Loan conflicts, scalar-promotion admission,
and alias/escape analysis inspect the entire set. Shared reference/subview
projections conservatively preserve that complete set rather than independently
shortening one owner's endpoint.
When a result composes several single-path shared entry carriers, compact
source identity is decided per selected input, not by the result's field count.
Each mapping preserves its own opaque entry source and destination field path;
the verifier independently rejects substitution or collapse of those sources.
Two distinct result fields may intentionally name the same concrete owner.
Their field paths remain distinct in `additionalDependencies`; equality of the
source place is not permission to discard either path. Typed field projection
preserves its semantic overlap key so local publication can reconcile every
dependency. A cleanup-bound construction from one shared input retains that
input's ancestry while recording the full result map. Multi-input composition
does not invent a common parent. Independent mutations reject missing or
collapsed result paths and premature release of the guarded pair.
When an additional concrete dependency originates through an independent
reference-formal entry or an explicit loan-rooted place, it retains that
input's authority separately from the primary parent. Canonicalizing a source
place does not erase the formal's entry permission. Body verification checks
the secondary input's liveness, containment and access at publication, retains
it in the lifetime/ancestry graph, rejects cycles and child-before-input release,
and continues to check every protected place for conflicting access. It does
not require unrelated inputs to fit inside the first parent's storage. The
ordinary primary reborrow and its suspension/reactivation remain represented;
escaping publications keep their separate transfer contract.
Returning the carrier or its exact stored referent publishes a fresh escaping
`Return` loan through one `Borrow` operand that names that entry loan. A carrier
return also names the exact SSA value loaded or moved from one of that loan's
carrier bindings. A reference return carries a binding-rooted runtime place
whose only projections are that designated field path and its dereference. The entry
loan ends at that transfer. The verifier independently rejects a projected or
wrong-field entry, a shell or unrelated same-typed carrier, an ordinary call-
result place, a reused or multiply produced return loan, a wrong payload or
referent type, or a terminator that does not carry the same loan and exact
runtime value/place.

Construction of a nested carrier consumes the parameter's entry dependency
through an explicit `Borrow` publication to the exact initialized field,
followed by `EndBorrow` for the incoming dependency. The field initializer's
ordered copy/move value remains the physical shell transfer. Verification
checks the constructor's parameter, initialized field, full reference path,
access mode, and value transfer together; neither the shell's address nor a
same-typed unrelated field substitutes for the external owner. A projected
receiver can inherit this dependency only along the verified reference-bearing
path. Backend projection spelling follows those typed fields and represents
the final reference dereference without reconstructing ownership.
For a cleanup-free, generated-copy read-only carrier parameter, native member
initialization may copy that shell only when the copy binding also proves its
exact entry-to-field `Stored` publication. The same proof admits the parameter's
representation slot; it does not turn the by-value shell into the referent.
After exact field-mapped publication, cleanup of a copied formal shell is also
distinct from destruction of its external referent. The verifier recognizes
this only through the entry's checked reference-field/dereference path; an
ordinary owned field does not receive the exemption, even when its type matches.

A nested shared-view value return binds the actual `Load` operand's field
prefix to the source entry dependency and publishes result-relative stored
paths. The verifier checks the runtime load independently of the summary;
changing only the summary, load prefix or result path cannot redirect a view.
At a call on a nested member, lowering composes the receiver's exact field
prefix with the callee's relative path before selecting a concrete stored
dependency. Different same-typed referents therefore remain distinct.

References to a carrier's owned scalar or owned allocation instead protect
its physical shell as well as any external stored dependency. That dependency
does not make an owned element survive moving, replacing or destroying its
carrier. Conversely, copying an external shared view does not freeze ordinary
disjoint shell fields. A cleanup-bound carrier may have received its dependency
through an exact whole-value initialization or move chain; the shared verifier
query proves that historical identity while the flow verifier still requires
the currently active owner and valid loan state. This is not an exemption for
use after movement or for ending a resource loan before cleanup.
A by-value `Stored` entry loan initially names only its actual formal parameter,
even when completed semantic flow already associates the dependency with a later
local. Lowering records that local only at its actual transfer. The formal remains
an immutable provenance anchor after movement, not a second live exclusive value;
current binding availability is tracked separately. Its exact reference-field
access is independently checked for cleanup-free as well as cleanup-bound entries.
For a cleanup-bound entry, every additional carrier must be reachable
from the formal's initially active drop obligation through exact lifecycle
transfers; an unrelated same-typed local or parameter cannot supply this proof.
The program verifier checks this history independently of the loan's carrier
summary, and the flow verifier still checks active ownership at each operation.
A cleanup-bound object's destructor may write what the object's exclusive
references reach. An escaping loan made through such a reference, like a view a
function returns, names that referent and no part of the object, so the drop
rejects it separately. A store of such a loan into storage that outlives the
body is rejected at the store, since the destructor runs while it is held.
References the object holds as shared are not affected.
A newly constructed cleanup-bound owner can retain a copied passive view's
shared dependency as a distinct child loan. Its cleanup obligation does not
merge with that view's ordinary last-use endpoint. Mapped reference returns
through carrier aliases select the exact active stored dependency as parent;
the physical alias and the external referent are not interchangeable. Body
verification checks the selected operand/dependency ancestry and access, while
program verification independently substitutes its typed field path, including
projections beneath the stored reference. Lowering preserves the typed path
prefixes and publishes returned call-result loans before child-first retirement.
Finishing a derived view does not retire an external-owner loan still retained
by another live physical-shell alias. Child-first endpoint selection accounts
for both parent reborrows and stored dependencies; independent verification
rejects ending either kind of authority before its dependents.
Read-only structural range elements retain the exact iterator dereference
`CallResult` chain when it terminates at the semantic range loan, including
a range reached through a borrowed-success carrier and reference accessor.
Source-defined iterators can carry that exact owner through a separate
`storedDependency` rather than a parent reborrow; both relations retain their
independent identity and child-first endpoint checks. A structural traversal
through a read-only formal with an opaque, single stored entry group gives
the hidden range reference a loop-local reborrow below the formal. That
loan names the selected range storage and keeps the external dependency
separate, even when another accessor also uses the formal. When the range
loan is the formal's entry loan, the cursor keeps its `begin()` `Stored` loan directly
below the entry, and the staged element owner and element alias carry the
element access `CallResult` whose `storedDependency` is that cursor. The
program verifier
requires a borrowing call or constructor's result loan to remain `CallResult`
or `Stored`, matching the producer, rather than accepting a forged `Local` loan
with otherwise unchanged source metadata.
For `CallResult`, `producedBy` must equal the owning call/construct's source
value identity as well as retaining the exact origin and access mode. A
different producer is compiler corruption even when the selected source place
is unchanged; backend address publication cannot repair that provenance.
They do not retire that chain and replace it with a `Local` loan against the
coarser shared range. The selected returned address and child-first lifetime
therefore survive through each iteration's last use, break, continue, return
and defined-failure cleanup. Mutable iteration retains its existing direct
exclusive parent/element contract; no shared access is widened.

When retiring a reborrow, the child-first endpoint calculation folds in
uncarried temporary ancestors up to the first entry loan. A reference field
on a receiver can have no local carrier and still belong to the caller.
Its entry survives a loop's cleanup so another traversal can borrow it.
Explicit entry endpoints and independent verifier checks are unchanged.

Targetless generated move construction preserves the source carrier's complete
dependency set: origin places, permissions, ancestry and destination field
paths. Its reference-shaped special-member formal does not describe an ordinary
borrowing call. MIR explicitly transfers the already-moved SSA obligation into
the new result. Retiring the original lifecycle-bound loan requires that exact
source/result handoff and unchanged dependency set; a same-typed construction
alone is insufficient. Native reference members preserve their bindings rather
than moving the referents.

The bounded mutable-carrier extension reuses this explicit loan vocabulary
rather than adding backend-only lifetime inference. A mutable parameter or
local origin owns one active loan. Constructing a direct mutable carrier emits
a non-escaping mutable `Stored` child; moving or returning the carrier
transfers the exact runtime carrier and origin. A reborrow remains a child of
its live carrier; a consuming by-value relay instead publishes an independent
result dependency on the same external origin after retiring its input, as
specified below. The mutable parent is suspended until all child reborrows
and the carrier child end. Structural and flow verification
require the selected constructor/call operand to resolve through the declared
parent, require child-first retirement on every path, and reject copy,
reseating, forged ancestry, parent use while suspended, or an escaping child
shape. The C++ backend merely represents the already-verified reference field
and schedule.

A by-value call that consumes a complete borrowed carrier retires the input
loan on the call-success continuation before initializing the returned carrier.
A fresh result keeps its own loan and independent endpoint; the input's last-use endpoint only acknowledges its retired input
loan, including carriers with mixed shared/exclusive or multiple dependencies.
It must not leave the result
parented to the consumed shell or resurrect the retired formal at a later local
initialization. Independent verification still rejects forged field paths,
weakened access, retained consumed ancestry and omitted retirement.
If HIR also records that loan's last-use endpoint on the enclosing statement,
lowering acknowledges the already-emitted endpoint exactly once for that
statement. It must not emit a second `EndBorrow` or ignore arbitrary inactive
loans. For a conditional statement, only HIR's exact declared enclosing endpoint
can be acknowledged by nested transfers. Each arm has independent endpoint
state; the join retains an acknowledgment only when every normally reaching
arm supplies the same identity. A terminating arm supplies no fallthrough
evidence. When a consuming call retires a carrier's group in one arm of an
`if`, `?:`, `&&` or `||`, the carrier is moved on that path, so semantics
rejects any later use of it. Lowering then retires the same group at the end of
every other normally reaching arm, records the same endpoint there, and only
then joins, so every edge agrees. This applies only to a cleanup-free group: a
lifecycle-bound group is still needed by its carrier's drop, and a carrier with
a destructor consumed on only some paths is not yet lowered. Loop and switch bodies cannot export an unproved path-only transfer
acknowledgment. The result still retains every source dependency; live child
reborrows and unrelated overlapping loans remain conflicts.

Version 49 makes a summarized reference return runtime-exact. When a body
returns the borrowed result of a reference-returning call (a transient
`CallResult` chain whose tail matches the declared receiver, argument, or
global return origin), lowering publishes the fresh escaping `Return` loan
through one `Borrow` whose single `Loan` operand names the immediate
call-result loan, then retires that chain and any summarized entry loan at
the same instruction boundary. The `Return` loan renames only provenance for
the caller; the operand carries the exact runtime address the callee
published. The verifier admits exactly this forward — matching source place,
non-widened access, and an immediately following `EndBorrow` of the forwarded
loan — and continues to reject any other parentless `Borrow` from a `Loan`
operand. Backends copy the forwarded call-result pointer into the return
loan's pointer local; re-borrowing the provenance place would re-point the
published reference at the receiver's storage instead of the returned
element.

A reference bound to a field or element of a call's returned reference, such
as `std::vector<int32_t>& v = holder.get().items`, `root->items` or
`(*root).items` through an overloaded `operator->` or `operator*`, or the hidden
range of `for (auto& x : root->items)`, retains that call's result loan, as a
reference bound to the returned reference itself does. Its address is the
projected place rooted at that loan. Lowering does this when the place's only
projections are fields and elements and the call's loan has the binding's
semantic parent: none for a local owner, the entry loan of a reference
parameter such as `std::unique_ptr<Dir>&`. A Local loan on the projected
place would leave the call's owner unborrowed, and one on the semantic origin
could not name the address; `referenceAddressRetainsLoan` rejects both.
When the projection already carries a stored dependency through a guard,
the fresh accessor chain can supply the address only if its root retains
that exact dependency. The binding keeps the accessor loan, so the guard
remains borrowed while the projected range is live.

A range whose body always exits still has a structural increment and may
have failure cleanup there. Lifecycle ordering checks use reachable loan
ends. An unreachable end cannot witness the end of a live carrier, and an
unreachable return cannot establish its transfer.

A carrier construction that stores such a returned reference also retains
the exact call-result loan as its parent, whether its input is the direct
accessor result or a reference binding initialized from it. Its Stored loan
keeps the accessor result's external dependency separately from the physical
referent address. This applies to `Construct` as well as function calls;
verification checks the exact constructor input and dependency before either
backend can use the carrier.

When a call stages a temporary guard by value, its stored dependency can
lead through a local alias. That alias protects the underlying owner. The
receiver is still the guard, including when short-circuit evaluation places
it in a hidden slot. Verification checks the exact producer, materialization
and drop before accepting the reference. A local loan found through the
guard does not by itself identify a range cursor.

Temporary `operator->` and `operator*` projections use this same tracked
call-result chain. A further accessor such as `at()` can lend a reference to a
member or element while retaining the exact materialized guard and its stored
dependency. Descendant reference and view loans end before full-expression
guard cleanup, on successful execution and failure paths. The ordinary escape,
access and overlap checks also apply when a mutable dereference operator is
selected for a fresh receiver; freshness supplies no permission upgrade to a
read-only projected place.

A read-only binding through a mutable owner's smart pointer retains a
read-only call-result loan: semantics selects the read-only `operator->` or
`operator*` step from the binding's use (static semantics, accessor pairs), so
two such bindings, or a binding and a later read of the owner, coexist.

A reference to a borrowed carrier, of the carrier's own type or a base or
interface type, is initialized from a loan on the carrier object, as a `Borrow`
of a same-class reference publishes it. `verifyMirBorrowProducers` rejects one
backed only by the carrier's `Stored` loan (`reference to a borrow carrier is
not backed by a loan on the carrier`), because that loan designates the
external referent and leaves the carrier movable while the view lives. An
upcast call argument borrows the carrier's place, a call relaying it borrows
the carrier's shell, and an upcast reference return publishes the parameter's
exact referent.

A `std::string_view` or `c_string` is a borrow of its owner, checked by the
MIR borrow check like any reference (L-OWN-02 phase 4). Lowering keeps a
conservative loan on the argument of a call that relays text, as
`relay(text)` does over a literal-backed `text`, even where semantics gives
that result no borrowed state; the loan, not a separate text provenance
check, decides the result's lifetime. The former text-call borrowed-state
check is retired.

A dynamic-text return summary is an upper bound on dependent alternatives,
not a requirement to invent an owner for static storage. A read-only summarized
function may return a literal-backed text view or a null C-string alternative
without an escaping loan. Program verification independently requires the exact
typed string/null literal producer, with no borrowed state, input operands,
loan, side effects or lifecycle events. A copied stored view is the other
witness: one exact `Load` copying a place whose final `Field` or `Index`
projection has the returned view type, with no borrowed state, loan,
destination, receiver or lifecycle events. This witness dates from when
semantics rejected every dynamic view stored in a field or fixed-array
element; since L-OWN-02 phase 4 a local record may hold a local owner's
text, and returning a view copied from it is rejected at source by the
semantic return rule (`GTI-S2045`, "cannot escape without one exact owner
dependency"), not by this witness. A reference field ends in a dereference and never qualifies.
A third witness
is the result of a static call of a source text function that has no result
dependency, or of a text field relay, carrying no loan and no borrowed state:
the callee's own returns hold no owner dependency, and a field relay without
a loan reads a field of the caller's value. The retired text contracts used
to prove these callee facts; the callee's own borrow check and summary now
answer for them. A method whose predeclared
receiver relay its body never uses therefore returns `this.inner.label()` as
it returns a literal. Clearing a borrowed-state flag or a return loan does not
establish any witness. A function whose returns are all stored views or
literals summarizes no owner dependency at all. All dynamic alternatives still
publish and verify their exact escaping loan, and callers conservatively retain
the function's owner dependency regardless of the runtime branch.
A dynamic alternative may also return another text relay's result, such as
`return id(s, n);` or a recursive `return first(s, n - 1);`. Its Return loan
then transfers that call's own `Stored` result loan instead of the formal's
entry loan. The transferred loan must have the entry's exact source, access and
additional dependencies, with no parent or designated field. Its unique
producer must be a `Call` with an Argument origin and no field mapping, and the
returned value must be that call's result. `verifyMirBorrowProducers` already
proves that such a call's result loan names its selected input, so the formal
is the only owner either way.
A local copy of a text value relayed from a reference formal uses the same
entry authority. The abstract stored-entry publication proof checks the
call-result loan, its exact value input load from the formal's dereference,
and dominance of the call over the local initialization, including an `Invoke`
success edge. A matching declared return dependency alone cannot publish the
entry into an unrelated local.
The success loan always uses read-only access, including when the enclosing
method has a mutable receiver. A by-value nominal carrier parameter can provide
that success through its one exact designated reference path; the Return
operand retains both the external owner loan and the separately verified
runtime field/dereference place, never the carrier shell's address.

A constructor that forwards a single shared borrow from a by-value
parameter preserves the parameter’s entry loan in the store summary. The
caller checks the actual owner when that wrapper enters caller storage.
During function lowering, the HIR initialization plan identifies immutable
data with no borrowed contents, including embedded byte arrays. Once the
module exists, verification uses its storage places and initialization plan.
A call whose verified global result names itself can take scalar selectors
without reading its own result before initialization. Any dependencies
reported by the callee still participate in the result.

Text stores are ordinary borrow stores (L-OWN-02 phase 4). The ownerless
text contracts that `verifyOwnerlessTextContracts` derived for parameters and
fields, and their equality check against semantic `ownerlessTextParameters`
and `ownerlessTextFields`, are retired, as are `verifyViewedText` and
`verifyGuardedStores`. In their place:
- A write of text into a field, an array element, a payload or a capture is
  a store of the text's loans, checked by the caller-storage and
  expired-dependency checks like any borrow. A function that keeps its text
  parameter is described by its store summary (`retainingStores`), and its
  callers are checked against that summary, through forwarding functions,
  capturing lambdas (whose stores through a by-reference capture name the
  capture's root and map to what the closure borrows) and constructors (a
  construction applies its constructor's stores into its other arguments and
  into globals with the arguments' loans, and a base initializer does the
  same for its base constructor).
- Static storage starts empty in the carrier flow and has a root. A body's
  store of its own borrows there is rejected, and a callee's store of its
  caller's borrows there is part of its summary, rejected at that caller.
  Text-only static storage, which the program learns from its initialized
  text globals before any body is lowered, rejects a store holding any borrow
  of a body owner: a call result's borrow of its receiver, a construction's
  or call argument's loan designating a carrier's text field, or any
  designating loan of a whole text value. A direct field read keeps only its
  own field's loan, so a field that holds only literal text stays storable.
- A call or construction whose stores are unknown cannot be passed both a
  mutable destination (a reference, a mut receiver or a closure's mutable
  capture) and something that the destination may outlive: text, an object
  that holds text, or an owner whose text the callee may view. Literal and
  parameter text is exempt where the destination is this body's own. The
  check covers every body kind. It is made only if the callee may keep that
  input (`KeptInputs`): one of its own unknown-effect instructions reads the
  input, or passes it to a callee that may keep it. Functions, constructors,
  lambdas with their captures, receivers and every override that a virtual
  call may reach are followed the same way. The question names the
  destination too: an operation given nothing that may lead there keeps the
  input elsewhere, unless the body reads it back from there. A pointer, a
  body's own local and storage behind a reference that an input holds may
  lead there. Another input does only if the caller or the body connected the
  two. A raw pointer is not a destination here: a call given no other place
  for the text is the unsafe author's to justify. A native function keeps an
  input only in a mutable reference it is passed, since native code may not
  retain text ([native C interop](../language/native-c-interop.md)). An
  edited build records, for each function with an incomplete summary, where
  it may store and which input it may keep through which other, so its
  callers are checked again when one of those changes.
- A store behind a reference that an input holds (`handle.slot.label = text`)
  names no input of its own, so it leaves the summary incomplete. A caller
  maps it to what the inputs' references reach, and to each mutable reference
  it passes. A callable passed to a generic function is covered this way.
  The caller leaves out text of a parameter that the callee's own flow shows
  it stores nowhere outside itself. It also leaves out the loan of a closure
  it passes, where the destination can hold neither a reference nor a closure:
  a lambda may not store a borrow it makes of a capture, and what the captures
  hold is counted on its own.
  An unknown read cannot involve an input before
  its first possible use. The check follows binding and loan accesses,
  including the current operation and incoming paths through failure edges
  and loop back edges. Known entry dependencies always count. Once the
  input may have been used, unknown reads remain conservative.
  For a static call forwarding text, an argument prepared before that
  first use is independent when only loads and argument staging intervene
  from first use to invocation. Later writes could change a staged referent.
  Assumed writes take text inputs' loans, and a callee whose
  outside writes are unknown leaves the call's effects incomplete.
  When checking an override's static helper, an incomplete source mapping
  with no known retaining writes can still have a complete, empty set of
  caller-visible store targets. That independent proof discharges only the
  dispatch store check. Unknown targets and known writes remain obligations,
  and the proof supplies no information about the returned owners.
- A read of a value that can hold a borrow, whose owners the carrier flow
  does not know, at a point where one of the body's local loans has
  ended (`MirCarrierFlow`'s `ended` set), is rejected. A result whose type cannot
  hold a borrow (`holdsNoBorrow`: by-value closure captures, owned
  polymorphic classes judged by their own members, and a polymorphic object
  held by value, which is exactly its class) has an empty fact. The same
  rule applies at each nested unique-owner edge. An owned polymorphic
  callable's invocation parameters add no stored dependencies. Its fields,
  bases and the enclosing object's other fields are still inspected. Syntax text
  of a procedural request and a caller's source file and function names hold
  no owner.
- An erased function pointer's target may not keep one input's borrows in
  another; the declared-store verifier checks that.

For an unannotated external C declaration returning `c_string` with one
`c_string` parameter and optionally one `c_int*` in either position, semantic
analysis conservatively binds the result to the text input. The usual
argument loan keeps an inline observer's owner live through the last use.
This bound does not guarantee that native scratch storage stays valid
across calls. Unsafe callers still have to check the native API's lifetime
requirements. Multiple text inputs and other pointer types do not qualify.

An external C declaration returning an untracked `c_string` is also an exact
text producer. Its pointer validity and retention obligations belong to the
native boundary; the verifier does not require a source body for that call.
This admission requires C linkage, no source definition, and no result loan or
borrow contract on the target or call. It does not apply to GTI-owned strings'
dependent C-string observers or erase an annotated native result's dependency.
Text read from raw memory, below a raw dereference or raw index with only
field and element selection after it, is an exact producer for the same
reason: unsafe code took on its validity and lifetime obligations, and raw
writes are not checked text stores, so it is an inert native value with no
GTI owner to reconstruct. A checked dereference below the raw step reads a
referent elsewhere and keeps the ordinary rules. Likewise a borrowed-carrier shell reached
through a raw dereference has no checked owner: its shell loan carries no
stored dependency, and the raw-pointer audit owns that access.

What remains of `TextContracts` (`mir_text_contracts.cpp`) after L-OWN-02
phase 4 is the constructor field-relay analysis (`initializerTextInputs`)
that the view-field verifier uses for publication, with the shared type
queries and the return summaries that analysis reads; it no longer verifies
or rejects anything itself. A call's result holds what its callee's returns
hold, mapped through the call's arguments and receiver. `TextContracts`
summarizes each source
function's returns once, from bodies alone and never from a declared
contract, so declarations cannot justify one another cyclically. A summary
is the least fixpoint over the returns of each set of mutually recursive
functions: it starts as that of no completed return and only grows. A
recursive call reads the summary computed so far, so a recursion that
permutes its formals, such as `return f(t, s, n - 1);` beside `return s;`,
reaches every formal that some depth of it returns. The first function of a
recursive set to be evaluated repeats its returns, with one evaluation of
each other member per pass, until no summary of the set grows, and then
completes them all; a summary that read an unfinished one stays provisional
until then. A recursive text result is therefore ownerless exactly when its
other returns are. A lambda invocation's result holds what the lambda's
returns hold in its own body; a lambda has no relay contract, so a returned
formal or capture there is unknown text. Semantics rejects every escape of a
capture's text (`L-OWN-02`), so such a result reaches only local uses, which
need no proof. An invocation through a GTI function
pointer holds what one of its targets returns. A virtual call's text result
is bounded by what its inputs hold: each override keeps its root's summary,
which the dispatch table verification requires. A pointer value only comes
from a forming site naming one stateless function or lambda, so the
program's forming sites of the pointer's type are every target it can reach;
a target's returned formal or field is unknown text there. This covers
`std::function_ptr`, `std::function_ref` and any callable built on them.

Text read through a reference that a source call returned is summarized the
same way: the callee's Return loans name the referent, and its sources are
mapped through the call. A place rooted at a value, which is how a reference
pattern binds a payload, holds that value's text, so a payload accessor such
as `expected::error()` reads the extracted payload. A method that returns a
reference to its receiver's direct text field lowers it as a plain borrow of
that field. The text is the caller's, so the borrow needs no stored
dependency in the body. Over a
receiver that carries a `Stored` loan designating that field, a view copied
through the reference carries the call's result loan, whose stored
dependency is that owner loan, so the borrow check keeps the owner borrowed
while the view is used, as for a view copied from a field read. A method that
returns another call's text reference
publishes a `Return` loan that reborrows the call's result loan.
The verifier's carrier shell rule takes the expected stored dependency
exactly from the forwarded result loan.

A local text value copied from a stored reference field retains the receiver's
abstract external owner entry. The exact typed field-and-dereference `Load`
proves its source. A by-value text relay preserves that projected call origin
and records the entry as a separate stored dependency; local publication does
not replace the call origin with the receiver shell. Program verification
checks both the staged argument's load and its matching external entry, and
rejects removing either identity. This changes neither permitted escapes nor
the lifetime required of the backing text owner.

A construction may instead publish dynamic text (`L-OWN-02`, phase 1). Its
`dependentTextPublication` flag marks borrow facts that belong to the call:
the target constructor's own summary stays empty. The call has one
`BorrowedFieldOrigin` from an argument to a direct text field of a class
without borrowed state. Its result carries a read-only `Stored` loan that
designates exactly that field. The constructor-summary match accepts the
call only when the constructor's sole text initializer of the field reads
exactly that formal and no other text initializer does
(`initializerTextInputs`). A read in another initializer makes the formal
non-exclusive.

The field-level ownerless contracts (`ownerlessTextFields`,
`fieldContractFunction`, `accessorResultFields`, `heldFieldSources`) that
`TextContracts` once derived and checked against the declared contract are
retired with the rest of the text-contract verifier (L-OWN-02 phase 4). A
callee that keeps what a reference argument holds keeps every field's owner,
as a Rust signature with one lifetime on that argument does.

A payload construction that publishes dynamic text (`dependentTextPublication`
on its `PayloadConstruct`) is staged like a borrowed-field construction. Its
own read-only `Stored` loan names the text argument's owner and designates
the payload symbol, with no variant condition.
- `dependentTextPayloadPublication` admits it in the variant-table check.
  The result value has the enum's traits as a dependent value has them, and
  it carries no complete dependency set.
- A non-consuming switch's by-value binding of that payload carries the
  subject's own MIR loan when that is an active `Stored` group: after the
  binding's `Initialize` lowering records the binding as its carrier, so a
  local copied from the binding retains the owner as a copy of a published
  field read does.

Phase 2b extends designations to paths (`TextFieldPath`): a constructor may
publish at `[field, payload]`, a text payload of one of its payload-enum
fields.
- `initializerTextInputs` reads a payload-enum field initializer whose
  argument is a `PayloadConstruct`: each text operand's sources are
  requirements, and a formal that alone fills one payload is a published input
  at that path. The input is not exclusive when the body reads `this` or that
  field back (`readsPlace`). The initializer's own payload construction is
  then accounted by the initializer (`fieldInitializerValue`). `publishesText` and `dependentTextFieldFormal` match
  the call's loan path against it, and `directTextPath` checks the path's
  types.
- `dependentDesignationPath` finds a carrier's designation within an operand:
  from the carrier binding, from a field projection of it that prefixes the
  path (`switch (line.word)`), or from the producing construction.
- A loan that a call returning a reference to text produced is not a whole
  use of the formal it is rooted at, and neither is the receiver it borrows
  for that call: readers resolve the text through `returnSources`, so a
  method composing another accessor's reference relays what it relays.

Phase 2c adds re-rooting constructions and dependent returns:
- A construction that re-roots a class argument's text field has one
  `borrowFields` mapping with one `sourceFields` entry. The verifier's
  `dependentTextPublication` admits it when `dependentTextFieldRelay`, read
  from the constructor's initializers, maps that parameter's field to exactly
  the mapping's `resultFields`. `dependentDesignationPath`
  follows a value that a Move or Load produced, so a moved dependent argument
  is checked too; before 0.468.0 it skipped the relay check.
- A consuming receiver is a contract formal (`readOnlyContractFormal`). A
  consuming call whose result is a text field result of its receiver is
  exempt from the consuming-call borrow rule.
- `dependentTextReturnSummary` admits a function flagged
  `dependentTextReturn`: one Argument mapping over a read-only reference
  parameter, with no source fields, at a direct text path, or at a payload of
  an enum result. It replaces the complete-layout check for that summary. A
  return that is a Construct or Call without a loan and without publication
  is an ownerless alternative. Clearing the flag or the path fails
  verification.
- HIR gives a publishing contextual construction dependent traits, and its
  verifier requires the construction and its value node to agree. A by-value
  payload binding with borrowed state carries the subject's active `Stored`
  loan in MIR (`bindingLoans`).

Phase 3 verifies nested paths:
- `directTextPath` walks class fields and payload-enum payloads to text at
  any depth. `TextContracts` records a nested text class formal stored whole
  (relay key `(parameter, 0)`) or a class field of one, read directly or
  through an accessor whose every return moves that receiver field
  (`classFieldSource`). The verifier's `dependentTextRelayPath` accepts a
  designated path through either.
- A call publishing a dependent class argument that its callee returns whole
  (`dependentTextCallPublication`) nests the path under the published field.
- `classReferenceRelay` derives the receiver payload that a reference to a
  nested text class designates, through payload reference bindings and
  composed accessors. Text read under such a call's result resolves to the
  origin's prefix (`classReferenceSources`).
- A reference to text that an accessor returned (a `CallResult` loan whose
  operand is `string_view&` or `c_string&`) designates no path:
  `dependentDesignationPath` would otherwise read the path of the accessor's
  owner, the loan's source, and check it against the view. A view has no
  fields to relay; its owner is the result loan's stored dependency, which
  the carrier-shell rules verify.

A text field result (`textFieldResult`: one `returnBorrowFields` mapping of an
Argument or Receiver origin to one source field, no result fields) carries the
dependency the caller's value holds in that field:
- In the callee no loan derives the result from the origin. Lowering seeds no
  return-origin loan on a by-value formal; a reference formal keeps its
  ordinary entry loan, ended at the return. A return is the exact stored-field
  load, another field result's call, or a by-value text relay of the field
  such as `relay(label.text)`.
- A by-value text call relaying a formal's or the receiver's text field
  (`L-OWN-02`) keeps its result loan on that field place, never on the whole
  referent the formal's entry loan names (`formalTextFieldPlace`), so the
  relay is a use of that one field, and its
  return publishes exactly the declared source field. Program verification
  admits a call-result loan that names a text field of the selected argument
  source for a by-value text result.
- Lowering creates a result loan only when the origin's retained `Stored` loan
  designates the field. A call without one is valid when its origin holds no
  dependency at that field, or is a formal or the receiver of the enclosing
  function.
- A temporary origin is an SSA argument, not a place, so lowering takes its
  loan from `loanForValue`: the `Stored` loan its publishing construction
  produced, the loan `borrowOriginPlace` already selected for the mapping.
  That loan has no carrier and ends with the full expression; the result's
  own loan names the owner.
- A dependent temporary may be the receiver of a text field result. The
  temporary-receiver check admits that target over a publishing construction
  or call in place of an ephemeral-borrow result.

A fresh scalar text value can borrow a shared reference to a text owner
of the same type. For example, `assume_string_view` can use a view binding
as its lifetime witness. The staged read borrow must identify that exact
binding and the new loan must retain its independently verified stored
owner. A by-value text argument still follows the separate copy relay proof.

A function's `publishedTextFields` (phase 2a) are formals its returned fresh
value holds in a direct text field. Semantics declares them, and the HIR
cross-check compares them with the semantic relay proof
(`HIR text relay contract differs from its exact semantic signature and
proof`); since L-OWN-02 phase 4 that check compares only the published
relays, and MIR no longer re-derives them. A call semantics marks
`provisionalTextRelays` (recursion) relays nothing.
The verifier admits a publishing call's borrow facts against its target's
`publishedTextFields` (`dependentTextCallPublication`), as it admits a
publishing construction against its constructor.

A call with this independently proved text publication may also borrow an
unrelated temporary argument. Its contextual result borrows the publication's
designated argument, not that temporary. The temporary-argument result check
therefore admits `dependentTextCallPublication` only when its source argument
differs from the temporary's input index. The declared publication, exact
source mapping, stored result dependency, call-scoped loan, and full-expression
drop obligations remain independently verified.

For a static source call with no result loan, concrete carrier flow can
also prove that a fresh record holds no owner when its published text
comes from ownerless by-value views. Each reference input must be a
read-only temporary borrowed for this call alone, with no stored borrow
and a borrow-free referent. All other inputs must have known empty
dependencies. Each result field must either be borrow-free or a direct
text field mapped to a view parameter by the publication contract.
This does not establish the callee's store effects. For example,
`std::regex_search("ab", std::regex("^b"), 1)` keeps the literal and
owns its match metadata. A dynamic subject still requires its own loan.

A derived value carries its base constructor's receiver stores. MIR propagates
their inputs through construction and forwarding calls, including inherited
text fields. For a single view field sharing a named region with one
read-only reference parameter, semantics publishes that parameter as the
constructor's supplier. MIR checks the receiver store against its formal
binding and tracks the caller's loan through the resulting value. Forwarded
in-place packs still require an explicit destination owner and a checked
transfer.

`dependentDesignationPath` and the relay-result check read carrier lists.
The separate check that derived publication-holding bindings
(`verifyDependentTextCarriers`) is retired (L-OWN-02 phase 4): each binding
holding a published owner's text is checked by the borrow check through its
loans.

Plain and fallible reference returns share the exact runtime-alias selection
for a reference parameter's entry loan. If a local alias stores an accessor's
different address, the Return operand names that alias's dereference place,
not the entry parameter's address. Verification follows its unique dominating
reference initialization, including a checked reference extraction from a
fallible carrier whose external owner matches the parameter. Matching types or
carrier membership alone do not establish the address. Parameter publication
of a referent cannot fall back to the weaker complete-carrier transfer rule;
forwarding an entire carrier still preserves its existing runtime value.
The initializer may receive that exact address through a chain of ordinary
call-result loans, as in a recursive tree search. Verification walks every
strictly older parent back to the same parameter authority. Each intermediate
result must preserve its source, stored dependency and access, and cannot add a
selection, condition, owner dependency, lifecycle obligation or two-phase
reservation.
Direct field addresses use the same proof, including fields reached through a
previously initialized reference alias. Each alias initialization must dominate
its consumer; its declared reference referent is checked separately from any
subsequent field's type. Stable field-only paths preserve the exact formal and
field identities without admitting raw or opaque paths. The final runtime place
also retains the return expression's source-value identity: another same-typed
alias of the same protected owner cannot replace the selected address merely
because it would have a valid lifetime.
The MIR verifier and backend admission share this publication query, including
the dominating initializer chain and immediate entry-loan retirement; the
backend cannot accept a weaker carrier-membership approximation of that proof.

Checked reference extraction verifies the external owner through either a
named carrier or its fresh SSA producer, following explicit copy/move
transport. A cleanup-free fresh carrier can use its native SSA representation;
the checked extraction publishes its pointer into the CallResult loan. Scalar
and nominal observations read that pointer rather than an unassigned parallel
SSA object. Wrong-state failure still precedes any referent access, with normal
Invoke and deterministic cleanup. No referent is copied or consumed by these
reference publications.

Version 50 adds a bounded two-phase mutable loan for source-defined plain
subscript and dereference stores rooted in a local, parameter, receiver, or
existing loan. The target call produces a non-escaping `CallResult` loan in the
reserved state and preserves target-first defined-failure control flow.
Read-only right-operand loans may coexist with that reservation; writes, raw-
memory effects, synchronization, and use through the reserved loan are
rejected. One explicit `ActivateBorrow` instruction requires all overlapping
loans to have ended, suspends the mutable parent, and must be followed
immediately by the one `Assign` through that loan. When the right operand
completes to an owned value without borrowed state, lowering ends its
remaining transient `CallResult` loans, child first, immediately before that
activation, except a loan the committed operand still reads through. A class
copied out of the target container into an argument, receiver or constructor
(`values[i] = keep(values[i])`) therefore no longer keeps its read loan live
to the full-expression endpoint. Failure cleanup may end the
reservation without activation. Symbol-rooted targets retain the ordinary
exclusive loan because body-local MIR cannot prove that an intervening call
does not mutate the same global. The C++ representation consumes the verified
schedule and erases activation as a no-op; it does not reconstruct evaluation
order or loan state from source syntax.

Nested plain stores retain one terminal two-phase loan. Loan-flow verification
derives its reservation group from the exact unretained mutable `CallResult`
parent chain; it never infers a group from public container names. Intermediate
loans enter the reserved flow state together, leaving a lexical mutable parent
active. Terminal activation checks the entire group, suspends its ancestors,
and must still be followed immediately by the terminal assignment. An
unactivated failure restores the original exclusive ancestry before ordinary
child-first cleanup. A live sibling, retained carrier, escape, stored
dependency or ambiguous authority prevents this conversion. Every origin and
exact physical referent remains represented by the existing loan records.
Eligibility follows that ancestry to its canonical root; a global cannot gain
reservation access merely by being hidden behind an intermediate loan place.

HIR preserves a separately selected dereference/subscript projection operator
even when the mutation itself is built-in scalar arithmetic. MIR stages that
accessor result as one loan-rooted place and uses the ordinary ordered
load/arithmetic/conversion/assign schedule. The propagation of the target call
belongs to the call; it does not force the scalar update back into an opaque
compound helper or make a backend manufacture the target from syntax.

Checked fixed-array reference formation retains its semantic bounds origin on
the `Borrow` itself, not on an omitted scalar load or an eventual return. It
has an exact `Invoke` and failure record before reference publication. A failed
producer retires its provisional loan before receiver ancestry and callee
locals drain; successful reference return publishes the already-checked
pointer. The backend uses the existing typed-place bound-status operation and
the same success/failure routing as checked address formation. It does not
call a terminal aborting array helper to perform an unproven reference return.
Scalar and class referents use the same rule, preserving `GTI-R0007`, status
70 and deterministic cleanup in the caller as well as the accessor.

A fixed-array projection used as a later index's base completes its bounds
check before that next index is evaluated. Place-dependency lowering uses an
ordinary typed `Compute/AddressOf` stage with the prefix's exact semantic
failure origin and `Invoke`; it does not load or copy the selected subarray.
The synthetic pointer has a distinct SSA identity and never replaces the
source index's value identity. This applies through grouping, comma and field
projections to reads, writes, reference binding and explicit address formation.
The eventual access retains its own check; an earlier prefix failure prevents
all later index side effects and reports the prefix's source location.
Element receivers and direct reference/copy arguments also finish their terminal
selection before invocation or later arguments. Their address-only transport
must not erase the bounds check merely because no scalar load is emitted.
The constant evaluator validates an unused safe checked-address projection
against its existing constant aggregate place. It publishes no pointer and
does not admit used or raw-memory addresses into the constant profile.

Because the entry loan is self-sourced at the carrier binding — MIR cannot
name the caller's owner storage — its canonical protected place collides with
the carrier object itself. Verification therefore exempts whole-carrier
accesses from that collision in both access modes: reading the carrier as a
receiver (`first != last` on a by-value mut cursor parameter), mutating it,
and moving it are all independent of the protected referent, exactly as they
are for a local carrier whose loan protects the distinct owner binding. A
projection that still carries borrowed state receives no exemption, so a read
or write of the stored reference field outside the loan, and any reseat of
it, still conflict. Accesses through the stored reference resolve through the
loan itself and follow the ordinary reborrow rules.

The C++ representation snapshot keeps `copyConstructible` distinct from
`copyable`. The former permits initialization of a fresh lifetime slot from a
copy and is sufficient for read-only forward-iterator carriers. The latter
also requires copy assignment and is used only when an already initialized
destination may be replaced. Backends consume these verified lifecycle facts;
they do not decide whether a stored dependency may be duplicated or reseated.

`deriveMirDefinedFailureEffects` starts every function, constructor, and
destructor conservatively at `true`. Its function component retains version
20's source-defined, closed, acyclic scalar-CFG/static-call proof and also
recognizes the exact `class-default-cleanup-v1` construction and normal-cleanup
schedule. The proof additionally admits passive string-view parameters,
places, values, literals, and call operands, including `float` and `double` (a
trivially droppable passive value cannot raise), admits reference parameters
together with terminal passive field loads through their dereference carriers
(reading through a compile-proven borrow cannot raise, exactly like a
read-only receiver's passive field load), accepts a C-linkage or
runtime-binding call target by its
`FailurePropagationKind::None` language contract instead of recursing into
a body that does not exist, and accepts the six wrapping/saturating
integer-arithmetic intrinsic calls, which carry no failure channel.
Ahead of that operation-by-operation proof, a structural proof covers any
source GTI function that is not virtual, external or a program entry.
Verified MIR records every defined-failure source on the instruction that can
raise it and routes it through an explicit failure edge, so a body is
failure-free when nothing reachable from its entry over ordinary and
Invoke-success edges carries a failure source, other than an exact static call
to a target the same derivation proves failure-free. The body's parameter,
receiver and result types and its other operations do not matter. A live block
entered with a failure parameter or an active failure, and a terminator that
propagates, contains, exits or terminates on failure, keep the body
conservative. A call to a body still being proved is not admitted, so
recursion stays conservative. A proved call's failure route cannot execute;
the next lowering round lowers the call with `FailurePropagationKind::None`
and no Invoke edge.
Optimizer-produced literals remain classified by their retained source
operation, so folding cannot silently strengthen this effect summary. Its
destructor component can prove `false` for bounded source bodies
over the admitted scalar/class operations. A second closed proof admits exact
source constructors whose base-free passive-scalar class has one verified
initializer stage per declared field, their matching source destructors, and
free-function graphs over those scalar/class values. Both proofs admit a
`Move` of a trivially dropped, borrow-free passive value, such as
`int32_t y = std::move(x);` or a constructor initializer `tag(std::move(tag))`:
it carries no lifecycle event and no failure origin, its operand moves a place
the proof already admits, and it copies the value while leaving that place
unavailable, exactly as failure-free as a `Load`. Lowering records the move's
HIR ownership event again on the records that consume that HIR value, such as
its call input and full-expression boundary; the function proof admits such a
record only when its event equals the event of the exact `Move` it repeats.
The constructor proof admits a moved formal's owned-parameter initializer
when that formal's type is passive. A class move still needs its lifecycle
events, and a real failure source beside a move keeps the body conservative.
Its passive values are program-aware (RT-12): scalars, integral enums, fixed
arrays of passive values, payload enums whose every alternative payload is
passive and needs no active cleanup, and records with generated special
members, no destructor, no borrowed state and only passive fields. A
constructor whose class holds only such fields may take such formals, build
an enum constant or a payload construction whose operands match the selected
alternative, keep passive drop obligations (no destructor, no active cleanup,
no active child), move a passive input into its prepared call slot, and make
a consuming (`Once`) call of an already proved non-virtual member of a
passive record whose receiver is that slot, provided the call retires exactly
the slot's obligation. So `Slot(int32_t n) : state(state_t::ready(n))`, the
prelude's `expected(T value)`, `expected()` and
`expected(unexpected_value<E>)` for passive `T` and `E`, and
`unexpected_value<E>(E)` for an integral enum `E` are failure-free, and the
structural function proof then lifts result builders over them, such as
`expected<int32_t, E>`, `expected<void, int32_t>` and
`expected<Record, int32_t>` returns. A payload whose alternative needs active
cleanup, a checked operation, a non-consuming or lifecycle-free receiver call,
or a borrowed or actively cleaned value keeps the constructor conservative.
This is only the defined-
failure dimension by itself. Every function, constructor, or destructor whose
definition provenance is a declaration (and every runtime-bound function) is
verified as an exact bodyless skeleton: one empty reachable entry block ending
in `Return` for `void`, or `Unreachable` for non-`void`, with only its exact
formal-parameter places admitted. This prevents declaration provenance from
masking an executable MIR schedule. A final concrete source pack retains one
grouped parameter place even when its function signature has several (or zero)
concrete elements. Bodyless verification checks the exact ordered element roles
against that signature and rejects symbolic, nested, or non-final pack places.
General body admission and failure-form
selection consume these proofs together with the body's verified operation and
cleanup schedule.
`deriveMirScalarDefinedFailureEffects` is the legacy function-only accessor for
version 20's vector. Bodyless declarations, runtime bindings,
recursive cycles, unsupported signatures or operations, and open call targets
therefore remain `true` in the applicable vector. Program verification
independently recomputes the proof and rejects an unproved `false` claim while
permitting a conservative `true` claim. Lowering requires exact agreement. It derives the
three-kind summary in callee-first order and compares the stored bits with
an independent derivation over the finished program.
An exact static GTI call to a proved-failure-free target carries
`FailurePropagationKind::None`; a static GTI call to a target that remains
failure-capable carries `DirectCall`.
Verification rejects either direction of propagation drift for the recorded
target summary. C-linkage and intrinsic calls remain `None`, while virtual
dispatch retains its distinct `VirtualCall` channel.

This semantic effect proof is intentionally independent of C++ representation.
For example, a concrete internal, constrained, or `constexpr` source body can
validly summarize false regardless of whether its native representation uses a
template specialization, internal symbol, or ordinary definition.

Version 19 made `Compute/Literal` origin explicit: directly lowered
instructions carry `source` provenance, while an optimizer-created literal
carries an `identity-fold` source value. Verification requires that value to
strictly dominate the rewrite and trace through same-typed MIR identities to
the exact literal, so a backend can consume the optimized value without
consulting the legacy HIR replacement table.
`verifyMirOptimizationCoherence(source, optimized)` is the structural authority
gate between that canonical pre-optimization program and production MIR. Its
original version-19 gate admitted only an in-place identity fold. The current
gate independently replays typed records for local/SCCP constants, branches,
scalar promotion, safety discharges, exact receiver dispatch, dead computations
and unreachable blocks, repairs the derived indexes, and exact-compares the
whole program. Arbitrary CFG, target, lifecycle, layout or header mutation is
still unauthorized. This comparison is structural rather than based on
`MirPrinter`, whose deterministic diagnostic format intentionally does not
encode every snapshot-local identity or declaration field.

Version 18 added caller-owned `PreparedParameter` obligations for eligible
class-value inputs to ordinary calls. Class copy inputs initialize their stage,
class move inputs reparent the exact source obligation when one exists, and the
final `Call` transfers each stage exactly once when the callee begins. The same
schedule now admits a direct active-cleanup payload enum for the bounded
ordinary callable family. Enum copy inputs initialize their stage only when
the folded traits permit it; move inputs reparent a named value obligation,
while a fresh variant reparents or transfers its value-rooted obligation
directly. Parameter entry owns one lexical enum obligation, and an enum return
has one initially inactive value-rooted drop that only the paired `Invoke`
success edge activates. When an ordinary constructor consumes that result as
an enum field initializer, the same exact slot and success activation precede
the field's `Initialize`/`Reparent` into its construction-rollback obligation.
The callee failure edge leaves the field unpublished; a later initializer
failure drops the successfully published field. The backend uses this existing
schedule for constructed variants, moved parameters, and helper results,
requiring failure-free generated relocation rather than enum assignment.
Version 18 also added
normal-success lifecycle events for one bounded cleanup-owning ordinary-call
result shape, leaving that result uninitialized on the failure edge. The same
schema now supports an exact local scalar argument detector or un-sited static
direct-call propagation after one or more prepared stages without adding
duplicate failure or cleanup metadata. It also represents an exact
cleanup-owning class producer handed directly to a by-value call: successful
production initializes the source drop, the adjacent `CallInput` reparents
that identity into its matching prepared drop, and the `Call` transfers it
out. Verification and backend admission require one consumer,
matching types and drop descriptors, exact success/failure edges, and no
additional place or loan use. Earlier prepared payloads survive later argument
evaluation, with their exact cleanup recorded on each later failure edge;
preparation does not imply immediate invocation. Fresh closure arguments likewise
reparent their value-root lifetime into prepared storage. Their unprojected root
may be lifetime metadata, but cannot create an additional executable alias or
replace the source-to-prepared ownership transition. Version 17 added bounded
`Invoke`/`PropagateFailure` control flow, body-local
fixed failure-record parameters, and deterministic failure cleanup for
eligible full-expression-root scalar operations in function and lambda bodies.
Version 16 added the immutable failure artifact descriptor, exact one-based
detector-site mappings, function-instance declaration identity, and an explicit
`PackFold` operation with ordered exact element-call metadata. Version 15 added
exact local defined-failure origin
sets, snapshot-local source anchors, and call-like propagation channels. It
also extended the ordered-input
schedule to a concretely resolved class `operator()` receiver, using a
`MoveValue` checkpoint for an explicitly moved receiver or exact
trailing-`&&` target. Version 14 added
exact synchronization operation identity and atomic order metadata to call
instructions. It retained version 13's exact ordered-input
schedule for concrete ordinary constructor invocations with supported
arguments. A scheduled constructor has
one exact constructor target, no receiver, source-ordered argument checkpoints,
and a final `Construct` that consumes only those one-use prepared values.
A reordered designated construction marks prepared stages with a one-based
`designatedOrdinal`. The verifier checks a complete evaluation sequence
independently of parameter indices and checks rollback against that sequence.
The final operands retain field order. Staged package format GTI-STAGED-MIR-3
carries the new ordering data and rejects older records.

Version 12 added exact global/static borrow-origin places to function summaries
and call instructions. Version 11 added exact class-copy and class-move
parameter checkpoints to the
ordered ordinary-call stage. A copy checkpoint retains the source place; a
move checkpoint retains the already materialized value and transfers any exact
active temporary obligation at that checkpoint rather than at the final call.
It retains version 10's explicit call-input roles and materialization order,
including exact owned-callable
return/field transport, complete declared-field metadata, and constructor
parameter-to-field move evidence introduced alongside that stage. It retains
version 8's ordered closure capture operands, copy/move modes, exact environment
symbols and capture-place projections and version 7's consuming
callable capabilities and full concrete semantic type on lambda-instance
records, so deterministic output exposes enclosing generic identity as well as
physical closure shape. It also retains the version-6 exact
read/mutable invocation requirements, selected and call-site capabilities,
and concrete function receiver mutability; the version-5 explicit callable
boundaries; and the version-4 body-local full-expression identities, exact
ordered cleanup membership, standalone boundary markers, and active-cleanup
metadata.

Within one body-verification invocation, cleanup-spine checks share a
precomputed predecessor-block index. The CFG is already shape-validated and
immutable during that invocation. Repeated edges from one source block count
as one predecessor, while any second source block, including an unreachable
one, still prevents a unique cleanup spine. The exact Invoke success edge,
active failure identity, reverse drop order and boundary-marker checks remain
unchanged; this index avoids whole-body rescans at each fallible cleanup step.

A `MirBody` owns:

- basic blocks with `goto`, branch, switch, return, unreachable, exit, invoke,
  failure propagation/containment, or cleanup-failure termination terminators;
- one concrete `PlaceDomain` copied from HIR;
- typed values with one defining instruction and indexed uses;
- places rooted in bindings, symbols, `this`, temporaries, values, or loans,
  with field/index/dereference projections and, where semantics supplied one,
  the corresponding value-owned `PlaceKey`;
- a field projection from a class-valued SSA temporary is rooted in that
  producer value, never in the projected load result. The producer dominates
  the place-root use and the following `Load`, so verification cannot admit a
  self-use-before-definition cycle. Place formation materializes the producer
  first: a call, construction, direct initializer, propagation, conditional,
  or a `Move` out of a place. `std::move(a).x` therefore moves `a` into a
  temporary (leaving `a` moved-from) and reads the field of that temporary;
  an owning class arms the temporary's full-expression obligation with the
  Move's lifecycle event. A built-in class assignment is the producer of its
  own value: an explicit copy `Load` of the committed destination placed
  directly after the `Assign`, before any later operand runs and before a
  selected accessor's store loan ends, while the `Assign`'s own result stays
  expression bookkeeping. `(p = q).x` therefore reads that copy, which a later
  write of `p` in the same full-expression cannot change. Only a copyable
  class without borrowed state or active cleanup has such a copy; lowering
  refuses a projection of any other assignment result rather than aliasing the
  destination. The copy `Load` records its own `Read` of the destination. The
  whole result is the same copy: an initialization, return or constructor field
  initializer consumes the `Load` (a constructor initializer, which reads its
  arguments after evaluating them all, takes the copy at the commit). When HIR
  planned a value obligation for the result, as for a temporary method receiver,
  the copy initializes a hidden temporary that carries the obligation, as a
  value conditional's join does, and the result moves out of it. A by-value
  argument, which HIR stages as `CopyValue`, copies a place carrying the
  destination's key directly after the `Assign` instead;
- explicit initialize, assign, modify, move, borrow, call, construct, drop, and
  end-borrow instructions, plus carried read/move/reinitialize ownership events;
- for the bounded ordinary-invocation slices, one non-removable,
  non-reorderable `CallInput` checkpoint per receiver and argument. Each
  checkpoint retains the source HIR value, call-site identity, receiver or
  exact argument-index role, selected parameter type, and value/class-copy/
  class-move/read-borrow/mutable-borrow/read-temporary-borrow mode. Argument
  checkpoints additionally
  retain whether the value came from an omitted source default; verification
  requires those markers to form one trailing parameter suffix. For an
  ordinary `Call`, a
  class-copy checkpoint initializes one exact caller-owned prepared-parameter
  place and a class-move checkpoint reparents the exact materialized source
  obligation into such a place, or initializes it when the type has trivial
  cleanup. The prepared owner remains active until the final invocation transfers
  it exactly once. When fixed-array place selection has already completed at
  an exact checked `AddressOf` preflight, the following copy/borrow checkpoint
  does not duplicate that selection's local failure metadata. The preflight
  retains the source HIR identity, exact place, bounds origin and assigned
  failure site, and its successful `Invoke` edge precedes publication. Other
  origin and propagation families remain on the operation that owns them.
  Temporary argument loans end in reverse staging order on both invocation
  successors. A terminal call still publishes that epilogue before sealing its
  normal successor as `Unreachable`; no-return control flow does not erase
  full-expression borrow or failure-cleanup obligations.
  Scheduled ordinary constructors use this same path:
  written, defaulted, and pack-expanded inputs retain prepared-parameter
  places across later argument evaluation and transfer at `Construct`, not at
  the input checkpoint. Failure while preparing a later argument drains earlier
  prepared owners in reverse order; constructor-body failure owns the handed-off
  parameters and partially initialized fields. Copy/move special-member
  construction retains its separate exact source-place path. Every checkpoint's
  single result has exactly one executable use by the matching `Call` or
  `Construct`, so the invocation consumes only prepared inputs rather than
  reevaluating a source operand. The sole zero-use exception is an interrupted
  invocation: every remaining normal CFG path must reach an explicit terminal
  call before the full-expression boundary. A bare unreachable edge, a cycle,
  or a later statement's terminal call is not evidence. Failure-edge loan and
  drop checks still apply independently; an abandoned prepared owner is never
  transferred to a nonexistent callee;
- expanded constructor arguments retain the concrete selected parameter type.
  An exact read-only reference parameter borrows the projected pack element
  instead of inheriting its source pack's by-value copy/move role. Verify
  constructor packs and field initialization separately when affected.
- each mutable-reference element of a concrete formal pack has one
  `Parameter` entry loan over its exact `PackElement` place. The carrier binding
  remains immutable, while the loan grants mutable access to the caller's
  referent. Forwarding stages the exact loan, not a borrow of the whole pack.
  Verification checks per-element coverage, access, non-escape and source
  identity; normal and failure exits retire the entry capabilities;
- each borrowed class element of a concrete formal pack has a `StoredValue`
  entry loan over its exact `PackElement` place, with all resolved field paths
  and access modes. Projecting its referents appends the ordinary field and
  dereference projections to that element, not to the whole pack. Forwarding
  reuses the canonical element place and its loan; copying stages an independent
  carrier while moving consumes only the carrier shell. Whole-program checks
  independently replay field paths and reject missing or substituted origins;
- a read-only supplying lane `Carrier&` of a concrete formal pack has no
  semantic entry loan; MIR derives one from the lane's type. Its `Parameter`
  shell entry retains an abstract `Stored` entry over the same `PackElement`
  place naming the carrier's sole stored reference path, as a fixed reference
  formal's semantic entries do. A forwarded lane's call result is a child of
  that lane's shell and keeps its stored dependency; verification matches
  shell, dependency and lane by element, never by the whole pack binding;
- typed lexical/value drop obligations and per-instruction initialize, move,
  reparent, replace, transfer-out, and drop lifecycle events;
- resolved call targets, static/virtual dispatch, constructor targets,
  intrinsic identity, C linkage, and external symbols;
- ordinary member calls retain a receiver exactly when their selected target
  is nonstatic. Whole-program verification checks its typed value or place,
  staged access mode, and exact owner/base relation; a same-signature method
  on an unrelated class is not a valid substitute. Verified exact-interface
  receiver presentations retain their existing dispatch proof, while raw
  member access retains its explicit unsafe pointer contract. Owning argument
  transfer is separate from the receiver borrow;
- source function, constructor and lambda by-value formal roots retain their
  exact flattened parameter roles and concrete copy/move facts. Verification
  resolves nominal facts from the class/enum/lambda catalog and follows inline
  aggregate alternatives rather than trusting independently editable binding
  flags; references and pack roots preserve their separate carrier contracts;
- concrete aggregate trait queries give a unique owning handle only its exact
  pointee's transfer/share policy, without inheriting the pointee's copy, move,
  drop or borrowed-state traits. Pack and scoped-task
  verification consume those same published nominal facts;
- ordinary staged calls for a concrete bounded call fold, with exact
  `PackElement` places. Reference elements preserve their declared access;
  mutable calls use the element's ordinary entry loan and read-only reborrows
  cannot strengthen that capability. HIR retains the source fold and selected
  expansion; executable MIR contains no `MirOperation::PackFold`. Earlier
  expression-inventory descriptions of that operation are historical, not a
  second execution path. An empty expansion emits no input evaluation or call;
- exact defined-failure identity on checked instructions. Each local detector
  origin retains a sorted unique outcome set and a snapshot-local
  `SourceUnitId` plus line/offset anchor and has one parallel artifact-local
  `FailureSiteId`. `MirProgram` owns the immutable canonical descriptor, source
  mapping, origin assignments, and SHA-256 artifact identity. Direct, virtual,
  constructor, callable, and managed task-join propagation are separate
  channels and never copy a callee's possible category set. The verifier
  rejects invalid vocabulary, anchors, duplicates, instruction placement, or
  propagation that disagrees with the exact target and dispatch. For scalar
  `Compute`, it also independently derives the checked fixed-width-integer
  contract for `Add`, `Subtract`, `Multiply`, `Divide`, `Remainder`,
  `ShiftLeft`, `ShiftRight`, `Negate`, and integer-to-integer `Convert` from the
  operation and operand/result domains. The represented local origin must have
  exactly that canonical outcome set and one matching artifact assignment/site;
  an eligible detector must name exactly one producer record and preserve it
  through its `Invoke`, failure parameter, and `PropagateFailure` endpoint;
- one bounded failure-control-flow family for every eligible failure-capable
  scalar `Compute`, `Load`, or `Call` in a full-expression root or nested value
  position, including an exact scalar selected as an indexed ordinary-call
  argument after at least one earlier owning parameter has been prepared. The
  nested operation is either a local `Compute`/`Load` detector or a static
  direct `Call` propagation with no local site, nested owning-parameter
  transfer, or active-drop result.
  Every eligible operation has no destination, loan, state-changing ownership
  event, reference result, or active-drop result and occurs in a
  failure-control-flow body. The operation is the final instruction in an
  `Invoke` block. Its normal
  successor has no failure state; its dedicated failure successor receives one
  body-local `MirFailureRecord` parameter, ends active loans, destroys active
  full-expression temporaries, prepared caller-owned parameters, and lexical
  owners in reverse construction order, and terminates with `PropagateFailure`
  carrying the same record ID.
  The record points back to the exact detector/propagating instruction, so a
  local origin retains its artifact site and a call propagation edge cannot
  re-site the callee record;
- exact backend-independent synchronization records on resolved calls. The
  verifier accepts thread spawn/join and mutex lock/unlock without an atomic
  order; requires a legal operation-specific order for atomic load, store, and
  read-modify-write; and requires a legal success/failure order pair for
  compare-exchange. Release loads, acquire stores, release/acquire-release
  failure orders, and a failure order stronger than success are rejected.
  Synchronization metadata on a non-call instruction is invalid;
- one `MirOperation::FunctionItem` for each selected GTI function item. The
  result type carries the nominal `FunctionId` and exact signature, and
  `functionTarget` carries the concrete MIR function instance. It has no
  operands, place, ownership event, capture environment, or failure behavior.
  Verification requires the target to exist, have GTI linkage and a body, be
  namespace-owned rather than class-owned, and exactly match the nominal ID,
  result, and parameter rows. A missing target or forged identity/signature/
  owner is invalid before optimization or backend entry;
  passive value stages preserve the exact item type and need no prepared drop.
  A fresh item crossing an owned boundary retains its single-use producer and
  consumer checks. A namespace call cannot carry a method receiver. Any effects
  of producing the item are evaluated before the call's arguments in MIR;
- one ordered `MirThreadTaskAdapter` for every HIR thread-task adapter. The row
  retains the task type, HIR spawn value, exact MIR spawning body/instruction,
  exactly one concrete function or lambda entry, its selected receiver
  capability, outer `Once` invocation, worker-failure catch, and native-
  exception firewall. Program verification requires a one-to-one HIR/MIR
  inventory, an entry whose type/signature/body match that row, and an exact
  `ThreadSpawn` instruction/synchronization pair; duplicate, reordered,
  retargeted, unrooted, capability-forged, or non-firewalled rows are invalid.
  A function-item task additionally requires its spawning operand to be the
  exact `FunctionItem` target carried by the adapter;
- exact confined invocation and confined/owned argument-boundary records. The
  verifier permits this metadata only on calls; requires descriptors to be
  ordered, unique, within the call's operand list, and identical to the
  concrete target contract; and requires a confined invocation boundary if
  and only if the receiver traces to the matching enclosing callable-parameter
  binding. An argument carrying owned transport must be the exact moved
  parameter operand. An exact-return transport may coexist with a confined
  boundary only when the parameter has repeatable signatures and no forwarding
  edges. A fresh borrowing closure passed to such a parameter (`std::for_each`
  returning its visitor) carries its capture group out under the call's own
  result loan: the result must be that closure type, borrowed by value from
  exactly that argument, as the callee's return borrow summary states. An owned
  parameter returned by value leaves the same way, whether its transport is
  exact-return or an owned value: owned-value transport may carry borrowed
  state only when that return summary names the parameter, and a mutable owned
  parameter may use exact-return transport. The callee must either return that exact moved binding as a single-use
  result transferred out of local cleanup, or return the exact owner
  construction whose declared field and constructor initializer prove the
  corresponding parameter-to-field move. Direct result/field materialization
  is distinguished from a local temporary that requires an explicit
  transfer-out event. Class records retain all declared fields so this proof
  is not inferred from the lexical-drop subset;
- read-, mut-, or once-callable invocation on each concrete callable call,
  plus the required and selected capability for each exact generic signature.
  Mutable invocation requires an exclusive or owned receiver. Once invocation
  requires the receiver value to trace to an exact MIR `Move` carrying the
  matching available-to-moved ownership event. Every SSA value in that move
  and optional identity chain has exactly one executable use, ending at the
  verified call receiver or forwarding operand. An owning move may additionally
  have one exact Value-rooted full-expression cleanup place with one matching
  obligation; that root is not another invocation. Pack-expanded calls use a
  `MoveValue` receiver stage for an owned moved lambda and retain that same
  obligation; the stage does not create a prepared parameter. A cleanup-free
  closure instead retains a plain value stage after its source-consuming Move.
  One move proof cannot authorize two consuming calls. Program verification
  checks the required capability against
  formal parameter access, binds the selected capability and full
  parameter/result signature to an exact lambda or `operator()` target, and
  validates each forwarding target, parameter index, concrete call edge,
  operand provenance, and consuming move back to the recorded source
  callable-parameter binding. Source move-state CFG analysis remains
  authoritative for path cardinality;
- the program-entry kind and exact concrete startup-append target for the owned
  command-line argument form;
- the compiler-generated `MirHostedStartupPlan` and `HostedStartup/<entry>`
  body. Their exact `main` anchor and, for the owned-arguments entry form, two
  adapter-local origins lower from HIR rather than being synthesized by a
  backend. The dense operation inventory orders program initialization,
  source-entry parameter transfer, and the exact vector/string constructor and
  append calls while preserving those callees' allocation records; no local
  `allocation_failure/hosted_arguments` origin is produced. MIR now owns this
  hosted schedule and provenance, including the Stage-E terminal containment
  and cleanup-failure control flow: every failure-capable startup stage routes
  one contained failure record through `RouteOperationFailure`, reverse
  `DropFailureCleanup`, `EndFailureCleanup`, and `ContainFailure`, and a
  failure-capable destructor adds `RouteCleanupFailure` plus
  `TerminateCleanupFailure`. Production backend emission consumes this verified
  schedule, including admitted partial-construction rollback. New unsupported
  startup shapes must extend its construction and containment proof, not an
  older source-tree execution path. The argument loop uses ordinary `Load`,
  `Compute(Add)` and `Assign` instructions rather than a fused `Modify`.
  `ComputeNextArgumentIndex` and `AdvanceArgumentIndex` bind arithmetic and
  commit separately. The exact verified loop edge establishes
  `0 <= index < count <= INT32_MAX`, so adding one cannot overflow; the verifier
  rejects changes to the step, direction, source value or commit identity;
- lexical scopes, cleanup edges, loans, carrier bindings, and source/HIR
  provenance.

IDs are body-local and start at one.

## Lowering And Verification

Verifier errors carry a typed proof obligation through lowering. Structural
checks cover identities, shapes and unclassified failures. Instruction errors
identify the instruction kind and distinguish the first invalid reference
(including the one-based operand number) from a later shape failure.
A reference initializer distinguishes its runtime address, retained loan,
carrier and access requirements. Call inputs distinguish staging metadata
from type and transfer requirements.
Publication checks protect the transfer of values and their cleanup. Owner
evidence checks require a complete account of the storage behind a value.
Borrow rules describe conflicts, escaping borrows and signature relations.

The verifier records the obligation independently of the diagnostic wording.
Checks without a more specific classification and errors raised before
verification retain the structural default. Every failure still blocks code
generation. The first failure in a body cannot certify its remaining
instructions.

The compiler builds one signature table before lowering any implementation.
It registers the native callback types and thread-local data initializers
at this point so the failure analysis can distinguish creating a callback
from invoking it, and a data read from running an initializer. Each callback
receives its target's failure effect once the target is solved.
`MirFunctionContract` holds the resolved return type, calling convention,
reference and text dependencies, effect traits, escapes and failure policy.
`MirFunctionSummary` combines this contract with whole-value copying through
a shared formal, retained and returned inputs, opaque owner reads and ambient
storage accesses. The carrier solver resolves concrete pack lanes before
publishing a transfer. Instruction-local write sites stay with the verifier.
An unknown return set differs from a proven empty set. Expensive projections
are computed on demand. The structural encoder orders set-valued projections
and preserves ordered argument and projection sequences. Its identity is
local to the current instance numbering. It grants no verification authority.

`mir_lowering_schedule.cpp` derives dependencies from concrete HIR calls,
initializers and cleanup obligations. A cleanup depends on every destructor
in its recipe, including destructors of enum payloads and closure captures.
An iterative strongly connected component
walk orders callees before callers, including constructors, destructors, field
initializers and lambdas. Independent bodies at one depth can run concurrently.
Workers read an immutable inventory and produce detached bodies. The coordinator
joins them before publishing summaries, then orders diagnostics by body address.
Calls outside the known graph retain conservative effects.

Each acyclic body is scheduled once. Only a recursive group starts with
provisional bodies and iterates against its previous results. Publication
requires stable bodies, opaque owner reads and all observed failure answers.
Failure to converge rejects the program. Once workers join, an acyclic
batch can publish the closed retaining relations it computed for earlier
bodies. An unfinished dependency prevents publication. Recursive attempts
discard their local relations. Downstream reads solve the finished cycle.
Module and thread-local initializer bodies follow their callees. A rejected
shared cleanup schedule can still trigger the existing unshared fallback.

The verifier independently derives failure and escape information on the
complete program and checks call contracts, carrier flow, storage, cleanup and
lifetimes. No provisional body check substitutes for this verification.
The whole-program verifier caches final snapshots for later consumers. Its
two-entry cache evicts the oldest snapshot before making a replacement copy.

The same process can also retain [scalar HIR leaves](hir.md#reusing-a-scalar-return-across-revisions)
and their lowered MIR in the shared verification cache. An acyclic function
with a current HIR hit can copy its body after rebinding places, ownership
events and local failure sites against current metadata. Missing sites force
fresh lowering. The scheduler still publishes current summaries and processes
callers. Library confirmation, checked-prefix narrowing, loan and structural
receipt checks and final program verification keep their original scope.

One immutable generation is shared by readers. A successful diagnostic-free
request can replace it if no newer lowering attempt has started. Each attempt
considers up to 128 candidates with at most eight parameters and 32 expression
nodes each. An 8 MiB estimate covers the main retained arrays and keys.
Debug and raw-pointer audit requests bypass this path. These bodies stay in
memory and are excluded from exported verification receipts.

Across revisions the editor's bounded MIR cache retains two structural facts.
Dominance depends on the entry and successor lists of a validated CFG.
Mutual exclusion of full-expression cleanup markers also depends on the
markers' blocks, the blocks that start another evaluation, and whether a marker
precedes that restart. With fresh inputs, each marker walks the graph once to
test the others. Cache hits require exact equality and only reuse that proof.
Current loan origins, callee contracts, drop coverage and cleanup ordering
still pass through their owning verifiers. A rejected proof is never cached.

Project builds can also retain the successful structural verification of a
source function across compiler runs. The receipt binds the complete current
MIR body, including places, uses, source and lifecycle metadata, and the
callee predicate used to validate a copied reference argument. A structured
encoding feeds BLAKE3-256. The encoding preserves a place's membership in
the current analysis even when the next process allocates a different snapshot
number. Foreign snapshot references take the ordinary verification path.
A change to the member count of a serialized record
requires updating its encoder. Only compiler-authenticated receipts can
answer this query. Oversized inputs and missing receipts take the full path.
The compiler derives carrier flow from the current program and callees before
looking up a second receipt for the local loan check. This receipt binds the
structural key and every converged carrier fact, including unknown dependencies,
retaining writes and their destinations. A changed result reruns the loan check
on the unchanged caller. Persistent-storage checks and queries that observe
intermediate lifetime facts still run. Whole-program verification validates the
assembled program and its cross-body contracts. The optimizer can consume that
last executable verification in the same process if the complete program still
compares equal.

HIR assigns source value and statement labels with separate counters shared
across bodies. For ordinary functions the key records signed distances from
the first nonzero label in each space. Adding statements to an earlier
function can renumber a caller while preserving its source relationships.
Bodies with debug tables, range metadata or program-constant substitutions
retain exact source labels. MIR blocks, instructions, values, loans and drop
obligations always retain their exact IDs.

When a project imports checks from a compiled library, the producer and the
consumer can allocate different numbers for the same declarations. Each
verification session builds an immutable index from its current checked HIR
and source graph. A named declaration uses the source owner, path, qualified
name and declaration position. A concrete instance also records its owner,
type and value arguments, signature and relevant call attributes. A binding
is identified by its concrete function and slot. Borrowed storage roots
use the same mapping in the current carrier flow. Failure sites include the
source location and outcomes. Ambiguous or missing names keep a separate
exact-number encoding. The mapping never comes from a saved program.

The structural and loan receipts share the archive field lists, but only
these receipts translate identities. Staged programs retain their original
numbers. Whole-program verification still checks current calls, borrows,
lifetimes and cleanup. Earlier receipt formats miss and are rebuilt.

Scalar-initialization dataflow checks a local checked `Borrow` at reference
formation, as well as staged and direct call inputs. Its referent must be
definitely initialized on every reachable predecessor. Later reads through a
reference's projected place cannot substitute for checking the scalar source:
removing its `Initialize` must fail even when operand-use indexes remain valid.
Initially available parameters retain their existing entry-state contract;
full-expression temporaries retain the lifecycle verifier's producer protocol.

Read-only body verification uses a scoped index of HIR source values and MIR
instruction definitions. Call-input validation also groups value drop obligations
by HIR source identity once per body, retaining every duplicate for its existing
uniqueness checks. It retains every value for a source, so duplicate
materializations remain ambiguous, and checks the exact defining block and
producer predicate. Duplicate instruction IDs fall back to the original scan.
The index supplies lookup speed, never proof authority. Nested verification of
another body restores the previous index; thread-local scope isolates concurrent
verification. No index survives a body edit, and mutable lowering queries retain
the scan path.

During whole-program verification, class layout and relocation queries group
instances by class declaration and compare the complete instantiated type. Queries
that require a unique instance reject duplicate matches. The index belongs to
the immutable verification session. Queries outside that session scan the current
program.

The remaining `TextContracts` analysis likewise retains each body's Stored
dependencies in inventory order for its read-only invocation. Operand designation checks still
apply their complete field/path predicates and first-match rules, but do not
rescan unrelated call-argument loans. The filtered inventory cannot survive
mutation or a subsequent verifier invocation.

Loan-flow verification uses one complete working state vector and adaptive CFG
snapshots. Sparse snapshots contain every non-inactive loan; when storing IDs
would cost more than the original state vector, a snapshot uses that dense
representation instead. Joins compare states in ID order, treating absent
sparse IDs as Inactive and retaining all conditional-state, reservation and
parking rejection rules through one shared predicate. The working vector resets its live
IDs between blocks; expired loans do not occupy every successor snapshot. Its
access checks enumerate a derived, ID-ordered set of non-inactive loans instead
of rescanning every expired loan in a large body. Every state mutation marks its
ID for refresh before the next query, including reservations, suspension,
conditional states, parking and loan ends. Membership does not grant access or
replace the existing conflict, escape, cleanup or parent-state checks.

Thread-local objects have a separate `MirThreadLocalStorage` inventory and
`ThreadLocalInitializer` bodies. `EnsureThreadLocal` names the exact declaration
and initializer; independent verification checks inventory, passive data
provenance, cleanup recipes and dominating first-use guards. `DrainThreadLocals`
is an explicit hosted-exit operation, not an emitter-added source call. Passive
data storage uses native per-thread literal-initialized data without dynamic guard or
registration; owning storage uses a byte slot and explicit object lifetime so
emergency abandonment cannot accidentally run a native destructor.

Program-initialization steps retain the type's active-cleanup requirement for
embedding and compiled-package admission. MIR verifies this flag in both
directions against the concrete type, independently of any cleanup recipe:
a missing recipe does not establish that the type is passive.

Nothing destroys program storage. Hosted teardown drains the main thread's TLS
and ends the C-thread runtime; an ordinary failure finishes source cleanup and
is contained. No generated operation, publication bit or module destructor
belongs to a process root, so a thread that still runs reads live storage until
the process ends. Embedding refuses roots whose type needs cleanup, and a host
must still establish that nothing executes in a library before it unloads it.

`mirOwnedStoragePayloadInitialization` proves the existing compiler-private
opaque-storage constructor mechanism: one exact owned parameter becomes its
payload, followed only by that parameter's moved-from cleanup. It requires the
trusted capability identity, concrete parameter/place, unique active cleanup
recipe and independently valid cleanup-only body. Extra source code, borrowed
state, wrong recipes or inactive input cleanup reject. The query does not
weaken verification, change declared effects or select failure transport.
Conservative destructor effects remain conservative even though this particular
parameter cleanup observes moved-from representation state. LLVM consumes the
witness and uses structural fresh-shell transfer when the payload itself
contains native mutexes, including selected owning-sum alternatives.

Ambient persistent-storage effects are independently derived from executable
MIR, not trusted frontend summary claims. `mir_storage_effects.cpp` reuses the
existing canonical-place/CFG loan verifier to collect direct typed storage
accesses, closes exact helper/constructor/destructor edges, and replays hidden
accesses at each invocation's live-loan state. Initializer edges retain their
readiness condition through nested helpers. Captured referents have a distinct
canonical capture domain from same-thread TLS lookup. Native/raw-pointer
obligations remain the unsafe boundary; this is not a pointer-provenance solver.
An exact virtual effect edge requires an independently proved complete owning
receiver: an unprojected declared storage object, a by-value formal, or a local
with typed owning initialization. Consumer place types are insufficient evidence;
formal and persistent declarations must agree, and a reference-valued producer
cannot be relabeled as owning publication. The receiver must retain its exact
call-input stage and access mode, and every virtual root must select the same
source function and concrete instance as the invocation. Missing, ambiguous,
projected, aliased or construction-phase receiver evidence retains an unknown
boundary. This closes effects only; dispatch, failure edges, cleanup and argument
scheduling stay unchanged, and a readonly receiver does not imply a pure callee.
For an exact persistent-storage reference input, the independently verified
`CallInput` checkpoint also starts protection before later inputs execute.
The interval includes the consuming invocation and the evaluation of every
later input. If a later input fails, the verified failure edge cannot resume
a normal invocation. The staged reference's only use is then unreachable,
so its scheduling interval ends on that edge before cleanup. Without a
known normal consumer the interval still extends to the terminal boundary.
Independent loans and prepared owners keep their own cleanup obligations.
The verifier walks this interval through the CFG using canonical overlap rules,
including hidden callee effects; it does not infer another NLL lifetime or
invent a temporary borrow that an otherwise legal returned reference would
need to outlive. Already-loaned inputs retain their ordinary loan proof.

Every type-owned static function retains an exact owner but no instance receiver:
it cannot carry virtual/pure/override flags, virtual roots, mutable/consuming
receiver access or a `This`-root place. This is a structural invariant for all
static methods, including interface factories, not a public-name exception.
LoweredProgram verifies that declaration metadata agrees with the MIR instance;
backends cannot infer a function's purity from its enclosing type kind.

For each body, MIR lowering creates an entry block and root scope, seeds
parameter cleanup, lowers prologue/construction values, lowers statements,
synthesizes a legal terminal edge, rebuilds reachability and value uses, then
verifies structure.

Verification runs on every body several times per compilation, so its checks
index a body once rather than rescanning it for each instruction, loan or
failure record they examine: block predecessors, full-expression roots and
the values and open instructions that realize them, prepared call-argument
sites by staged value, blocks by active failure record, drop obligations by
full expression, loan producers and ends, and failure-origin assignments,
which verified failure metadata keeps strictly ordered by source range. Each
index lists candidates in the order the scan would visit them, so the first
reported violation is unchanged. The lifecycle dataflow still carries one
state per drop obligation into every block; a sparse representation remains
future work for very long bodies.

### Returned containers and transfers into storage

Containers whose elements hold borrows (RFC 0003, M6 part A) can be returned
from functions and moved into other storage.

- A value holds *opaque* borrows when no stored-reference path of its type
  reaches them: container elements, nested containers, payloads and owned
  fields or type arguments of a generic owner. Semantics (`holdsOpaqueBorrows`)
  and MIR (`mirHoldsOpaqueBorrows`) derive this structurally from the program's
  instances. Neither names a library type. A type argument holding a borrow is
  assumed stored, as Rust assumes for every type parameter, unless the class
  has no storage at all (an interface, a reflection descriptor, an empty tag).
- Such a result takes a return contract like a borrowing record's: an explicit
  region names its suppliers, and an elided region (including `_`) takes the
  sole eligible input. By-value inputs that hold opaque borrows are eligible
  beside the existing reference rules. Several eligible inputs require a
  declared relationship. The contract's access is exclusive when any opaque
  borrow is `mut`. A result holding both kinds keeps each supplier at its own
  access. Suppliers are counted over a concrete pack's expanded lanes, as
  callers and MIR count them.
- A method's elided result relays what the receiver holds and borrows no
  supplier, as Rust's `fn clone(&self) -> Vec<T>` does. When the receiver's
  class can hold no borrow it borrows the receiver instead, and so does every
  virtual method and override, whose contracts must be equal
  (`elidedOpaqueBorrowsReceiver`). What a generic class holds is unknown to its
  declaration, so its methods relay. So does a result that names a region its
  class binds, as `std::vector<View<a>> take() mut` in `Take<lifetime a>` does,
  dispatched or not: it holds what the receiver holds there. A read-only
  result may weaken a sole `mut T&` input whose referent holds no borrows.
  When the declared result holds borrows only through type parameters,
  `narrowToTypeParameterSuppliers` leaves an instance only the inputs whose
  declared types mention them, and never the receiver. A result may likewise
  relay what a reference parameter's referent holds, as `std::exchange` and
  Rust's `mem::replace` do. Callers take these contents from the callee's
  return relation, which covers `vector::clone`, `swap`, `exchange` and
  `unique_ptr::upcast`.
- Callee: `verifyMirOpaqueReturn` checks that everything the returned value
  carries comes from a named supplier, or is what a formal or the receiver
  holds. A loan of an unnamed formal counts as its contents only when no
  reference the result's type can hold may designate the formal's storage
  (`mayReferenceInto`; the formal's own entry loan only needs the result to be
  unable to reference the formal itself). Otherwise the return is rejected. The
  body verifier admits a retired local group only when every path of it names
  storage the caller owns: a place in a reference formal's referent or in the
  receiver, or one reborrowed from such a place (`callerOwnedOpaqueContents`).
  Lambda bodies have no such proof and may not return these results.
  A borrow made below a borrowed input through `mut` stored references alone,
  as `this.items[0]` with `mut std::vector<int>&<a> items`, is bounded by the
  input's own borrow, as Rust bounds `&self.items[0]` by `&self`: it is none of
  the input's contents, so returning it is rejected unless the receiver is
  consumed (`crossesSharedStoredReference`). Crossing a shared stored reference
  reaches its region, which may be returned.
  A summary incomplete only for calls of overrides on caller storage, with no
  argument that may hold a borrow, still names what a by-value formal it
  returns held (`returnedOriginsBesideOverrides`).
- Caller: the call's result loan is a Stored group over its suppliers. A result
  relayed from an input keeps that input's groups as well, unless its own loan
  covers them. A by-value supplier that holds nothing, such as an empty
  container handed to `std::exchange`, gives the result no loan of its own;
  what the result holds then comes from the return relation alone. The group
  lives until the result's last use or, for observing elements, its drop. This
  also holds for temporaries, elements copied out of a temporary, consuming
  receivers and payload enums. A dispatched call may produce such a
  temporary, as `source.all()[0u64]` does with `std::vector<View<this>> all()`
  in an interface: every override keeps its declared method's contract, so
  the declared method names the suppliers.
- Temporaries: a temporary's cleanup reads the groups of everything that moved
  into it, so `Bag(views(x))` holds the group of `views(x)` until the `Bag` is
  destroyed (`temporaryHeldGroups`). So does an argument evaluated before a
  later one that can fail, and the result slot of a conditional, whose arms
  store their groups as an assignment on each path does. A callee that takes
  such a container by value destroys it: when the call completes to a built-in
  scalar, or returns nothing, and no `mut` input or capture of it can hold a
  borrow (`callKeepsNoBorrow`), the owners are free as soon as it returns, also
  for a later argument of the same call. The semantic check of later operands
  leaves these results to loan flow.
- Cleanup: a local container whose elements observe their borrows keeps its
  group until it is destroyed, and with it every loan the group was reborrowed
  from (`observedAncestors`). A container made through `mut int& r` therefore
  ends before the loan of `r`.
  A group that several locals carry, as after
  `outer.push_back(std::move(inner))`, lasts until the last carrier is
  destroyed, unless its owner dies before that carrier (`heldByLaterDrop`). A
  group made in a loop body and stored in a container declared before the loop
  waits at the body's exit for that container (`pendingObserver`), unless a
  local owner declared after the container is destroyed first. Such an owner
  may have no destructor, as an `int` does not, so the walk reads the scopes'
  bindings rather than their drops. A failure cleanup lowered before the store
  that made a local carry the group may already end it, so
  `reconcileRetainedFailureEndpoints` moves that end past the last drop of a
  local that carries it. A cleanup-bound group has no conditional endpoint.
  When one made in a branch or a loop reaches an outer local, its schedule does
  not verify, and the body is lowered again with the group ending at its first
  carrier, which rejects the outer local's cleanup. Should that lowering still
  fail to verify, MIR rejects the program with GTI-S2017 at the group's
  producer (`rejectUnverifiedBorrowingResult`), or else at the first call whose
  container result borrows, instead of reporting an internal error. A by-value
  argument that holds groups of several owners, such as a container of views of
  two locals passed to `std::exchange`, names no single origin for the call's
  result, so the call is rejected with GTI-S2017 until results can hold several
  origins.
- Unknown stores: a call that takes such a container, can write to storage and
  has stores its summary cannot state is rejected, unless neither the callee nor
  an override it may run keeps the container anywhere (`KeptInputs`).
- Override calls: a virtual or erased call has the same unresolved stores here
  as for every other value. A result read from storage such a call may have
  written has unknown owners and is rejected with GTI-S2017.
- Transfer into storage: a value holding opaque borrows that is moved into a
  container (`push_back`, `insert`, `emplace_back`, assignment to an element,
  moving or swapping whole containers, any nesting depth) moves its groups into
  that container, as a carrier element's groups move. Storage selects tracked
  owner operations (`initialize_owned_at`, `relocate_owned_at`) for such
  elements through an internal reflection trait (selector 25,
  `holdsOpaqueBorrows` without borrowed state), so the summary is complete
  (`This<-value`) and both the callee escape checks and the caller's loans
  apply.
- Objects holding both kinds: an object that stores a reference and also
  holds opaque borrows, as `Holder<a>` with a `mut std::vector<View<a>>&<a>
  out` field beside `std::vector<View<a>> held` does, keeps both. Its
  construction's loan names the reference field's referent, and the object
  also holds the groups of each by-value input its constructor keeps
  (`constructedFrom`). A reference input it keeps may have its referent's
  contents copied into the object (`held(src.clone())`,
  `held.push_back(src[0u64])`), so the object also holds what that referent
  holds; a referent no local designates is rejected unless the object keeps
  the input as its reference. A call returning such an object holds the same
  from the inputs the callee's return relation names, or from every input
  when the relation is incomplete. Lowering and carrier flow
  (`storedAndOpaqueBorrows`) derive the same set. In its methods an element read from such a field
  (`this.held[0u64]`) depends on the receiver's stored entry, as the same read
  through a reference formal does (`opaqueCarrierField`). A store of it
  through the reference field therefore reaches the caller's storage with
  what the object holds.
  A function returning such an object publishes its reference field's shared
  group as the return loan, as for an object holding only the reference
  (`heldBesideViews`); a local initialized by the construction is carried by
  that group too. The views' groups stay on the returned value. The body
  verifier lets them leave with it only when every path they borrow is
  storage the caller owns (`callerOwnedOpaqueContents`), and the opaque-return
  proof then checks each returned group against the result's suppliers, as for
  a result holding only opaque borrows.
- Reassignment: an assignment to a local that holds opaque borrows ends the
  groups of the old value and keeps those of the new one. At a join the local
  keeps the groups of every path (`provenJoin`). Lowering and carrier flow
  derive the same groups, and a group whose owner has ended is reported as
  GTI-S2017 at the read.
- Views made through an object: a stored group is rooted at the owner, which
  loses the link to the object it was made through. The body verifier restores
  it from the physical place. An access through a reference that a borrowed
  object stores conflicts with a live group made through that object
  (`reachedThroughBorrowed`), and so does lending the object to a call that can
  write, binding a `mut` reference to it, capturing it by one, or moving it or
  the field that holds it (`checkLentReferents`, `checkCarrierAuthority`).
  `madeThrough` follows a view made through several objects in turn back to the
  first, using the carriers each object held where the view was made. A read of
  the object that lent a shared reborrow does not conflict
  (`readsLendingObject`). A view made from a `mut` method's result keeps that
  object exclusively borrowed, however many views, copies or calls lie between
  them, so even a shared method of the object conflicts while the view is in
  use (`exclusiveOrigins`). Reads through another shared view of the same
  result do not. A call result reached through a local `mut` reference and
  rooted at the owner, as `Keep k{q.items}` with `mut Store& q = l`, is held at
  that owner: lending `q` to a call that can write conflicts with it while it
  is live.
- Range loops: a range-for over a reference formal whose referent holds opaque
  borrows, as `std::vector<Plain>&` does, gives its hidden range reference a
  loop-local reborrow below the formal's entry loan, as for a formal whose
  entry group is stored. The cursor and element then share that traversal.
- Program verifier: a call result that names the owner behind a local's stored
  reference preserves its source (`ownerBehindReference`). The owner is
  followed through each local the carrier was made from, with the fields
  selected behind each reference, and a group holding one owner per field, as
  `Pair<a, b>` does, names the owner of the selected field. Its parent may be
  the selected argument's own loan, as `Keep b{m}` reborrows `m` with
  `mut std::vector<T>& m = c.r.items`. A reference to a
  local that holds several groups, such as an object with a reference field and
  a list of views, is accepted only when no borrow is copied or made through it
  (`handsOnBorrow`), because such a borrow would name one group of several. The
  local itself keeps every group alive.
- Fail closed: `verifyUnknownOpaqueStores` rejects a static call whose stores
  are unknown (incomplete summary, unknown targets) when an argument holds
  opaque borrows, the arguments are not known to hold nothing, and the call can
  write (a mutable receiver or `mut` reference). A partial summary that already
  moves every such argument into every writable input passes, as carrier
  elements with observing cleanup do today.

Current limits:

- A method result holding opaque borrows cannot borrow the receiver's own
  fields (#1184). A virtual method's such result has unknown owners at its
  caller.
- A free function's result holding opaque borrows cannot borrow a field of a
  reference parameter's referent (`Plain(c.n)` with `Counter& c`), the
  free-function form of #1184. The verifier admits only direct referents. A
  borrowing record result may, and so does Rust.
- A body that returns a borrow of an unnamed formal's storage is rejected when
  the result's type could reference that storage. A `mut` reference parameter
  does not supply a read-only result, so the body must name it.
- Containers that keep elements without tracked storage (`std::deque`,
  `std::list`, `std::forward_list`, `std::unordered_map`) reject elements
  holding opaque borrows under the fail-closed rule, even while the owners stay
  unchanged (#1207).
- `std::map` and `std::ref_cell` of such values are rejected at their internal
  node or cell construction, whether or not the owner changes (#1206).
  `std::unique_ptr` of such a value is accepted and keeps the owner borrowed.
- Calls through lambdas, virtual dispatch and stores through references inside
  inputs (`mirCallerReach`) are outside the fail-closed rule.
- By-value formals whose elements are cloned into the result hit a MIR internal
  error ("carrier reference result requires one exact stored dependency").
- A container of views that hold a `mut` reference taken from an object, as in
  `editors(holder.item)`, cannot have its elements read (GTI-S2017), although
  Rust accepts it.
- `std::optional<Guard>` results are rejected at construction (GTI-S2045), and
  `std::unique_ptr<Guard>` at allocation (GTI-S2018).
- Text-view containers are treated conservatively.
- A lambda returning such a container is rejected (GTI-S2017), even when its
  only supplier is a parameter.
- A temporary carrier passed to a function that stores what it holds in a
  container declared outside the owner's block (`keep(views(o), k)`) reaches a
  MIR internal error, as `keep(View(o), k)` does.

### Body-local lifetime validity

A store through fields and fixed-array elements of an owned local retains
the written value's stored groups in that local. Projected writes widen the
owner's retained groups: untouched elements, sibling fields and existing copies
keep their dependencies. Indexed-path retention requires an owned binding; an
indexed write through a reference or raw pointer does not acquire that proof.
Field-only alias mappings keep their existing local-target requirements. An
indexed store never replaces the retention obligations of the entire aggregate.

For a directly owned passive text slot, a failed fixed-array bounds guard
precedes the store. When those guards are the assignment's only failures and
its SSA input is already evaluated, the failure edge keeps the pre-store
contents for cleanup. Calls, raw effects, active cleanup and ownership
transfers retain their conservative failure dependencies.

MIR is the authority for lifetimes inside a body (RFC 0004). As part of the
ownership and loan fixed-point it assigns a region to every loan and infers
the outlives relationships between them from its own CFG, places, loans and
calls. It then checks the body against two kinds of contract only: its own
signature contract (what results and stored fields may borrow from) and the
contracts of the callees it invokes. It never reproduces a semantic supplier
inventory. It is the only body-local borrow checker, and MIR derives each
loan's end points from its own CFG; generic bodies are checked per concrete
instance. Semantics and MIR are compared at signature-contract level, and a
disagreement there remains an internal compiler error.

A method result in a region its class stores has a union contract: origin
`Receiver` for the receiver's fields stored in that region plus the named
parameter lanes written in it, carried in `returnBorrowParameters` (empty for
a receiver-only result) and stated exactly by `completeReturnBorrow`. The
program verifier admits an `Argument` mapping in such a contract only for a
named lane, checks each return's source and every additional source against
`this` or a named lane, and lets a consumed temporary receiver relay a named
lane, never the temporary itself. At a call, the result loan keeps the
receiver's stored dependency as its parent and each named lane's argument as
an additional dependency, an owned local argument under its ordinary
ownership, so a reference binding retains that call-result loan rather than
the receiver's owner loan alone. A named lane has no entry loan in such a
body, so a returned call that relays a local reference alias of one
(`int& local = fallback; return pick(local);`) walks through the alias's
`Local` loan, as it does through an alias of receiver storage.

A complete enum-result contract orders retained owners by result field, which
may differ from the legacy scalar supplier order. For a guarded read-only row
sourced directly from a staged reference argument, the call verifier derives the
primary address from that exact row of the independently verified callee summary.
The stage must match the call, formal index, type and read-borrow operation.
The full conditional dependency-group proof still checks every result field,
variant condition and retained owner. Attached result metadata alone cannot
authorize a different source.

A consumed temporary receiver whose stored group is exclusive may hand its
read-only class-region result to the group's suspended parent authority only
when that group is not lifecycle-bound and retires within the full
expression with nothing between the call and its end but other ends, the
result's own publication (a return borrow or a reference binding) and drops.
Verification checks that exact sequence. A further stored path of the same
carrier is another field's owner and never the relayed one; and the referent
of a read-only reference formal may be an additional source of a stored
group without a loan of the body's own, as an owned local input may. A
shared stored group taken from an exclusive authority (`Reader(mine)` with
`mut Box&<a> mine`) suspends that authority; its read-only result may join
the group's readers while every live child of the authority reads. A union
result relays the same way: its receiver mapping names the group, and each
named argument lane is a further read-only dependency, which for a call
result, as for a stored group, may be a read-only reference formal's
referent, or a field or element of it, without a loan of the body's own.

Those exemptions hold only inside the body. A loan that leaves it never
depends on an object the body owns: a local, or a by-value formal other
than a borrow carrier, whose dependency stands for the caller-owned
referents it stores (rejected as a borrow escape at its return); and a returned loan under a
one-formal contract publishes only that formal (or static storage): each
argument that the producing call, and any call nested in its arguments,
borrows must be that formal, and, unless a receiver's stored group relays
the result, so must each further dependency of the returned loan. The
program verifier checks this independently of semantics.

Loan liveness is a MIR analysis, after rustc's NLL and Polonius: loans are
facts, and a loan stays live while any binding or value carrying it (directly
or through a child loan) is still used. The first lowering pass emits the
full-expression and lexical scope ends. If the body has no deferred failure
cleanup, writes no program initialization plan, and none of its nonescaping
loans are entry loans or have a binding carrier, this pass can finalize and
verify the body immediately. Otherwise `deriveLoanEnds`
(`mir_loan_liveness.cpp`) reads that pass's loans as `LoanFacts` (carriers,
parent, stored and owner dependencies, entry, lifecycle binding, access,
borrowed root) and plans each end over the body's statement tree. A second
pass lowers the body with those ends materialized as `EndBorrow`. Ends fall
between statements, with one refinement: if every use in a loan's last statement
lies in the first operand of a logical or conditional value, the loan ends when
that operand completes, before the branch. A path that skips the operand ends the
loan at the join. A loan's last statement in a loop that does not also create it
gets no such end. A loan whose carrier was moved away ends at
the move, since its authority went with it. Liveness also flows by type, as
NLL's region liveness does: a binding that carries no loan of its own, whose
type can hold a borrow (a reference, a text view, a lambda, or a value with
borrowed state) and whose initializer reads another binding, may hold what
that binding borrows, so its reads are uses of that binding's loans. A binding
with its own loan keeps exactly the dependencies MIR recorded for it; when that
loan borrows another binding's storage (a reference to it, a callable wrapper
over it), using the carrier reads that binding. A closure that captures a dynamic
text view by copy, a copy or wrapper of that closure, and the view its call
returns therefore keep the view's owner borrowed, although none of them is a
recorded carrier. `EndBorrow` has no runtime effect:
it records the analysis for the verifier and the optimizer.

The RFC 0003 groundwork adds `deriveMirCarrierFlow` in
`src/compiler/mir_carrier_flow.cpp`. It uses the shared MIR forward-dataflow
solver to track carried loan groups at program points. Exact direct replacement
replaces a root's set; projected or aliased stores union into every candidate
root. Copies retain independent sets, joins union, and loop backedges converge.
A read through a reference uses the physical storage loan, while an independent
copied element or scalar result does not retain that physical loan. Failure
edges retain both possible destination versions and withhold the failed SSA
result. Known-empty and unknown provenance are distinct; a fact absent on an
executable predecessor stays unknown at a join. Reads include receivers and
return operands, and writes through references keep their physical access loans
alive through the store.

Scalar reads through checked reference fields use the carrier's current
dependency set, rather than its declaration's historical attachments. This
keeps exact record replacement precise without treating a scalar result as
borrowed. Staged scalar-reference arguments retain that same current set.
For a local carrier with one unconditional shared-reference field, a reference
returned from such an argument can use its exact current referent. The program
verifier reconstructs this source from the staged input's flow and concrete
field inventory, independently of the returned loan; a previous owner's live,
type-correct place is still rejected as the wrong source. Raw dereferences and reads of dependency-bearing referents still
require their own provenance. A fresh shared result can replace an input's
loan only when it independently represents the same owners and the verified
field relay preserves their provenance. An unnamed whole-carrier dependency
can match a named field when the concrete declared-field inventory proves a
sole shared-reference path; multiple references, hidden text, pointer-backed
storage and unknown layouts do not justify that inference.

The semantic lifecycle query that discovers borrowed-content capacity shares
cleanup's non-decreasing nominal recurrence guard. Growing generic field shapes
are conservative instead of recursively expanding without a bound; decreasing
concrete nests still reach their leaf types. Per-query memoization avoids
revisiting identical field branches for capacity and observing cleanup.

Each concrete reference-pack lane derives the same entry capabilities as an
ordinary reference formal. A reference to borrowed contents has a distinct
external-content entry and physical-reference entry, even when the wrapper
returns no borrow. The lane map selects the physical entry after both are
created. Verification independently checks the lane's formal type, content
paths, exact dependency link and entry counts; equal-typed lanes cannot exchange
content authority.

A by-value carrier's stored entry protects its external referent separately
from the carrier's physical storage. Mutable receiver-result activation uses
that same distinction as ordinary access: the exact stored entry is not a
competing loan of its own carrier. Other overlapping loans still prevent
activation, and whole-program verification checks the stored-dependency link.

Call-result source snapshots (`resultSourceContents` and
`unavailableResultSourceContents`) record the physical source's contents after
that invocation's modeled writes. They distinguish a mutating accessor's
pre-call inputs from the contents observed by its returned reference, without
including later writes retroactively. Unknown call effects produce unknown
snapshots. These are provenance facts, not authority to dereference: consumers
must separately prove the callee's owner-content contract, effect completeness,
access and lifetime obligations. Owner-aware result verification checks these snapshots against the exact
callee contract and the result annotation, instead of combining historical
carrier attachments. Focused emplacement and corrupted-metadata tests pass.
Native tests also bind the returned mutable reference, copy its borrowed payload,
and use that copy after container growth while protecting both external owners.

A checked mutable accessor assignment widens the physical owner's retained
contents. Earlier element copies keep their original dependencies. Since
L-OWN-02 phase 4 the write is an ordinary borrow store with no separate
ownerless-storage requirement; access and lifetime verification apply as to
any store.
Focused tests cover valid replacement, both old and new owner protection,
expired replacement inputs, and malformed write authority/source metadata.
An unrelated generic source-defined storage class also passes replacement and
both owner-protection tests, using the same owner-aware mutable access contract.

The same flow records `unavailableReads` and `unavailableExits`: carried values whose
represented dependency was not produced, or encountered an `EndBorrow`, on an
executable path. Direct loan identifiers start unavailable unless they are entry
loans. A producer authorizes only its normal continuation; a failed producer
cannot make its loan available on the failure edge.
Expiration follows each storage root and SSA value through copies, exact
replacement, weak writes, simultaneous edge arguments, and failure edges.
Creating a new value for a loan group does not repair an older expired copy.
A return without an explicit return-loan transfer also checks expired plain
shared stored dependencies from initialization and aggregate construction;
this obligation does not depend on the presence of a replacement store. Such
a return is an escape rejection, while an unrelated ended loan does not
prevent returning a known ownerless value.
Physical alias resolution uses the ordinary provenance facts, so a reference to
a slot observes that slot's current contents rather than a historical copy.
This distinction matters at joins: a group that was never created on one
predecessor is not an expired value on that predecessor. Unknown validity is
not a permission proof, and these facts do not replace the active-loan engine's
access, parent, or cleanup checks.
A call's argument reads do not establish which dependencies its result carries.
Without a represented result loan, a dependency-capable call result remains
unknown rather than inheriting the union of its arguments. Independent scalar
results remain empty. Unknown results provide neither shortening permission nor
proof that an expired argument is returned; result contracts must supply that
missing boundary evidence.

Lowering stores a set of possible retained groups per local. Exact-parent and
physical-authority consumers explicitly request a singleton; they never select
an arbitrary member of a joined set. Shared branch joins can preserve distinct
parentless read-only producer groups without manufacturing a new loan. A
formal's read-only entry Stored group (the contents its caller supplied) joins
the same way: it is held for the whole body and never ends inside it, so a
local copied from a view formal on one path and reassigned to a view relayed
from that formal (`entry.substr(...)`, or a carrier returned through a call) on
the other holds both groups after the `if`. Missing branch authority is not
treated as a proven empty alternative: the absent path is ownerless only when
the converged carrier flow holds the present path's groups and otherwise only
the contents its Stored groups relay from a whole local, since carrier flow
reports a relayed view with its source's groups as well. A view returned by
`std::syntax::text` or `std::syntax::kind` holds no group in carrier flow, as
a string literal does not: the staged executor copies that text into an owning
constant. A text view returned by a source function with no borrow origin
holds none either, since that function's own returns are checked as borrows
against its signature, and neither does a view borrowed from by-value text arguments
that hold none, such as a slice of a literal. The program verifier checks a
call that borrows a whole local view
or carrier against the groups that local holds when the call copies it, not
against every value it ever held: one shared source is that source, and
several after a join root the result at the local itself. Lowering publishes
the same source: a text result borrowed from a joined view whose groups are all
root loans of one owner borrows that owner, so it survives rebinding the local
or the end of its scope, while any other joined set stays rooted at the local.
For a hidden conditional text slot copied by value into a text-returning call,
the verifier identifies the exact load and staging input through same-type
identity operations. Known nonempty retained groups and known empty expired
facts must agree at both reads. It compares every retained owner with the
result loan, including when one arm is ownerless and the other has one owner;
the descriptor slot itself is not that owner. This lane requires unguarded
primary and additional dependencies; it does not prove enum guard preservation.
Unknown or expired contents do not establish this identity.
Cleanup removes
only the ended group from a local's set, and canonical place queries receive all
remaining candidates. At a completed loop exit, lowering can request the
existing carrier-flow solver's converged block-entry facts rather than restore
only the pre-loop mapping. The query seals unfinished frontiers in an analysis
copy of the lowered prefix; it creates no borrow and changes no executable
edge. At a branch join or loop exit the solver follows all reachable edges to
convergence and materializes incoming roots only for the requested block.
For a large prefix or a retained body whose loan endpoints are being
computed, lowering builds an SSA value-use index before solving. If another
long body reaches the solver without an index, as can happen during staged
macro evaluation, the solver collects its value uses there. Each control-flow
edge then carries facts only for SSA values that can still be read. If
indexing fails, the solver carries the full value state.

When the derived endpoint schedule is empty and failure cleanup has its
final shape, lowering submits the same body to final verification. A body
with no scoped loan goes straight to its ordinary checked failure cleanup.
Other bodies are lowered with their derived endpoints and the usual
failure-cleanup schedule. Final borrow and lifetime checks use the
completed body.

When the nested contents of a factory result are unknown, a direct
assignment of a shared text result still identifies the physical loan from
its SSA producer for conditional cleanup. Lowering can preserve the incoming
groups of a local text descriptor across a loop that never touches it if its
writable storage identity has stayed private. A possibly changed descriptor
with unknown contents loses its previous exact-group claim. Final whole-body
verification still establishes origin, activity and carried-value availability,
including later enclosing-loop backedges. Block-entry maps are collected only
when requested, avoiding their storage in ordinary verification queries.
Late failure-cleanup reconciliation must also establish that a retained group's
producer can reach the failure edge without an intervening retirement.
Lowering indexes the producers once and walks the fixed graph once per group,
starting immediately after each producer. All cleanup plans consult the
resulting reachable block entries in their original loan order. A
carrier's lexical visibility alone cannot justify ending a group created later
in a straight-line execution. The reachability query follows loop backedges so
an earlier source-order failure can still clean up a previous iteration's
retained value. It grants no access permission; final loan verification checks
the resulting activity and cleanup schedule.
Call and return boundary support for these sets is still in progress;
preserving the set is not itself permission to publish it.

Inline array construction collects the original groups of every element,
including nested arrays. A copied element conservatively retains the array's
owner set; that is not authority to borrow its physical element storage.
Initialization preserves an actual stored group even when an earlier expression
trait says ownerless. A physical loan used only to copy an owned value is not
extended merely because its type could hold dependencies. Fixed-array source
admission remains restricted while the complete storage and boundary proof is
implemented.
For an explicitly named result region, semantic signature contracts recognize
inline arrays of text views (including nested arrays and C-string views) as
possible dependency carriers. Suppliers come from the written region relation,
not the returned initializer; unrelated input regions are not included. This
preserves the declared contract only. For an explicit read-only array result,
MIR reconstructs the returned value's full dependency set. A known-empty result
is permitted; every nonempty dependency must be an exact read-only stored entry
of a declared, type-compatible formal. Duplicate suppliers, local owners,
unrelated inputs and unknown result provenance are rejected. This publication
exports external referents, not the callee's physical array storage, and does
not choose one arbitrary origin from the set. The call result retains its checked
suppliers as a stored value dependency. The same explicit region relation applies
to a scalar text view selected from a by-value text array. For a scalar result,
only a declared supplier that stores text views can select this array proof.
When a character array owns text made from its address, MIR checks the borrow
of that array's storage. When an opaque call makes the body's retaining effects
incomplete, MIR can still prove that an immutable local array contains only
literal text. It checks the initializer and every use of the array's address.
Value copies and local read-only element borrows preserve that proof. An address
passed to a call or a view initialized from a live owner requires the usual
dependency evidence. At a call boundary,
inline text values retain the union of all declared inputs' actual read-only,
parentless stored groups. An ownerless primary input does not erase a borrowed
secondary input, and an array input does not collapse several owners to its
physical storage. The verifier reconstructs the input sets at their checked
argument evaluations and rejects omitted owners. A reference-to-array formal
has separate physical and external-data entries. Copying a text element retains
the external entry while the read still checks the physical reference. Expiring
either capability cannot revive an expired external owner. The abstract data
entry must name an exact formal and remains read-only; it cannot grant mutable
access to shared text. Unsupported ancestry and relayed result groups still
need their independent proof. Receiver field and inline-array writes in
nonvirtual source methods can now defer their storage obligation to the MIR
retaining-store proof described below; this is not permission for arbitrary
reference, raw, or persistent storage writes.

Whole-local shared stores retain all source groups in the destination's scope,
preserving independently copied groups. Retention uses the same type-level
capacity classification as carrier flow and requires an actual MIR source group.
An expression's earlier ownerless trait cannot suppress that group after a store
has changed a local's contents; conversely, type-level capacity alone never
creates a dependency or grants borrowing permission. Branch and scoped-expression exits
project mappings by lexical visibility, including an outer local that acquired
its first dependency inside the region; they do not filter solely by the
bindings that already carried a loan on region entry.
The current implementation admits dependent assignment into direct automatic
text-value locals and by-value parameters through this MIR path. Reference
referents, captures and persistent bindings retain their separate storage
restrictions. Captured-text results still require their own escape proof.
Focused executable tests cover local replacement, copies, branches, loops,
and owner protection. Early release of a replaced owner remains conservative
when the reachable call-effect graph is incomplete.

When one branch has no binding-to-loan map entry, lowering does not interpret
that absence as an ownerless value. It queries the converged MIR carrier set at
the merge and requires an exact known match to the plain shared groups being
retained. A literal alternative can therefore join a borrowed alternative;
unknown provenance cannot manufacture that permission. Final body verification
still checks group activity and expiration on actual paths.
Cleanup discovery also records plain read-only groups retained by actual stores.
It recovers their endpoint in the outermost surviving carrier scope when a loop
snapshot predates the store. Normal scope-exit checkpoints and failure plans
resolve missing retained endpoints after the body has revealed all stores.
An early return or failure before a store in source order can follow that store
on a loop backedge. Endpoints follow the outermost visible carrier scope,
leaving inner-owner destruction subject to the ordinary conflict checks.
Failure planning remains enabled when suffix sharing is disabled; sharing is
an optimization, not the source of cleanup obligations.
These are cleanup obligations only: they do not
make a group active at the loop header or change a binding's borrow permission.
Copies in inner scopes cannot retire a group still carried by an outer binding;
normal and failure cleanup retain the existing child-before-parent rules. The verifier reconstructs replacement
inputs and uses from MIR, rather than trusting `MirLoan::carriers`, and rejects
represented unavailable replacement values at instruction or block-exit uses.
Parentless read-only groups introduced by actual replacement stores may join
as active/inactive alternatives. Their unique static producer may execute
again on a backedge while that same shared group is active; every producer
execution still undergoes the ordinary source-access checks. This neither
reactivates exclusive or parented groups nor repairs expired carried copies.
An ordinary non-invocation value use requires
known carried provenance and an empty unavailable set; a bare loan identifier
that was never produced cannot use that permission. Conditional endpoints still
must retire the groups before exit, and possible owners remain protected against
mutation. This rule does not authorize exclusive groups, parented groups, new
loan publication, or call/return boundary contracts. General conditional
loan construction still requires its own proof. Combined with checked retaining
method effects and getter supplier verification, these rules admit an ordinary
generic fixed-capacity container of views from two owners. Executable tests
cover both owners, mixed literal inputs, different names and capacities, and
a selected view surviving the container scope.

Only a complete query with source-mappable uses supplies occurrence-level uses
to `deriveLoanEnds`. Unmodelled retaining calls, raw storage, unsupported effects,
or failed convergence retain conservative liveness. A receiver text write is
discharged only by a complete, instruction-specific retaining effect covering
every scalar text formal supplying that write. Other escapes of the same
parameter are checked against the function's store summary, as any borrow's
are.

At a retaining call, each text input must have an independently reconstructed
origin or represented caller dependencies. A known-empty carrier-flow set is
not by itself an ownerless proof: an unsupported captured result may have lost
its owner representation. These failures produce a source diagnostic at the
call. The check keeps each formal's input facts separate before receiver unions.

For a direct lambda call, the absence of a writable receiver or parameter
does not rule out a write to static storage. Carrier flow checks the target's
outer writes, including constructor effects. A known static text symbol
retains the input loans even if the caller has no local place for the symbol.
The static lifetime check at the caller can then diagnose an owner's view.

Lambda signatures currently publish no retaining-input relationship. A lambda
may retain a parameter in invocation-local storage, but a store through another
formal or into an environment requires a represented boundary contract. Likewise,
converting a named function with a derived retaining effect to an invocation
pointer must not erase that effect. Direct calls retain the derived relationship.
The focused
carrier-flow cases in `mir_borrow_audit` covers replacement/copies, branch and loop joins,
simultaneous edge arguments, alias widening, failure paths and unknown facts.

Explicit MIR intrinsics whose canonical effect classification excludes storage
writes, invoked user/runtime code, allocation, cleanup and synchronization do
not introduce an unknown retaining-call effect. Their input uses and result
provenance still participate in carrier flow. This is not inferred from a
library name or an unsafe tag: raw writes and unresolved calls remain
conservative, and a produced borrow still needs its independent loan proof.

Invocation pointers publish no input-to-storage retaining relation. Their
invocation intrinsic can therefore supply a non-retention effect only alongside
the independent target-conversion and lambda-boundary checks above; this is not
a purity claim or permission to ignore result provenance. A verified invocation
pointer is a fieldless code address. Its signature contributes no writable
storage to the containing object's retention analysis, including during
cleanup of a partially constructed object. Other fields, captured environments
and unresolved layouts still need their own proofs. An unresolved static
helper with a mutable destination capable of holding text cannot accept an
unrepresented text input. Destination capacity is structural: owned byte storage
is distinct from storage containing borrowed views. Recursive layouts are checked
by following each represented field, base and payload type once. Cycles alone
do not imply retention; a reachable view or unknown layout still requires proof.

An expanded parameter pack can have several concrete parameter types but one
source binding. A fully analyzed body with no stores can still prove an empty
retaining relation without mapping pack elements to individual formals. Calls
check the concrete parameter arity. A pack body with stores or unknown effects
remains conservative until its projected transfers can be represented; a missing
mapping must never be interpreted as an empty retaining relation.

`deriveMirRetainingStoreEffects` reconstructs direct source-body retaining
writes from the same flow, mapping entry dependencies to the receiver or a
reference formal. Every primary and additional owner in a represented group
contributes an effect; conditional alternatives are conservatively unioned.
An unknown or callee-local additional owner makes the entire summary incomplete.
Explicit Loan-rooted reborrows reconstruct all parent origins, including
alternative parents. A parent link alone cannot export local carrier storage;
raw or nested dereferences, unresolved stored-shell dependencies, and cyclic
provenance remain incomplete. Local by-value parameter replacement is not a caller-visible effect. Unknown input provenance, escaping local origins, unmodeled calls,
cleanup, and raw effects yield an incomplete summary rather than a false empty
one. When supplied a MIR program, `deriveMirCarrierFlow` can substitute these
summaries at static calls and widen the actual caller storage; it
evaluates all source inputs before updating any aliased destination. Each
destination retains its own input set: independent writes in one invocation do
not acquire each other's owners, while aliased destinations union both sets. Copies
continue to carry independent dependency sets. A caller uses its already lowered callees to
construct retention and cleanup. Recursive peers start from a conservative
shape and see only the preceding iteration. Whole-program verification
then reconstructs callee effects and checks the assembled callers.
Static helper summaries compose through the same analysis and are cached within
one immutable-program analysis session. A nested constructor or destructor
summary is reusable when its computation encountered no recursive cutoff and
the function summaries it read are still current. An enclosing summary also
observes cutoffs from its nested analyses. Body verification and program-contract
verification share that session. Detached bodies submitted while lowering are
always analyzed afresh; cached summaries belong only to the immutable callee
program. Input permutations are substituted at every boundary.
A worklist solves the reachable static call graph over finite pairs of destination
and source formals. Recursive permutations union effects until no dependent body
changes. Empty iteration seeds are internal only; no caller consumes a summary
before convergence. Unsupported bodies, local escaping origins, and unavailable
calls make completeness false throughout the dependent caller graph. That
loss of completeness is absorbing, but known retaining writes continue to grow
through callers and recursive components. Unknown effects cannot erase a known
storage obligation. Incomplete summaries never supply precise returned-owner
facts or permission to treat a value as ownerless.
A fully inspected recursive cycle with no retaining writes can converge to an
empty effect; opaque recursion cannot.
If exact flow is incomplete, known retaining writes still add their destination
bindings and known MIR reads to conservative liveness. Storage without a mapped
binding, or a new carrier requiring cleanup, keeps a conservative scope extent;
partial facts can extend a loan but cannot justify shortening it.
Loop-exit recovery uses the same callee context when rebuilding retained sets
from its sealed prefix CFG. A body-only query there would discard helper-call
transfers and could lose the owners needed by a later copy.
Observing element cleanup retains its dependency through the destination's drop,
but cannot extend a referent's lexical lifetime. Leaving the referent's scope
expires that dependency; an observing drop after that point is rejected. Passive
cleanup may release storage without reading its expired referents.
An unconditional whole-storage ownership transfer empties the source's carried
contents after preserving the transferred operands and result. Dormant cleanup
of the moved-from object therefore does not invent a dependency use. Conditional
or projected transfers remain conservative, and failure edges preserve possible
source contents; the destination still carries and checks its dependencies.
Body and persistent-storage loan verification can also receive the MIR program.
They reconstruct retaining call inputs from callee bodies when identifying
conditional shared dependency groups, just as they reconstruct direct assignment
inputs. A body-only query remains conservative: `MirLoan::carriers` cannot justify
an otherwise inactive endpoint. Changing or removing a callee store changes this
proof; the cached effect is not an independent contract. This does not bypass the
separate typed text-storage checks.

A generated `Drop` does not make a retaining summary incomplete when its exact
cleanup recipe's effects are private: every source destructor it runs writes
only the dying receiver or its own locals, with complete effects. Passive ordinary
records are checked against their exact nominal class and generated destructor
metadata. A polymorphic owner runs whichever complete object's cleanup it holds.
A MIR program is closed, so its selection is every concrete class instance that
is or derives from the owner's pointee view, and the owner's cleanup is private
when each of those recipes is. One implementation with unresolved cleanup keeps
every owner of its view conservative, including owners that never hold it. A
class with an unresolved base leaves every selection unknown, and a cycle back
to a view being proved stays conservative. Summary discovery and unchanged-program
reuse follow the same selected destructor bodies.
This describes absence of retaining writes only: cleanup execution,
loan validity and lifecycle verification remain separate. Replacement cleanup
can preserve the summary when its exact destination cleanup recipe, paired
assignment and private destructor effects are established. Program verification
still independently enforces the success-only commit order. Unknown cleanup
continues to prevent a complete retaining summary.

Source helper summaries also distinguish the dependencies of returned values
from loans merely read while returning. A converged return relation names
receiver/formal contents, or proves a known-empty set for a fresh value;
unknown return provenance stays distinct from both. Calls capture these actual
contents before applying any retaining writes. The return and store relations
converge together, so a helper returning a value through another helper can
feed a later retaining store without a nominal container or allocator exception.
A fresh construction without a represented loan similarly derives its contents
from checked constructor writes into the receiver. Merely reading a borrowed
argument to construct an owned field does not retain that argument. Unknown
constructor effects remain unknown; represented borrowed constructions retain
their independently verified loan and external-owner obligations.
The dependency graph includes helpers reached inside selected constructors
and typed cleanup bodies, so their summary changes also invalidate the enclosing
function. Discovering those bodies supplies no permission to execute cleanup;
the existing exact lifecycle proofs still apply.
Synthetic summary-entry tokens are added only when a formal has no existing
carrier relation; a local or unavailable loan must not be replaced with a
fabricated entry origin. Concrete flow keeps existing result loans authoritative. In the private
symbolic summary, a proved by-value return relation can identify its formal
contents even when the call also creates a fresh result loan with a direct
binding origin. Symbolic flow still computes the carrier state on each edge,
the completeness of effects, the retaining stores and the returned contents.
Individual reads, unavailable reads, reference paths at call inputs and exit
loan observations belong to concrete flow verification.

During lowering, a complete static source-call effect can attach the original
shared groups to an owned destination binding. Source groups are captured before
any destinations are updated. The destination keeps its previous owners as well
as the new ones, and the earliest surviving carrier scope owns cleanup. Reference
alias destinations still require additional resolution. Shared groups retained
by an actual store survive logical and conditional expression joins; ordinary
branch-local borrows do not acquire this treatment.

A getter that reads a checked element of a direct inline text-array field
exports that field's external-text relation. Both signature inference and MIR
return verification identify the field; the latter checks every index projection
against the declared array dimensions. Integer element getters remain ordinary
scalar returns. At a call on storage holding several shared owner groups, the
returned view retains every actual group conservatively, independent of the
runtime index. The caller's result metadata is refined from that actual retained
set. Verification reconstructs the set at the checked input stage, rejects
expired inputs and missing owners, and permits an ownerless result only when
that input is independently known empty. Reference aliases and more complex
retained field shapes still require their own complete propagation proofs.

General typed store admission beyond the checked receiver text writes above,
and general conditional replacement-loan construction, remain unfinished.
A retaining summary alone does not authorize a source store: the independent
text-origin, caller-retention and cleanup checks must also succeed.
An unsafe source-call marker does not erase a complete callee retaining summary.
Its unsafe-use obligation is checked independently. Lifecycle bookkeeping may
inherit that marker without invoking another retaining operation. Address
formation and pointer conversion computations can likewise preserve effect
completeness when canonical effects prove no write, allocation, destructor or
external invocation. Unknown calls and raw writes still require their own
modeled effects; unsafe syntax never supplies those effects by itself.

Explicit failure operations have a separate, exact non-retaining contract.
Their operand types, terminal/conditional shape, failure propagation and
registered failure-site outcomes must agree. Panic copies its message bytes
into the owned failure record rather than retaining the input view. This
allows allocation failure branches to preserve retaining-effect completeness
without treating runtime calls generally as harmless. Runtime invocation,
message reads, failure routing and cleanup effects remain unchanged; missing
or malformed failure metadata cannot establish this contract.

The owner-tracked raw-storage foundation uses explicit ownership operations.
`ObjectInitializeOwned(address, owner, value)` transfers a completed value and
retains its checked dependencies in the owner. The unsafe caller proves extent,
alignment, vacancy and that the owner controls the storage lifetime; the raw
pointer is never the lifetime root. Repeated initialization widens the retained
set rather than discarding owners from earlier elements.
Initialization consumes a completed value using the generated value-move
rules, including checked reference fields; it does not grant source-visible
raw relocation permission. The MIR verifier separately requires an available,
failure-free generated transfer. Uninitialized storage supplies layout only:
admitting a borrowed payload does not create a live object, retain its owners,
or make the storage copyable or movable.

`ObjectRelocateOwned(destination, destinationOwner, source, sourceOwner)`
transfers a live object into vacant storage using the same failure-free generated
value movement. Both owners are staged mutable references; raw pointers supply
addresses, not lifetime evidence. Carrier flow reads the source owner's retained
contents before widening the destination owner's set. It conservatively keeps
the source owner's dependencies, since other elements may still retain them.
The unsafe caller proves exclusive access, validity and nonoverlap, and updates
its initialized-element bookkeeping. Source object cleanup is retired by the
transfer; storage deallocation remains the owner's responsibility. This operation
is used by growable prefix storage to transfer its initialized elements into a
replacement allocation while retaining the external owners across growth.

Shifting within one owner cannot pass that owner as two simultaneous mutable
witnesses. The standard-library helper `relocate_within_owned_at` instead uses
separate uninitialized temporary storage: source to temporary, then temporary
to destination. Each step uses `ObjectRelocateOwned`; both moves are generated
and failure-free, and the temporary ends vacant. Insertion initializes the new
value with `ObjectInitializeOwned`. Erasure preserves the existing destruction
and suffix-cleanup bookkeeping. These compositions remain subject to native
integration validation; neither raw addresses nor nominal payload traits grant
permission to discard retained dependencies.

`ObjectBorrowOwned(address, owner)` is the shared read counterpart. Its unsafe
contract additionally requires every external dependency of the initialized
object to be retained by that owner. This is stronger than merely asserting
that a raw address remains valid. An opaque owner reference used by the read
receives a separate abstract Stored contents group; its Parameter loan protects
the physical storage. Independent verification reconstructs the contents
contract from the exact typed primitive and checks both edges. No source-visible
reference fields or container names are invented for opaque storage. Ordinary
raw borrow assertions do not establish this contents contract.
Static source helpers can forward this contract through an exact shared
reference parameter. Lowering seeds the candidate entry by following source
calls to the primitive. Body verification checks the local shell/content edges;
whole-program verification independently follows the exact callee signature
and formal binding to the primitive. A helper cycle or external declaration
cannot establish an opaque contents contract by itself.

At callers retaining several independent groups, shared contents verification
accepts both staged reference inputs and direct operator receivers. Direct
receivers use separately recorded receiver-only reads, not the union of every
call argument's loans. Alias reconstruction must identify the exact physical
owner. A matching shared parent loan protects that physical owner and is kept
separate from the live, read-only Stored groups for its contents; unrelated or
expired loans cannot satisfy the contents proof.

Copied record initialization uses the same content-group reconstruction as
assignment. A by-value copy retains every known external group, while a
reference binding retains the physical accessor loan. Function returns of such
copies require a separate publication proof: actual returned SSA values must
be typed copies with complete provenance, and each retained group must name a
caller-owned supplier admitted by the declared lifetime contract: the referent
of a shared reference formal, what a by-value formal's stored references reach,
or the receiver's own fields. Retiring the callee's bookkeeping capability does
not end the caller's referent. This distinction applies only at the value-return
boundary; ordinary reads and stores still require active dependencies.

A returned record local that was given a new value leaves the function in one of
two ways. If it holds one group, a Return loan takes that group over. Carrier
flow then does not treat the group's end as expiring the returned value, because
the Return loan protects the same owners until the body exits. Any other expired
group in such a value rejects the return. If control flow left several groups in
the local, no single loan can publish them: lowering asks the flow of the
finished paths for the set, and the return carries no loan. Each such return is
proved on its own by the copied-record rule above. A result with several
reference paths also needs the complete per-path proof. Lowering joins two
branch values by rooting their groups, as a replacement store does.

Three cases stay rejected because the groups do not prove enough. A call,
lambda or constructor that can write the local may leave a borrow of the local's
own storage in it, which no group shows. A formal whose referent holds borrows
may supply a result region with its own storage or with what it holds, and the
supplier list does not say which. A by-value formal with a destructor may change
what its references reach as the body returns.

Retaining copies in an outer carrier extends demand for their dependencies;
it does not extend directly borrowed local storage. Normal and failure cleanup
cap those dependency endpoints at the innermost direct owner's scope, including
fields of owners without destructors. Reference dereferences continue to use
their parent/dependency proofs. Reads of expired stored dependencies are source
lifetime errors, while explicit return-loan transfers retain their separate
publication rules. Focused LLVM O0/O3 regressions cover moved and cloned
containers, scalar and field owners, and rejection at either owner's scope end.

Retaining-effect summaries distinguish unsafe validity obligations from storage
writes. Shared-reference argument staging, borrow creation and borrow ending
may inherit an unsafe-call marker without invoking that call again. They are
non-retaining only when the canonical effects exclude writes, invoked code,
allocation, destruction and synchronization; raw-memory effects remain unknown.
This permits source-defined accessors to expose their checked return relations
without certifying arbitrary unsafe calls as non-retaining.

Owner-aware in-place construction is implemented and under integration. The
raw `object_construct` path still has no destination-owner witness and rejects
checked borrowed payloads. `object_construct_owned` adds an exact mutable owner
operand before constructor arguments; `std::construct_owned_at` exposes the
unsafe final-address operation. Constructor selection, argument staging and
LLVM invocation retain their ordinary contracts. Generated value transfers
publish the input's dependencies; selected constructors derive external inputs
from their verified body and map receiver writes into the destination owner.
Unknown effects cannot certify retention. Initializing from a completed value
and constructing at the final address remain distinct contracts.

Concrete parameter-pack elements retain separate identities in carrier flow
and formal effect summaries. An entry origin may name one checked pack-element
projection; mapping back to an actual argument verifies the concrete pack,
expanded signature and element index. It never treats an entire pack as one
argument. For a copied pack element with one shared reference field,
call-result lowering matches the normalized operand place, entry loan and
source field before relaying the dependency. The pack expression alone
cannot identify that owner. Return and cleanup checks still apply.
Focused MIR checks cover constructed borrowed-record reads and
independent pack-element retention. Concrete reference and text pack elements
receive entry loans independently of whether the wrapper returns a borrow;
body and program verification check their exact access and element identity.
Native copied-record and text construction passes owner-protection checks.
The owner-aware path also passes the existing non-borrowed selected-constructor
cleanup scenarios. Direct reference-field constructors now retain one or
several distinct input owners; native success and owner-protection cases pass.
Emplacement and use of its returned reference pass focused native tests for
text views and records containing shared references. A reference-bearing payload
that reads its owner in its destructor passes all six existing construction and
cleanup scenarios at LLVM O0 and O3, including constructor failure, argument
preparation failure, body failure, and failure during cleanup. The analogous
by-value text-field payload with a user-defined destructor is outside this
stage: ordinary construction requires ownerless text. Generic owner-aware
construction rejects forwarded text packs with GTI-S2045, including literals
whose ownerless status the pack contract does not represent. Supporting it later requires destructor receiver-field
escape contracts in both semantics and the independent MIR proof. The
reference-bearing cleanup profiles remain supported and tested.

Passive constructors with direct text fields now publish explicit MIR
`Initialize` stages. Owner-tracked construction can forward a concrete text
pack element into such a field when independent constructor and carrier-flow
proofs establish retention by the destination owner. Raw construction and
separate global escapes do not acquire this permission. Native tests cover
construction, copying a text-field record beyond its storage lifetime, owner
mutation rejection, and expired-owner rejection at LLVM O0 and O3. Physical
reference identity and abstract content entries use dependency capacity rather
than only static borrowed-state traits, since a record's actual text contents
can carry dependencies absent from those traits.

A by-value result with stored reference state retains both its checked physical
loan and the contents of that loan's source at publication. This applies to
source-defined adapters without recognizing library names. Expiration travels
with those contents; a new physical loan cannot revive an expired owner.
When a fresh, independently checked shared result loan covers exactly the same
external owner places, the copied value need not retain the input carrier's
older loan IDs as well. This equivalence applies only to live, parent-free,
unconditional groups without reference selections. Designated fields additionally
require the exact call's verified source-to-result field mapping, attached to
an actual input carrying that dependency. A temporary receiver's physical call
shell may likewise end after invocation when the result independently represents
its live external dependency under that mapping. Expired inputs and unmatched
field provenance remain explicit dependencies. A reference
to a scalar contributes its referent through the result loan; the scalar does
not contain a second borrowed value, so its parameter's temporary access
capability is not copied into the result.
This stage conservatively keeps the physical source loan in adapter-derived
element copies. Growth and source-scope exit remain rejected while such copies
are used; detaching that physical loan requires an independently proved
adapter-to-element content projection. Direct indexed copies retain their
existing independent-content behavior.

Loan-end derivation completes the first-pass CFG, including unshared failure
cleanup, before querying carrier flow. Unfinished invoke targets invalidate the
forward analysis and would otherwise force binding-wide conservative lifetimes.
The provisional body is discarded without verification; the second lowering
pass applies the derived endpoints and verifies its complete cleanup schedule.
Focused tests cover a copied shared-reference record releasing its physical
storage borrow, local whole-record replacement releasing the old owner, and
container element replacement while an independent old copy remains usable.
Owner mutation, expired-owner and live-alias rejection cases pass at LLVM O0/O3.
Overloaded assignment stages the accessor as a place independently of the
assignment expression's by-value result, including reference-bearing records.

`object_borrow_owned_mut` and `std::borrow_owned_mut_at` require a writable
address and an exclusive owner witness. Their physical result loan is mutable,
while the separate abstract external-contents entry remains read-only: access
to the storage does not upgrade the references held by its payload. Source
helper propagation checks the result access against the owner and reconstructs
the primitive contract through MIR. Focused LLVM O0/O3 cases pass for copying
text and reference-containing records through this operation, including owner
protection. Shared-element replacement and container accessor integration pass
focused tests; broader subsystem validation remains in progress. Exclusive
borrowed elements are outside the accepted shared-element scope.

This foundation is under integration: shared reads, wrapper propagation,
relocation and growable standard-library containers must all pass source and
native validation before growable borrowed storage is considered supported.

MIR derives a body's entry loans (what the caller lends it) from the
declared types of its receiver, captures and parameters: which carriers
receive one, its kind and access, the stored reference paths a by-value
carrier or referent holds (with the enum alternatives guarding each), the
stored dependency linking a reference formal to its referent, and whether
the loan is lifecycle-bound. The stored-reference inventory walks HIR class,
enum and closure instances. A semantic entry loan now only names the MIR loan
for later HIR facts and adds the later locals its carrier flows into; MIR
rejects a body whose semantic entries it did not derive itself.

A closure's capture dependencies are MIR's too. A borrowing capture lends its
input place, keyed by what it names (through a reference binding, the
referent that binding's loan protects; an enclosing closure's by-value
capture, that capture). A borrowing capture through a reference to a carrier
reborrows the shell and keeps the reference's existing stored dependency alive
for the lifetime of the closure. A local shell with a concrete `Stored` owner loan, such as a
view of an owner, a class holding a reference or a borrowing lambda, carries
the `Stored` loan protecting its owners rather than its own storage. Borrowing
it lends the shell as an owned local, with no parent, and adds each owner that
loan protects, prefixed by the capture's environment field and parented by
that loan, as a reference to the shell keeps it as its stored dependency. The
loan itself is evidence even when structural traits omit references stored in
dynamic contents, such as a vector of views. The program verifier derives the
owner list from the binding's own loan. A copied
reference keeps the loan it was copied from. A by-value capture that holds borrowed state carries every owner of
the captured value's loan, its fields prefixed by the capture's environment
field; copying reborrows those owners below the source's loan, moving
transfers them. A parallel scope keeps a task argument's loan exactly when
the task type holds borrowed state.

A payload construction's loan is MIR's as well. Each reference payload field
names its argument's referent below that place's loan; a by-value field
holding borrowed state carries every owner of its argument's loan (reborrowed
when copied, transferred when moved). Each path is prefixed by the payload
field and guarded by the constructed alternative. An argument proven to hold
a dependency-free alternative contributes nothing: a payload construction of
an alternative that stores no borrowed state, a local carrier MIR tracks
without a loan, a call that borrows from nothing under elision, or a callee
summary that names owners only under alternatives its by-value arguments do
not hold.

MIR also states each value's complete dependency set itself (`completeSet`):
a payload construction's owners in its constructed alternative, a local's
current set (from its initializer or last whole-value store), a by-value
formal's guarded entry owners, a field of a complete owner, and a call or
construction whose callee summary it instantiates over its inputs' sets
(`instantiateCallSet`, the lowering-time counterpart of the program
verifier's call reconstruction): each supplier is available, impossible
under the input's alternatives, or unknown, and the restricted result domain
gives the owners and alternatives. A place passed to a reference formal stays
below the borrow its call-input stage took. When the input is an unprojected
reference returned by a call, the producer retains the accessor's exact loan
and all of its owners. The staged input supplies the actual returned address.
A direct owned field projected from a reference formal instead supplies the
exact field place, even when the entry loan protects the entire formal.
A reference result read from a carrier binding reborrows the binding's Stored
group. A constructed carrier's owners hang below its published group.
These sets publish call-result loans, decide known dependency-free alternatives,
and annotate payload constructions, call results and local reads and moves.
The program verifier checks each annotation against its own reconstruction. A local's set after an `if` joins both branches' owners and
alternatives; a loop forgets every local set, a `switch` keeps only sets no arm
changed, and lending a local mutably forgets its set.

When several whole-value stores attach different loan groups to the same
binding, a read-only call borrowing that binding must use the group reaching
the call. The verifier follows the exact typed producer and checks its group
against executable store effects. Every incoming path must agree. A write,
an expired loan or an unknown effect invalidates the proof. The full list of
owners, permissions and guards must agree with the reconstructed value. A
compact constructor loan can omit its sole field path only when the typed
constructor proof recovers that path. A constructor retaining the call result
must observe the same live group and preserve all its owners.

A loan's carriers are MIR's own: a loan starts with the binding or formal
that holds it, and lowering each later transfer records its recipient.
Semantic carrier lists (the completed flow's later locals) are not read.

Binding loans are MIR's own too. A local initialized from a retained Stored
group is lifecycle-bound when its type is (a payload enum when any payload
is). The group names the type's single unconditional stored reference path
(base-free classes only) when its source is that path's referent, or when it
reborrows a parent from a binding without a Stored dependency of its own.
Each owner without a parent reborrows the group's Stored parent or its
reference formal's entry loan, and stores through the group's path when it
names none. An owner a call receives through a borrowed carrier passed
by value is named through that argument's Stored group: a copied argument's
owners become the group's source reborrowing the group, and a moved
argument hands over the group's own owner records (following the groups its
owners reborrow). A
reference binding to a carrier depends on the Stored group retaining that
carrier's references; a reference to a plain field reached through a carrier
keeps its parent's stored dependency. A shell-stored carrier depends on its
argument's group, or on the group retaining a loan-free argument's place (a
receiver). Which loan a reference binding carries is MIR's decision. A
result that borrows a named carrier's physical shell has no parent in an
unrelated `Stored` group protecting the carrier's dynamic contents. The binding
continues to carry that group independently while the result borrows its shell.
A read-only reference joins the held loan its referent is reached through as one
more carrier, taking no loan of its own, when that is a shared reborrow of
shared authority: the loan is read-only, or every reference holding it is
read-only (a read-only reference retaining a mutable call result). Such a
reborrow restricts nothing the loan does not already restrict, and the loan
stays live while any carrier is used; after Polonius, the new reference's
origin contains that loan and the reborrow adds none. The held loan is a
binding's current loan or an entry loan; a call result's referent reaches it
below its transient accessor chain, stopping at the nearest loan a binding
carries. Every other reference binding takes its own loan below the loan its
referent is reached through: a mutable reference, a reference through
exclusive authority, a reference through an entry Stored group or one that
designates field paths (a compact group is its single owner's loan and is
joined), a restored carrier reference, and an accessor chain with no held
loan beneath it, which the reference retains itself. A reference binding's
loan is MIR's own; MIR loans carry no semantic loan identity, and semantic
analysis keeps none: its per-binding dependency summaries
([Semantic Analysis](semantic-analysis.md#loan-flow)) never reach MIR. Entry loans are
seeded at every entry carrier site. A by-value carrier initialized by a value
that stores a reference to its shell argument, or that relays text a class
carrier holds through its own stored dependency, retains that shell argument;
a range protocol binding over a class carrier keeps the traversal's structural
loan instead, and only a cursor over a text view stores a reference to the
view's shell. A reference binding's source place is MIR's as
well: the place its initializer names, unless that place is reached through a
loan a reference binding carries, which names that loan's referent instead (a
parameter's entry loan excepted: the caller's referent is reachable only
through the parameter). A payload's place overlaps its enum subject's storage
and takes the subject's key, or, for a subject read through a reference
binding carrying a local loan, the key of what that loan borrows. A stored
reference payload selection is recognized from the extraction's own kind, and
an alias reborrowing a selection loan's referent selects the same reference. Which loan a by-value carrier binding carries is MIR's
decision as well (`carrierBindingLoan`), and it reads no semantic identity
either: the binding carries the loan its initializer evaluates to. A loan the
initializer produces, a call's or a construction's publication, is the
binding's own. It already names what the result borrows, below the loans it
was reached through, and it is not joined to the loan of a carrier whose
borrowed state it relays: a second loan on the same owner restricts nothing
the first does not, and each stays live while its own binding is used (after
Polonius, the result's origin holds the loans that flowed into it; which
binding names them is not a fact the checker needs). An initializer that names
a loan something already holds, a copied or moved carrier, shares that loan as
one more carrier; a value copied through a reference carries the reference
loan's stored dependency, the group retaining the referent's owners, rather
than the reference's loan on the carrier shell. So does a fresh loan that
reborrows nothing and names a place its own stored dependency already protects
(a text value relayed out of a stored reference field): it retains only what
that group retains. A loan on a carrier shell names no such place and stays
the binding's own. A consuming call or move that
publishes a lifecycle-bound loan for the same owner and parent as the
lifecycle-bound loan its moved argument held retires the consumed loan there.

Whole-value copying through a source helper is being integrated with the same
rule. `copiedReferenceParameter` independently checks every reachable normal
return: it must load a copy of the whole referent of one shared reference
formal, and actual returned dependencies must be that formal's abstract stored
contents. Matching parameter/result types or a declared lifetime relation alone
does not establish this fact. Such a call can carry the original external groups
without a synthetic result loan. Carrier flow reconstructs those groups at the
call, checks their expiration separately from the physical input reference, and
program verification requires this evidence before admitting the absent result
loan. Mixed return shapes, unknown contents and lifecycle-bound groups retain
the conservative path. This rule has no dependency on a library helper's name.

Retaining a reborrow from a named accessor result stops at the nearest held
loan; only temporary call results between that binding and the initializer
are part of the new chain.

When the hidden range owner binds a checked accessor-result chain below a
borrowed parameter with a stored dependency, it retains the returned range's
loan through traversal and cleanup. The parameter's shell and its stored
dependency can authorize different places; the cursor stays tied to the
selected range.

The range protocol is the one structural exception: a synthesized cursor
carries the traversal's loan, the held loan its own loan was lowered below,
because a child loan would conflict with the loop's own uses of the range
carrier. A cursor whose call stored a reference to the range shell (its loan
names the traversal's referent and keeps a stored dependency), the staged
cursor and element of a range over a formal, and a physical proxy protocol
binding keep the call's loan below the traversal instead. A retained group
takes its derived shape when it is lifecycle-bound, mutable, designates
fields, has a stored dependency, or reborrows a held loan (a transient
accessor result is not one, the held loan beneath it is); a plain read-only
single-owner group keeps its bare shape, which a read-only reference may
join. A reference binding's access is its reference type's, and
its parent is the loan its referent's place is reached through: a reference
binding's current loan, a receiver's or global's entry loan (its Stored entry
group only for a place reached through one of the root's stored references,
never for the root's own fields), or for a call
result's referent the call's parent (climbing past intermediate call results
that themselves reborrow an ancestor). A read-only carrier initialized from a
read-only origin loan reborrows that origin exactly when the origin protects
the carrier's referent place (`mir_detail::loanProtectsPlace`, the verifier's
own place containment; a Stored group protects only places reached through a
dereference past its source). A carrier that stores its borrowed shell
argument borrows it by MIR facts alone: through a reference formal's entry
loan it reborrows that loan's referent; through a local reborrow alias it is
rooted where the alias's chain begins, with the stored dependency protecting
what the shell references (a shared alias of an exclusive formal never stands
in for the formal); a call-result or by-value shell is borrowed in place.
Entry loans name their receiver, capture, parameter or pack-element place
directly from the entry site. A reference binding's source place is its
initializer's own place: a capture or global root takes its symbol's key, and a
reference binding read through the parent loan it carries names that loan's
Loan-rooted referent, keyed by the place the loan borrows (dereferenced when
that place is a reference slot) and the remaining projections; a call result's
referent has no derivable key. Lowering no longer rebuilds places from
semantic loan places.

A reference bound to an enum payload borrows the extracted field. Through a
reference carrier it reborrows the carrier's loan and keeps that loan's stored
dependency, never naming that loan as both parent and dependency. An object's
reference field is such a carrier when the object's Stored group names that
field; under a group with no field path (a plain read-only group keeps its
bare shape) the payload borrows the object's storage with no parent and
depends on the group. From a local enum it has no parent, and through a
reference result it keeps that result's stored dependency. A stored-reference extraction
instead records a reference selection from its MIR instruction: the payload's
path and type in the carrier's instantiated enum, guarded by the extracted
alternative, transferring the carrier value's group when the extraction
transfers. Its parent is the receiver's entry Stored group for a `this`
carrier, a Stored carrier's own group (none when a local carrier's reference
is copied), or the Stored dependency of the loan the carrier is reached
through; a transferring extraction has none. Its origin is the external
owner the selection protects: for an entry group, the group's source
projected along the carrier's field prefix and the payload path; for a local
group, the group's reborrowed referent (with a parent) or its source, or the
additional owner the path names. Each other owner the group designates along
the same path is a possible referent and becomes a dependency of the
selection. MIR loans carry no semantic loan number. A two-phase reservation and its unretained `CallResult` ancestry, a call-argument
loan, a lambda's captured-reference entry and a formal-pack element entry are
admitted by their MIR shape alone (kind, access, producer, parent, carriers,
escape and exact source place), and no rule pairs or counts MIR loans by a
semantic identity: per-element pack coverage is the exact entry-loan count.

A range loop's loans are the loans its hidden bindings carry: the range loan
is the one loan the range carrier holds (a consuming range owns its range and
has none), and the element and element-owner loans are the loans those
bindings carry. A reference bound to a yielded element keeps its exact runtime
address for subsequent field projections, even when its physical loan protects
the whole range.

A lifetime error that MIR finds in source code is a user diagnostic. It
carries the source span of the HIR value or statement involved and uses the
same diagnostic codes as the corresponding ownership errors, with the loan's
origin and its later use as related notes. `mirBorrowDiagnostics` in
`src/compiler/frontend.cpp` maps MIR rejections to them, and the LSP publishes
the same diagnostics. The `OwnerlessRequirement` rejection kind, which the
frontend reports as GTI-S2017 at the storage or call site, has no producer
since the text contracts were retired (L-OWN-02 phase 4). Missing producer
evidence remains a verifier failure rather than being treated as proof of
ownerless data. MIR types and
both backends see only erased types; lifetimes never change MIR shape, layout
or emitted code, so a lifetime-free program produces the same MIR as before
RFC 0004.

Intermediate optimizer verification can reuse structural checks for an unchanged
body from its verified input. Its carrier loan flow is still checked against the
current program: an unchanged caller can observe changed callee retention effects.
Whole-program result caching requires equality of the entire program.

Carrier analysis may reuse converged helper-call summaries within one
`MirCarrierAnalysis` session over an immutable program. Lowering uses a session
for the previous immutable program snapshot across its body-construction and
loan-end passes. The new output program is separate. Detached bodies are
analysed afresh on every query, including partially lowered join prefixes.
During a prefix query the lowerer has exclusive access to the unfinished body.
It temporarily seals open blocks as unreachable and rebuilds the use index
for liveness, then restores the open blocks and the previous index on exit.
This avoids copying the entire body for each join. Only the immutable
snapshot's callee summaries are reused. Each newly reached
helper graph reaches its fixed point before publication; cached unknown facts
remain unknown. The session ends with its lowering or verification pass and must
be rebuilt after any mutation to that immutable program snapshot. Standalone
queries still construct a fresh analysis,
including verifier tests that edit MIR at the same program address. This cache
changes analysis cost, not source permissions or runtime representation.

### Borrow audits hosted on MIR

MIR is the authority for two borrow findings that semantic loan flow used to
decide (RFC 0004 phase 2): the raw-pointer audit's "Raw access may overlap a
live incompatible checked borrow" (GTI-S2102, an audit warning that strict mode
promotes) and the cross-function persistent-storage GTI-S2045. Both
(`src/compiler/mir_borrow_audits.h`) read only MIR and MIR's own loan ends; the
frontend reports them from the program that covers every application body
(`mir_borrow_audit_diagnostics.cpp`).

`auditMirRawAccesses` (`mir_raw_audit.cpp`) runs per body containing a
`RawDereference` or `RawIndex` place. A forward fixed point over the body's
CFG tracks raw-address provenance: `AddressOf` names its operand place,
`Convert`/`Identity` copy it, `PointerAdd`/`PointerSubtract` widen a final
element index to any element, loads and stores move the provenance of every
pointer slot at or below the stored place (an exact single destination is a
strong update; a raw destination with several possible targets is weak), and
an aggregate, payload or constructed value keeps its operands' provenance
under an unnamed field. A reference binding's dereference resolves through
the loan it carries, and the pointer remembers that loan. The same pass keeps
the live loans: entry loans at entry, a loan from the instruction that starts
it until its `EndBorrow`, joined over predecessors. Each raw access (a
destination, operand or receiver place below a raw step, but not address
formation) is a finding when one of its possible targets overlaps the source
or an additional dependency of a live non-Stored loan that is not the
pointer's own loan or one of its ancestors, and either side is a write.
Each formal starts with its own pointee as provenance: a raw-pointer
parameter or capture exactly, any other parameter, the receiver and other
captures at every nested pointer slot. An access through a formal becomes the
body's summary instead of a finding, as do the globals and formal pointees its
result can carry (for a constructor, the targets it stores in the object). A
call of a summarized function, closure or constructor performs those accesses
on the targets its arguments, receiver or closure can carry and returns those
targets, so the summaries are a fixed point over the call graph. A closure
keeps its captures' targets, and a call input keeps its place's targets.

Effect, persistent storage and capture analyses collect function pointer
targets lazily once per traversal of immutable MIR. They include the assumed
targets from omitted application code and ignore tombstones. Each invocation
still checks target summaries and unresolved boundaries. No target list
survives the traversal or crosses an edit.

`auditMirPersistentStorageBorrows` (`mir_storage_effects.cpp`) shares the
persistent-storage effect closure of `verifyMirPersistentStorageEffects`: each
invocation's transitive same-thread global and thread-local accesses (an
unknown GTI target accesses every persistent symbol mutably) are checked at
the invocation's loan state by the body loan-flow engine. A rejection records the
conflicting storage symbol so structural verifier errors retain their internal
diagnostic. The verifier stops
at the first rejection; the audit retires each rejected invocation and checks
the body again, so every rejected invocation is reported. A `Drop` whose
obligations are not available on any path reaching it (moved out, transferred
or never initialized, per the body's lifecycle events) runs no cleanup and is
not an invocation: a by-value parameter moved into a field, or a local moved
into the result, does not reach its destructor's storage effects.

A finding is anchored at its instruction's HIR expression, its call site, the
local a scope-exit drop destroys, its statement, or, for an expanded pack
element with no expression of its own, the expansion's next source-bearing
instruction. A persistent-storage finding names the first transitive access to
the protected storage and the protected borrow's origin. Because a
persistent-storage conflict fails MIR verification, the frontend reports these
findings instead of an internal error when that verification rejects the
program.

### Shared failure cleanup

Function and lambda bodies share failure cleanup across failure edges. An
edge's cleanup is a sequence of steps: drops in reverse construction order,
loan ends and cleanup-boundary markers. Many edges end in the same steps. A
failing call and the failing destructor of the next owner both release the
same remaining owners. Lowering records each edge's steps as a plan while it
lowers the body. Once the body is complete it interns every plan by identical
suffix and emits each distinct suffix once. Cleanup then grows with failure
entries plus distinct cleanup transitions instead of failure sites times live
owners. The `stdlib_surface_json` fixture's `main`, for example, went from
61,225 blocks and 29,941 failure drops to 3,362 blocks and 145 drops.

In ordinary function and lambda bodies, a pending carrier destructor that
may observe a stored borrow uses the same failure cleanup schedule as a
lifecycle-bound loan. This includes generic storage that destroys its element
out of line. The schedule keeps the borrow through the observing drop while
respecting the local referent's scope.

**Representation.**
- A shared suffix is a *continuation* failure record
  (`MirFailureRecordKind::Continuation`). It has no producer and one parameter
  block, its entry, which binds the continuation as both failure parameter and
  active failure. The suffix's blocks carry the continuation as their active
  failure.
- A chain enters a continuation only through a `ContinueFailure` terminator,
  which names the continuation and its entry.
- Producer records keep their exact provenance: their Invoke, their parameter
  block, and the failure-record write the producer performs before reaching
  that parameter block.
- A continuation carries whichever producer's failure entered it to its
  endpoint unchanged, so a continuation's `PropagateFailure` propagates the
  original failure.
- A fallible drop in a continuation routes its own cleanup secondary as in any
  chain. The secondary is a producer record whose primary is the
  continuation, and it terminates at once.

**Verified contract.**
- Each record's own chain, from its parameter block, is linear. It follows
  ordinary edges and the normal edges of fallible cleanup drops, and has one
  endpoint: its `PropagateFailure`, or one `ContinueFailure`. Every block of
  the chain carries that record as active failure. Each record's chain is
  walked once, so a shared suffix is never walked again for every failure
  that enters it.
- `ContinueFailure` leaves primary cleanup only, never a secondary's
  termination block. It enters exactly the named continuation's entry, and it
  is the only edge that changes the active record, apart from an Invoke's
  failure edge. A continuation has no Invoke, one parameter block, at least
  one continuation edge and one endpoint.
- Continuations form an acyclic graph. Drops along any complete cleanup path
  stay in strictly reverse construction order across continuation edges. This
  is checked per edge against each continuation's memoized first drop ahead.
- The lifecycle dataflow joins drop-obligation states at a continuation entry
  and validates each shared drop against the joined state. A drop that an
  entering path already performed, or one whose conditionality differs, is
  rejected.
- Loan flow state must be equal on every edge into a block. A suffix is
  therefore shared only between failure edges whose loans left live after
  cleanup agree.
- Hosted-startup bodies reject continuations.

Backends emit `ContinueFailure` as a jump. The incoming failure is already in
the invocation's single runtime failure record, and the cleanup context
activated by the producer's parameter block spans the shared suffix.

**Lowering rules.** A step is shared only when its meaning does not depend on
the path that reaches it:
- A drop proved to retire a moved-from shell has no destructor on that path.
  It is shared only between failure edges that all have the proof, which walks
  back through every edge into the shared cleanup.
- A fallible call ends its temporary argument loans in reverse order in its
  own failure successor, after any provisional result loan. This prefix stays
  private so the following cleanup can join a shared continuation.
- A prepared call argument's drop stays private, because verification counts
  it along its producer's own cleanup chain.
- A lifecycle-bound loan's end stays private, because verification justifies
  it by the drop or failed producer before it on the same path.

Every step before a private step on its edge stays private too, and sharing
begins after it. A plan that shares nothing is emitted exactly as an unshared
chain. Cleanup boundaries are closed at the start and end of each emitted run,
so no boundary spans a join.

**Unshared shapes.** These keep one cleanup chain per failure edge:
constructor, field-initializer, static-field-initializer, destructor and
module bodies; the generated hosted-startup body; and edges whose remaining
steps are all private. These are lowering scopes, not language restrictions.
Normal exits share their own cleanup separately; see
[shared normal-exit cleanup](#shared-normal-exit-cleanup).

**Fallback.** If a body's shared schedule ever fails body verification,
lowering emits that body with one chain per failure edge. If a program lowered
with shared cleanup fails program verification, the program is lowered again
unshared. The corpus differential in
[verification](verification.md#shared-failure-cleanup-0402-2) triggers
neither.

### Shared normal-exit cleanup

Function and lambda bodies also share the cleanup of their normal exits:
each `return`, each `?` propagation and a void body's end. An exit drops the
owners live at it, newest first, and ends the loans its scopes hold. A body
with an early return after each owner used to emit returns times owners
drops. Exits now share that work, and normal exit code grows with distinct
exit states. With the synthetic early return after each of 80 owners, the
body's normal drops fall from 3,320 to 80 and its blocks from 7,440 to 1,040.

**Representation.**
- `walkScopeExit` is the one definition of the scope-exit sequence. An
  ordinary exit emits it as it walks. A shared exit walks it twice: first over
  a copy of the scope state to plan, then again to emit, so the plan cannot
  diverge from the emitted steps.
- Each unit of a shared exit is either a scope's loan ends or one drop with
  the loan ends that follow it. It begins a block, a *rung*, registered under
  the exit's remaining state: the carrier, plus the places still to drop and
  the loans still to end in each scope with work left. A later exit that
  reaches a registered state jumps to that rung and stops. Exits therefore
  form ladders whose rungs every passing exit shares.
- The remaining state determines every step the walk still emits, including
  the planned failure cleanup of each fallible drop. Everything else that
  emission reads is fixed by the eligibility rules below. So an exit that
  enters a rung also shares the rung's Invoke, failure record and planned
  cleanup.
- A returned value travels in a `Temporary` *carrier*, one per value type. An
  exit initializes the carrier before its own full-expression cleanup, and the
  ladder's tail loads it and returns it.
- The tail serves every exit that reaches it. Its reload and `Return`
  therefore name no source location, like
  shared failure cleanup. Debug information maps them to generated code
  rather than to the first exit that emitted them. Each exit's carrier store
  keeps its own source location.

**Eligible exits.** An exit shares only when all of these hold:
- the body has at least two exits;
- no temporary, pending owning result, return loan or constructor-published
  loan is live when cleanup begins;
- it shares at least one drop;
- it returns nothing, or a value of the return type that has block-parameter
  type: a scalar, enumeration or pointer.

Owning, class and borrowed results keep their own cleanup, because the C++
backend publishes them through proofs over their exact producers. So do
`main`'s implicit zero return, single-exit bodies, and every body kind outside
function and lambda bodies. A drop is shared only when its failure
propagation is its destructor's own summary. A drop proved to retire a
moved-from shell depends on the path back to the move, so it and every unit
before it stay private to the exit. These are lowering scopes, not language
restrictions.

**Verified contract.** No new verifier rule is needed. Every joined path must
satisfy the existing ones:
- The lifecycle dataflow joins obligation states at a rung. Exits sharing a
  rung have the same drops left, so each obligation the rung drops is active
  on every entering path. An exit entering a rung it does not match makes a
  drop's conditionality disagree with its path, and is rejected.
- Loan flow must be equal on every edge into a block, and exits sharing a rung
  have the same loans left.
- Each rung closes its own cleanup boundary. A fallible drop's boundary is in
  its Invoke continuation, before the jump to the next rung, so no boundary
  spans a join.
- A carrier is read only as a definitely initialized scalar place, so an exit
  that skips its store is rejected.

**Fallback.** If a body that shares exits fails verification, lowering emits
that body again with every exit destroying its own owners. If the program
fails program verification, it is lowered again without shared exits, then
also without shared failure cleanup. Lowering counts each fallback
(`MirLowerer::cleanupSharingStatistics`). The corpus differential in
[verification](verification.md#shared-normal-exit-cleanup-04211) triggers
neither.

Program verification also requires each function, constructor, destructor and
lambda body to retain its enclosing instance's exact body kind and return
type. Constructors and destructors return `void`. A well-formed body-local
return operand cannot authorize changing the callable's published result
signature. Backend
admission independently retains this identity check.

An implicit named return arrives as an ordinary HIR `Move`, so MIR emits the
same exact-place `Move` instruction and availability transition used for
explicit transfer. Return lowering then uses the shared pending-result
preparation, reverse cleanup, and publication path. MIR verification therefore
does not trust source spelling or add a second return-only ownership mechanism:
it requires the available-to-moved event, source obligation transfer, and one
final `TransferOut` publication already required for an explicit move.

Default expressions arrive as ordinary caller-side HIR values. MIR schedules
their `CallInput` checkpoints after written arguments, preserves the default
provenance bit, and verifies the trailing-suffix invariant against the complete
selected parameter list. Constructor initializers preserve their explicit
argument count alongside all expanded inputs. The production C++ emitter
therefore emits only verified MIR values and never emits a C++ default
parameter expression.

A valid HIR constant `sizeof`/`alignof` query lowers to an ordinary unsigned-64
`MirOperation::Literal` containing the retained frontend value; its source HIR
identity remains available as provenance. General complete-object constants use
the selected native representation. A program-level `native-object-layout` fact
survives semantic overlays, staged constexpr evaluation and result reuse, HIR,
MIR optimization and serialization, including queries erased before body
lowering. The C++ backend rejects that fact instead of silently consuming native
aggregate constants. Primitive and other previously supported bounded queries
do not set it. No new constant-execution operation is needed: staged MIR evaluates
the same retained literal, so early array extents and assertions keep their
existing semantic timing.

Early queries use resolved fields, concrete substitutions, enum alternatives
and lifecycle representation witnesses. Stored references and owning
indirection do not recursively demand their referents. The layout dependency
walk also checks generic class assertions in isolated semantic instance
contexts, reusing ordinary assertion analysis and its existing constant engine.
An open instance owns its own assertions, so an assertion can query its class's
layout without recursively evaluating itself. No object initialization or
unrelated generic argument instantiation is needed. Nested assertion queries
share a bounded instantiation-work budget and stop expanding after the first
resource failure; a depth cap alone would not bound branching invalid assertions.
Staged workers share that budget, and resource-exhausted speculative results
cannot enter the successful constant-result cache.
Checked size/padding
arithmetic in `object_layout.h` is shared with native record-layout verification;
native execution tests compare constant results with `ObjectSize` and
`ObjectAlignment` over unrelated user objects and library owners. A selected
inactive-drop pointer witness omits the physical active-state byte without
changing the semantic cleanup obligation.

Runtime object representation queries
are a separate contract: trusted declaration-bound `ObjectSize` and
`ObjectAlignment` calls preserve one concrete `objectLayoutType` in HIR and MIR,
with no runtime operands, parameter types, borrow origins or lifecycle events.
Lowering retains otherwise-unused queried class instances. Program verification
and backend admission share the exact complete-type/zero-input proof, rejecting
query metadata on other instructions. These operations are pure, removable when
unused, and target-dependent; scalar constant interpretation remains overdefined.
The C++ representation snapshot retains the queried type, and emission uses that
verified representation's native size/alignment. It does not reinterpret the
constant-query rule, source AST, or public library names. The public descriptor
and generic forwarding function remain ordinary source-defined GTI.
The eligibility predicate is a trusted private structural-constraint identity;
the ordinary public concept selects it through normal concept composition.

Each HIR program-constant substitution lowers into an exact per-body
`MirProgramConstantSubstitution` inventory row and a marked constant-producing
instruction, never a `Load` from not-yet-initialized program storage. Supported
positive scalar and enum values use exact literal/enum operands. A negative
integer uses one private magnitude literal consumed exactly once by the marked
`Negate` result. Verification ties the row, HIR value, constant, instruction,
type, uses, and source provenance together and rejects any competing unmarked
compute or storage load carrying that HIR identity. This preserves the semantic
later-storage proof inside the merged executable program-initialization body;
the initializer consumes the materialized constant rather than loading
not-yet-initialized program storage.

The inventory covers the substitutions lowering evaluates. A substituted value
that lowering never reaches, because control already left before its evaluation
point, has no MIR and keeps no row: statements after a `return`, `break`,
`continue` or never-returning call, and operands after a terminating operand
(`stop() + C`). Every value lowering does enter on a live path, as a value,
place or place dependency, keeps its row, so verification still requires its
one exact materialization and still rejects a reached constant read through
storage or another wrapper.

Receiver and value-operand lowering honor the same substitution before
considering the source expression's place category. A direct read-only
receiver, and any value read of an operand, initializer, argument or return,
consumes the constant value, including through transparent grouping and comma
expressions: semantics records the substitution on the name itself, so MIR
looks through `(C)`, `((C))` and `(effect, C)` to it rather than loading the
wrapper's storage place. Their dependency schedule preserves sequenced effects
and emits the constant exactly once. Actual storage borrows and projections retain the semantic boundary's
storage access and do not acquire a substitution merely because the binding is
constant.

`MirProgramInitializationPlan` is the pointer-free authority for the merged
`Module/0` schedule. Ordered unit rows retain even empty source units. Dense
step rows copy the exact storage kind, role, symbol, concrete static owner,
binding, storage place, entry block, storage `Initialize`, and either
`ImplicitZero`/`Constant` data provenance or the dynamic HIR statement,
initializer, and MIR full-expression identity. Every Module block is tagged
with its owning step. Verification requires exact plan/body coverage,
canonical storage places and publication, step-local CFG, strict program-
storage access order, substitution materialization, and dense transitions to
the next step or final `Exit`. Non-generic class static-initializer bodies are
distinct canonical empty shells after their storage moves into Module. Checked
dynamic initialization retains ordinary verified failure records and edges;
production emission and hosted containment consume that same schedule.

A never-returning call ends an initializer path exactly as it ends a path in a
function body: the call's normal continuation holds only lifetime bookkeeping
and ends in `Unreachable`. In the Module that terminator is legal only as such
a continuation, and a step's normal blocks must reach its boundary or one of
these ends. When some path of a step's initializer completes, as in
`flag ? die() : 1`, the step keeps its storage `Initialize`, full-expression
marker and boundary. When none does, as in `int G = 1 + die();`, the plan
records that step as `terminalStep`. It has no storage `Initialize` or
boundary, and Module/0 has no `Exit`. Every later step is unreached: it keeps
its storage identity and data provenance, so other bodies still name its
storage, but owns no block, entry, `Initialize`, full expression or local, and
none of its storage is ever published or cleaned up. A terminal call that
fails, such as `std::panic`, reaches hosted containment through its ordinary
failure edge, which cleans up the earlier completed steps.

`MirClassInstance` carries the selected `[[c_abi]]` record size, alignment, and
ordered field offsets. Program verification checks that this metadata is
structurally complete and within the record bounds; deterministic printing
exposes it for audits. C ABI unions retain zero offsets and a union-layout view
derived from the same semantic computation; verification rejects disagreement
in size, alignment, field identities, types or field layouts between those
views. Existing verified union field places and load/store operations own
execution; ABI opt-in adds no new body operation or recursive emitter path.
Passive ABI result copies include unions inside source wrappers. When a call
result has a verified placement slot, publication uses that slot even when the
result is also a passive ABI value; raw value assignment and placement-factory
publication are mutually exclusive emission choices.
MIR does not contain a native-layout instruction.

Floating literals lower as ordinary `MirOperation::Literal` values tagged by
their semantic `float` or `double` type. The verifier requires the retained
`BinaryFloat` format to match that type, and deterministic printing uses
`f32:0x........` or `f64:0x................`. MIR contains no LLVM floating
representation.

Integral enums retain a program-level table of
their declaration identity, source unit, and exact underlying integer type.
The `EnumUnderlyingValue` call consumes one already-staged enum value and
produces exactly that integer type, with no failure, loan, or cleanup effect.
Verification and backend admission reject payload enums, missing identities,
inexact result types, and altered parameter shapes. Formatting uses this
general operation through source-defined library policy.

Payload-enum construction and pattern extraction lower as distinct typed HIR
values and `MirOperation::PayloadConstruct`/`PayloadExtract` instructions with
the semantic enum, variant, field index, and ordered operands retained. An
exhaustive payload switch carries that semantic fact in HIR; MIR terminates its
otherwise-required unmatched CFG target with `Unreachable` instead of
inventing a path to the switch exit. MIR additionally carries the exact
pointer-free payload lifecycle table. Construction transfers each active class
operand obligation into the selected alternative and arms one enum obligation;
normal and failure cleanup therefore drop only the active alternative exactly
once. Whole-value move construction and the adjacent Move -> Replace -> Drop
assignment schedule transfer that obligation without copying or duplicating
active state. A switch or extraction over a named place read-borrows the owning
enum place, and its extracted fields are immutable copies, so move-only fields
admit tag-only matching or a borrowed binding there. The borrow applies to an
enum that owns cleanup, to one whose folded traits forbid copying, and to one
an arm binds by reference. A cleanup-free alternative can still hold a
move-only field, which makes the enum move-only without giving it cleanup.
Only a copyable passive enum is read through a copied subject value.
Program verification rejects any `Copy` operand, in an instruction or a
terminator, that names a payload enum whose folded traits forbid copying, so
such an enum is only ever borrowed or moved.

The read-borrow transports only the place's address, so when that place selects
a fixed-array element no `Load` performs the bounds check. Subject lowering
therefore finishes each selection at its checked `AddressOf` prefix, with the
exact semantic bounds origin and `Invoke`, before the `Switch`, as for an
address-only call argument. Program verification requires, for every `Index` in
a read-borrowed switch subject's place, that the successful edge of the checked
`AddressOf` over the place prefix ending at that index dominates the reachable
switch.

A field projection performs no bounds check either, so a field read or store
below an element selected at a run-time index, as in `points[i].x` or
`points[i].x = 7`, finishes that selection at its checked `AddressOf` before
the access, and the field `Load` or `Assign` carries no second bounds origin. A
whole class element copy (`Point copy = points[i];`) uses the same prefix,
because its consumer constructs the copy from the element place; a scalar
element `Load` keeps its own checked read. A constant index keeps its static
bound proof and no run-time check. Program verification requires, for every
run-time `Index` that a field projection follows in an instruction's place,
that the successful edge of the checked `AddressOf` over the place prefix
ending at that index dominates the instruction.

A consuming switch first initializes its hidden subject binding from the
subject value, reparenting the subject's temporary obligation into the
binding's obligation, and registers that binding with the enclosing scope's
failure cleanup, so a failure while the subject's other temporaries end drops
it once. A borrowed-carrier subject adopts its active Stored dependency
group, which the switch transfers to the selected payloads; when another
binding still in scope carries that group, lowering rejects the switch
(GTI-S2067) instead of retiring the group under it. The `Switch` terminator
then read-borrows the binding. Every arm retires it at entry, after its
entry-ended loans and before its first statement, and no scope drops it
again. A binding arm emits one `PayloadExtract` per field whose operand is a
`Move` of the subject binding place, each followed by its binding's
`Initialize`; the final extraction alone carries `TransferOut` of the
subject's obligation, so the drained enum is released without a second drop
of moved fields. Any other arm emits an ordinary binding `Drop` of the
subject. Program verification requires each consuming extraction to read a
projection-free binding of the exact enum type, to be entered only through the
matching variant edge of a switch over that same place, and to be preceded
only by `EndBorrow`, the arm's earlier extractions, and their binding
initializations. The arm's extractions cover every field of the variant
exactly once, no extraction follows the transfer, and the transfer appears
exactly when the subject owns a drop obligation; lifecycle flow then proves
the obligation is retired once on every path.
An observing switch over a carrier that stores several external references
selects each `auto&` reference with the carrier's Stored loan as parent. A
selection of the carrier's primary owner sources a place rooted at that loan.
A loan-rooted place always names the primary referent, so a selection of one
of the carrier's additional owners sources the owner place the carrier already
materialized for that dependency (the referent of a reference-typed owner).
Verification rejects a selection that claims the primary owner for another
field's referent.
A reference result names its referent through its call's loan, so an
observing switch over one read-borrows a place rooted at that loan. That loan
and the uncarried accessor results it reborrows outlive the subject's full
expression: the `Switch` and each arm's extractions read through them. Each
arm owns them, ending them at entry in a tag-only arm and after its payload
bindings otherwise, unless a reference binding sourced under them keeps them
until the arm's scope exit; the unmatched edge ends them before the exit. An
extraction is therefore not their consumer. The subject place takes its
overlap key from the owner its loans borrow, the place an arm's payload
borrow also protects. Ending such a loan before the `Switch` is a use after
the borrow ends.
The bounded direct callable schedule uses those same obligations for argument
preparation, parameter entry, direct result placement, success activation, and
defined-failure cleanup. No AST or HIR expression is re-emitted to manufacture
a payload-enum call boundary.
Concrete owning enum pack elements use the same ordered owning-parameter
classification as direct enum inputs. HIR retains one copy/move input and one
lexical drop obligation per expanded element; MIR stages and transfers those
obligations through ordinary calls and construction. No pack-wide ownership
container or backend-specific enum forwarding rule is introduced.

For an admitted ordinary direct field, MIR retains the existing class
initializer and lifecycle schedule. A payload construction's value-rooted enum
obligation is reparented into the field's `ConstructionRollback` obligation at
the exact `This.field` initialization. Normal constructor completion transfers
that rollback obligation into the class field schedule; a failure preserves
the reverse-order rollback edge. Generated containing-value movement uses the
ordinary class schedule, while direct mutable-field replacement requires the
verified Move -> Replace -> Drop chain and leaves the class field schedule as
the sole eventual cleanup authority. The verifier rejects a missing,
duplicated, reordered, or retargeted publication; no backend field spelling can
create this permission.

Valid passive unions retain their checked size, ABI alignment, and ordered
field layout on semantic, HIR, and MIR class records. MIR does not infer an
active field or add a union operation: member access remains an ordinary place
operation carrying the frontend's unsafe classification.
Their verified generated movement is failure-free, including when composed
inside another passive record. A fixed-array aggregate of staged copyable
passive records constructs its final storage directly in MIR operand order.
Its lexical result/binding tokens and exact publication remain mandatory, but
no active per-element cleanup is invented. Named inputs are copied when their
MIR Loads execute; native default construction is not used as SSA staging.

Each defined integer operation lowers as an ordinary call with one of nine
exact intrinsic identities. Its effect-table entry is speculatable, removable
when unused, reorderable, non-trapping, and free of memory, ownership, and
user-code effects. Checked-result overflow is an ordinary error-state value,
not a MIR failure edge. These facts apply only to the explicit standard-library
operations; checked built-in arithmetic keeps its failure effect. MIR records
and verifies the selection but does not derive arithmetic mode from the public
function name.

`verifyMirProgram` is the fail-closed composition facade. Its explicit
component mask must contain body-local verification, cross-body/program
contracts, and effect summaries; an incomplete or unknown mask is rejected.
Body-local verification checks identity ranges, definitions and uses,
terminators, call/constructor and synchronization metadata, native-linkage
invariants, value availability, reachable loan state, and lifecycle state.
Program verification owns program-entry adapters, cross-body callable and
lifecycle contracts, generated inventories, initialization, and hosted
startup. The separate effect service derives and checks the closed failure
summaries. It
also requires each lambda instance's exact type to reproduce its declaration,
result, parameters, and captures, and requires callable targets to match that
full type. Same-shaped closures from distinct enclosing generic instances are
therefore not interchangeable. Function-item instructions receive the same
cross-body exactness check against their concrete namespace function row, so
matching native representation cannot make distinct `FunctionId` values
interchangeable. It rejects an adapter
identity on an ordinary or no-argument function, a malformed owned-argument
entry shape, and multiple MIR entry points. A value use in its defining block
must follow its defining instruction. A reachable cross-block use must be
dominated by the definition; this includes values referenced through place
roots and index projections. Current MIR has no block-parameter values: every
`MirValue` has one instruction definition, while constants, parameter
bindings, and entry loans use their own representations.

The program verifier additionally rejects synchronization operations when
`MirProgram` selects the default single-threaded profile, except for exact
compiler-trusted private thread, atomic, or mutex synchronization intrinsics in
a body carrying the lowering-owned dormant-wrapper marker. Such a body exists
when the lowering scope includes unreached compiler-trusted declarations; it
has no task adapter or executable use and public use remains
rejected by semantics. A thread-spawn operation still requires the concurrent
profile and one exact task adapter. Target `threads` capability and public
wrapper availability remain semantic/source-library authority. Atomic and
mutex records are now consumed by the shipped `<std/atomic>` and `<std/mutex>`
slices; unrecognized or forged records still fail verification rather than
selecting native behavior.

The owned-entry append target is a module-root call edge for reachability and
dead-code decisions even though it is not represented by an instruction in the
user function body. A pass may rewrite that edge only while preserving the
verified owner, return, parameter, linkage, and entry-kind contract.

`computeMirDominance` exposes an immutable GTI-owned result in block IDs. Its
compiled implementation validates the CFG, copies it into a private snapshot
with stable node addresses, runs LLVM's generic dominator calculation, and
copies only reachability and immediate-dominator IDs into the result. It is a
fresh full computation: neither the result nor the verifier retains pointers
into `MirBody` or the private snapshot.

The snapshot adapter has a private `printAsOperand(llvm::raw_ostream&)` hook
because LLVM's generic dominator implementation requires it for diagnostic
printing. This does not make `raw_ostream` GTI's MIR-printing abstraction;
public headers remain LLVM-free and `MirPrinter` remains GTI-owned.

M-OWN-02 maps each carried semantic/HIR key to body-local `MirPlaceId` metadata
and preserves constant index values independently of the SSA value that
computed an ordinary index. Its verifier runs a sparse
available/moved/uninitialized state-set fixed point over reachable CFG edges.
Local binding storage begins uninitialized, parameters begin available,
initialization activates a local lifetime, and drop returns the root to
uninitialized for roots that participate in an explicit move. Because a
lexically dropped binding spells every scope end as a drop, its
re-initialization requires definitely uninitialized storage; a trivially
dropped binding leaves scope without any MIR instruction, so a moved or
conditionally moved loop-local may still carry moved state across the back
edge and its re-initialization at the declaration is accepted from any prior
state as the implicit scope end. The sparse
fixed point does not impose lifecycle state on unrelated legacy MIR places.
Moves require an exact available key, element assignment restores that key,
ancestor uses observe moved descendants, and different constant elements are
disjoint while dynamic selections remain may-alias. Branch and loop joins use
state-set union. A mismatched domain, forged move key, missing restoration, or
unavailable operand makes the MIR candidate invalid rather than producing a
late source diagnostic or relying on generated C++ behavior.

Member stores retain their semantic `Reinitialize` event. A checked-arrow
store lowers its selected access call separately from the field assignment,
preserving the assignment operation and the exact call-result loan. A
checked-arrow member call is split the same way in HIR. A trusted builtin member
whose receiver semantics normalized into argument zero, such as a text-view
iterator factory, receives that access call's reference result as argument
zero rather than the written object. Reading an
owner handle does not read its pointee's moved fields; accessing those fields
or moving the whole owner still requires their availability.

Lifecycle events can prove a drop obligation definitely moved. Retiring that
shell cannot invoke the source destructor, so lowering omits its otherwise
conservative destructor-failure edge. When the drop's own block leaves the
obligation untouched, the proof follows invoke edges back to the obligation's
last event: from an invoke's success or failure continuation to the invoking
block. That covers a by-value parameter moved into a construction and retired
after it. Lowering creates each continuation with that single edge, so the
proof gives the same answer while the body is still being built. A block
entered any other way may later become a merge or loop header, so the proof
stops there, as it does at the entry, a cycle, or a conditional, tombstoned or
re-initialized move. An invoke's success lifecycle applies only on its success
edge, as in lifecycle verification. Lowering, program verification and the
backend share this one query, and verification replays it before accepting a
non-failing drop. The proof does not eliminate the shell's explicit drop.

The private unique-owner borrow intrinsics are local failure detectors, just
like checked storage reads. Both read-only and mutable access require one
`Invoke` edge before reference publication. The operation-specific verifier
checks the staged owner, pointee type, result loan/access, and one
`empty_owner_access` outcome with the semantic dereference/member-access
detail. Failure follows ordinary loan ending and reverse owner cleanup;
callers propagate the original record without re-siting it.

Scalar unique allocation likewise requires a local `allocation_failure` /
`unique_owner` detector, but no exhaustion `Invoke`. The operation either aborts
or completes and arms its owner obligation directly. Independent
verification checks its scalar pointee, zero/one exact initializer, result,
absence of constructor dispatch, and failure metadata. Named native callback
values are passive ordered by-value inputs, including expanded packs; an
ordinary callback parameter may also receive the already-admitted null value.
Native invocation uses the separate exact-signature call contract below; null
transport does not make invocation safe or admit foreign-thread entry.

Class unique allocation evaluates and prepares arguments first, then issues
`AllocateObject`. Its allocation outcome aborts without argument cleanup;
completion directly arms one `ObjectAllocation` obligation for unconstructed
storage. The immediately following allocation intrinsic call
retains the exact constructor target and normalized constructor-failure effect,
transferring prepared arguments only at constructor entry. Constructor failure
drains the raw allocation without invoking a pointee destructor; successful
construction activates the ordinary owner result and immediately transfers out
the raw-storage obligation. The independent protocol verifier rejects foreign
uses, loans, aliases, detectors, lifecycle events, and reordered publication;
ordinary lifecycle dataflow additionally verifies path-wise cleanup.

The C++ backend implements raw storage with matched aligned allocation and
deallocation and publishes a native owner only on success. Copied and moved
class inputs are materialized in MIR lifetime slots before allocation, not
deferred until constructor entry. Fallible construction retains the bounded
constructor rollback proof. Each field rollback executes at its MIR `Drop`,
then recreates only the proved observation-free native empty state. This keeps
field cleanup ahead of earlier-created constructor parameters; deferring field
cleanup to caller-side object destruction would reverse that order. The caller
then destroys only the unpublished representation. A source destructor remains
disarmed until constructor success. The proof of empty fields for body-ordered
parameter publication is distinct from permission to create an empty value of
the whole class: the latter additionally requires a complete cleanup recipe,
generated move assignment, recursively empty-representable fields, and explicit
guard disarming in the private tag constructor. Broader
rollback retains its existing structural admission. Targetless generated
copy/move and trivial generated default construction share this protocol;
independent verification checks the class's special-member policy and requires
a selected constructor schedule when default fields/bases need one.

`DefinedFailureOperation::mayUnwind()` distinguishes contained failures from
allocation-only terminal outcomes without erasing their canonical sites.
`mayAbortAllocation()` identifies detector-time reporting before publication.
Mixed-outcome operations retain their non-allocation failure edges. Unknown
outcomes stay conservative and are rejected by ordinary metadata verification.
Allocation remains an optimizer effect/barrier unless a transformation proves
the applicable process-elision rule; absence of a cleanup edge is not purity.

The current `MirPrinter` schema includes each body domain, carried place key,
constant or dynamic index metadata, ownership event, complete cleanup-relevant
class lifecycle shape,
exact class/lambda cleanup descriptor, typed drop obligation, call parameter
roles, full-expression and lexical cleanup-boundary tables, and lifecycle
event, so deterministic snapshots observe the same facts the verifier consumes.
It normalizes every nonzero
process-local snapshot generation to `1`; body/revision and all structural key
data remain exact.

`MirCanonicalPlace` remains for the older loan/carrier normalization and
checked-dereference verifier paths. Its index comparison now retains constant
and dynamic-selection metadata, but replacing that normalization with a
single key-producing loan transform is outside the bounded fixed-array slice.
Explicit numeric, bool, char, plain-enum, and non-borrowing cleanup-free class
constructor-field initializers
carry an `Initialize` into the exact This-rooted field. The initializer value is an
ordinary instruction operand, so optimization sees its publication use.
Program verification requires exactly one matching stage and full-expression
boundary; constructor metadata cannot stand in for a missing write.
An owned synthetic temporary returned by a Move publishes at that Move, then
retires its disarmed native shell at the adjacent exact MIR `TransferOut`.
It does not acquire a second semantic drop; named locals retain their existing
moved-from cleanup schedule.

An explicit stage also suppresses metadata-derived publication from every
sibling MIR record of that source initializer. Increment and assignment
expressions may retain a discarded assignment result alongside the scalar
value actually consumed by `Initialize`; that bookkeeping record must not
introduce a second field write or an invented native temporary. Checked
arithmetic still precedes the source-place write and field publication, so
overflow leaves the source unchanged and rolls back only completed fields.

Partial-construction rollback is represented for ordinary constructors: a
class field completed from one owning constructed temporary is an explicit
`Initialize` stage that reparents the temporary's obligation into a
`ConstructionRollback` obligation on the exact This-rooted field place; every
defined-failure edge of the constructor body drains the armed set in reverse
stage order behind one failure cleanup boundary, and normal completion
retires it by transfer to the caller. Normal completion follows the body's
scope-exit drops: a failing body-local destructor is a defined-failure edge
of the constructor, so its drain still rolls back every completed field
(lang-gti-official/gti#198). A constructor that
silently transfers any subobject into `this` without arming rollback (the
owned-parameter and other unstaged initializer forms) routes no
defined-failure edges at all — the lowering decides body-wide before any
edge is placed and the verifier holds the matching body-wide rule — so lowering
does not claim recoverable propagation for checked operations in that body.
Their terminal operation remains part of the verified MIR body rather than an
alternate source-tree authority. A prepared argument handed to an ordinary
call is not an unarmed subobject transfer. Its `PreparedParameter` obligation
remains caller-owned until invocation; the ordered-call verifier binds its
single `TransferOut` to that exact call. Nor is a completed owning result
passed directly as a by-value argument of a call or ordinary constructor, with
no prepared-parameter shell: the place its `Value` obligation drops is exactly
one of that invocation's value operands, and the callee owns it before it can
fail. A member initializer such as `held(holder(make(ok)))` therefore keeps
the constructor's failure routing. Constructors and field-initializer bodies
retain failure routing across these calls. The status-constructor
representation also admits the existing class-result argument staging slots:
if a later argument fails, their ordinary MIR drops run before completed-field
rollback, with the same secondary-failure edges as in function bodies.
Owned-parameter class fields stage the same way: the
moved value's obligation reparents into the armed rollback obligation, so
those constructors keep routing failure edges, and every constructor failure
edge drains temporaries, scope bindings, and armed rollback obligations as
one globally reverse construction-ordered sequence behind a single failure
boundary. Unique-owner fields stage the same way as class
fields, and per-instance field-initializer bodies participate fully: their
owning declaration initializers arm rollback on the field's binding place
(their place domain roots fields in bindings rather than `this`), they route
defined-failure edges under the same body-wide unarmed-transfer rule, and
the emission analysis treats a fully armed body as carrying its complete
construction schedule. Both the instruction verifier and the checked-integer
contract verifier decide routing once per immutable body during their pass.
They still check each instruction and failure record independently.
Initializer bodies may also evaluate lexical locals inside scoped result
regions. HIR exempts only exact program-storage and declared-field binding
identities from lexical obligations; those locals retain ordinary `Binding`
obligations and region-scope cleanup in MIR. A field-initializer rollback must
name an exact field from its owning class catalog, never a local merely because
it shares the initializer body or the field's type.
Each module initialization step separately inventories its lexical binding,
symbol and canonical place identities and nested full expressions. The C++
backend consumes that verified inventory to declare ordinary function-local
carriers inside the initializer function; only persistent plan bindings name
global storage rows. A step with lexical execution uses complete MIR body
emission, never the passive expression-only storage schedule.
A source constructor receives every unoverridden,
active-cleanup field completed by that schedule as an initially active
`ConstructionRollback` on the corresponding This-rooted field place. Program
verification requires a unique matching field-initializer obligation with the
same owner, field identity, type, and cleanup descriptor; an explicit
constructor initializer suppresses the default entry obligation. The
constructor then drains those fields on failure or transfers them to the
completed object on success without a backend reconstructing source
initialization. The C++ spelling consumes these field drops in place and restores
empty native fields, rather than deferring their observable cleanup beyond the
MIR schedule.
This rollback needs empty-state construction, not assignment into a live
field. A source destructor therefore does not exclude an otherwise eligible
owner containing a construction-only field. Fresh owning arguments use the
same verified prepared-parameter slot and exact transfer into a selected
field constructor as named moved arguments.

The base-subobject family uses one `InitializeBase` after its exact typed
argument values. A fallible selected constructor has an `Invoke`; a
failure-free constructor or passive generated default arms the rollback token
at the instruction itself. Scalar parameter reads and literals are supported
base arguments, including derived constructors with owning fields and declared
base/derived cleanup bodies. Both trivial-cleanup and owning bases carry the exact
base cleanup bit in their rollback descriptor. The bounded source-free
generated-derived HIR constructor lowers through the same body schedule; it is
not a native-only default constructor or a terminal containment adapter.
A base that fails is not armed in the derived body;
later derived failure drains the completed base last, while successful
construction transfers its obligation to the enclosing object. Independent
verification binds the exact base relation, constructor, arguments, place, rollback type,
activation and retirement, and forbids aliases or ordinary
value/borrow uses of the base place. Base success must dominate both derived
field publication and observable field-argument evaluation. The verifier follows
SSA and place dependencies, including scalar joins and their controlling
conditions, using existing MIR effects to allow only harmless preparation before
the base. Selected generated base constructors retain their exact executable
target; targetless native defaults cannot satisfy a required generated schedule.
Every selected base initializer's generated-default flag must match the selected
constructor, including when the derived constructor is explicitly declared.
Base-argument cleanup and borrow eligibility use concrete class and enum traits.
An argument value can carry a transient dependency even when its passive
parameter type carries no stored reference fields. Direct parameter forwarding
retains that distinction: its entry-loan-backed load precedes `InitializeBase`,
and the entry loan must remain live through the base call. Verification checks
the exact formal, source place, load and unsuspended entry loan; an early loan
endpoint cannot be hidden behind the loaded SSA value. The base itself still
cannot retain borrowed state. This permits forwarding a dynamic text view into
an owning base constructor without mistaking it for a borrowed base object.
An exact incoming reference formal can also forward its address into the
selected base reference formal, with the same referent and compatible access.
The referent is a passive scalar, or a class or enum object that the type
catalog records as holding no borrowed state of its own; this includes owning
classes, payload enums, polymorphic classes and interface views. Its
`CallInput` names the constructor-initializer ordinal and has no ordinary
HIR call-site identity; it appears at its source-argument position and
`InitializeBase` is its sole argument consumer. Other arguments in this bounded
reference family must be inert literals or direct incoming passive scalar
formals. Effectful, failing, terminal, or owning later arguments remain valid
source but need the fuller ordered prepared-input protocol before native staging.
No terminal-abandonment relaxation is implied. The
source seal binds the runtime dereference place to the exact HIR formal, not
another same-typed parameter. A mutable formal retains its existing entry
`Parameter` loan and permission; no replacement loan or endpoint is invented.
The complete argument family is checked before publishing any such input, so
a later unsupported owning argument cannot leave partial staging or a false
constructor-state anchor. These MIR facts do not extend C++ backend admission.
Interprocedural effect analysis follows
the selected base constructor, so its allocation, memory, and other effects
remain visible in the derived constructor's summary and to the optimizer.

An owned base argument uses the ordered prepared-input protocol that calls
already use. Its formal is an owning class, a payload enum or a closure, and
the argument is either moved in from a derived parameter or created in place
by a temporary or call. It moves into a prepared parameter through a
`MoveValue` `CallInput` that names call site 0, the constructor-initializer
ordinal and the source-argument index. The `InitializeBase` alone transfers
each prepared obligation out, as an ordinary construction does. Until then the
derived constructor owns the prepared parameter, so a later argument that fails
drops it once. Once the stage begins, the selected base constructor owns it,
so a failing base drops what it received and the derived failure edge drops
nothing twice. A moved-from derived parameter is never dropped again.
Scalar arguments beside owned ones stay direct operands. These stages arm the
ordinary base rollback and route failure edges; they are not unarmed subobject
transfers. Construction still follows section 4.2.3: base arguments, then the
base, then derived fields in declaration order, then the body.

The ordered-invocation checks cover base stages as they cover calls. Each
owning input needs a distinct `PreparedParameter` obligation that the stage
transfers exactly once, and inputs precede the stage in order. Program
verification binds each prepared input to its exact stage, index, HIR argument
and type. The type catalog, not a value's own traits, decides that a formal
owns cleanup, so a value claiming trivial traits cannot stand in for the
prepared parameter. Some base arguments remain unstaged: an owned argument
beside a reference formal, a reference formal whose referent holds borrowed
state, a borrow carrier passed by value and an array of owning elements passed
by value. Such a body has no `InitializeBase`, and the native backend refuses
it as `UnstagedBaseInitializer`. The C++ backend does not represent staged
owned base arguments or forwarded class and enum references; those programs
remain native-only.

The C++ backend fuses observation-free scalar parameter/literal prefixes into
the exact native base initializer, including passive text-view parameter loads,
using its status overload when fallible,
and branches on the retained result before executing derived MIR. Checked
arithmetic, scalar calls and control flow instead execute in an admitted
pre-native-base partition of this same verified body. The immutable body plan
records the exact stage/CFG and scalar values/places crossing into the remaining
schedule; a private delegation carrier retains arguments, mutated scalar
parameters and the original failure record. Global effects are never restored
from a snapshot. Prefix failure disables the passive base gate, so no source
base constructor or destructor runs before successful preparation. Neither path
reconstructs source expressions in a native initializer list.
This preparation family does not transport owned/borrowed inputs, generic
carriers, or recursively owning/nested base shells. Supporting them requires
frame, loan, transfer and inactive-shell evidence.
Passive field defaults include plain read-only enum values. For the selected
aggregate schedule, observable base cleanup runs at the explicit MIR `Drop`
and returns its secondary record before the caller tears down the empty native
representation. Other admitted base rollback finishes when the allocation
caller destroys the unpublished native object. That deferral is bounded to
trivial-cleanup bases; it cannot cross any observable cleanup order. Declared
base cleanup disarms its native lifecycle guard, and owning base fields retain
the existing emptied-shell proof, preventing duplicate native destruction.
No base is destroyed and placement-reconstructed as an
ordinary field.

`tests/fixtures/inherited_constructor_cleanup_failure.gti` covers the original
loss of the derived constructor's primary failure when its base's unique-owned
leaf destructor also fails. The selected chain now retains both records for
`GTI-R0014`. The corresponding multiple-owner regression is
`tests/fixtures/inherited_multi_owner_cleanup_failure.gti`; it now uses the
complete aggregate schedule rather than deferred native cleanup. Generated
pointees may themselves contain several supported active fields. Collection
destruction now composes through the v61 element recipe, including the
vector-owning base in `tests/ui/memory/inherited_collection_cleanup_failure.gti`. This still
does not establish every cyclic ownership-type graph, owning or borrowed base
argument, or static-field initializer shape. Checked/effectful scalar
base-argument prefixes have their separate verified preparation partition above;
that evidence does not establish owned or borrowed prefix transport.
Constructors with historical entry-active declaration-field rollback
tokens remain ineligible: each declared field needs the typed constructor
schedule that arms it only after the base and that field successfully complete.
Those remain M-FAIL-01 prerequisites, rather than native representation exemptions.

M-LIFE-01 maps each HIR obligation to an exact MIR place and runs a separate
available/moved/uninitialized fixed point over lifecycle events. Parameters
begin active; value and lexical initialization activate obligations; move,
reparent, replacement, and transfer-out preserve exactly one owner; and normal
return/exit edges must retain no active obligation. Each assignment must carry
exactly one `Replace` event for every active-cleanup value obligation it
consumes. Verification checks this requirement independently of the events
present in the instruction, so deleting the whole event list cannot leave an
owning RHS scheduled for destruction after publication. The rule applies equally
to owned bindings, aggregate elements and checked borrowed referents; the latter
two do not acquire an independent destination obligation. An assignment that
converts its owning source into a distinct wrapper type instead carries
exactly one `TransferOut` of that obligation, as a converting initialization
does. The destination keeps its own obligation, which now owns the converted
value, and no later Drop names the transferred source. A same-typed `Replace`
across the conversion fails verification.
Full-expression cleanup is LIFO, lexical cleanup is reverse construction order,
and a temporary created
only by a logical or conditional branch retains a path-conditional obligation
through the merge and is dropped at the enclosing full-expression boundary.
Its cleanup place is body-local rather than a branch-local SSA root. MIR
publishes only reached HIR boundaries, retains their source identities and
ordered obligation membership, and emits one primary standalone boundary
marker on the ordinary continuation plus an explicitly marked boundary on
each mutually exclusive early-return endpoint. Every marker follows that
path's reverse-order cleanup sequence. Verification rejects an absent or
duplicate primary marker, an unmarked extra endpoint, a misplaced or forged
marker, cleanup before a completed ordinary-path root, active state at a
boundary, a swapped cleanup sequence, double or missing drops, forged cleanup
metadata, use of a non-consuming operand as an ownership transfer, and
predecessor states that cannot justify an event's conditionality. Lifecycle
instructions and boundary markers are observable effects and cannot be erased
merely because they produce no SSA result.

Boundary mutual-exclusion reachability is scoped to one dynamic evaluation.
It does not cross a natural backedge whose header dominates the originating
marker: the next iteration may propagate an argument error before the outer
call/root executes. An inner loop that does not enclose that marker is not
ignored. Duplicate markers reachable within the same iteration still reject.

Concrete owning pack parameters use one entry-active Binding obligation per
lexical-drop element, each at its exact `PackElement` place. Those lifetime
places are canonical across expansions and folds. Program verification checks
exact element coverage, type/traits, entry activation, and source-order
construction ordinals; alternate owning projections without the matching
entry lifetime are invalid. A copied element initializes a separate prepared
parameter without consuming its source. Because the entry place is shared
across expressions, it has no individual HIR expression origin. Its exact
entry obligation supplies copy-source identity instead. A forwarded move uses
an adjacent `Move`/`CallInput` pair whose lifecycle event transfers the exact
element obligation into the prepared parameter. Normal and failure cleanup
drain only remaining active elements in reverse order, retaining the ordinary
primary/secondary defined-failure protocol. Direct constructor-pack owning
inputs use the ordinary prepared-parameter invocation contract when semantic
selection names an ordinary constructor body.

An exact one-element concrete pack selecting a generated copy/move constructor
uses the existing `Load(Copy)` or `Move` operation on its canonical
`PackElement`, rather than pretending the special member is an ordinary call.
The selected reference parameter and concrete element/result type must agree;
the element's retained HIR copy/move role remains authoritative. An owning move
transfers the entry element obligation into the result's value obligation;
copying independently initializes the result and leaves the pack available.
When a constructed owning result then enters another call, its `CallInput`
reparents that value obligation into the prepared parameter. This differs
from direct forwarding of a pack element: adjacency of `Move` and `CallInput`
alone does not establish a direct binding transfer. Verification requires the
exact intermediate value obligation and rejects moving the already-consumed
pack binding a second time.
Cleanup-free results retain the normal no-value-drop convention, while the
moved-from cleanup-free parameter still has its harmless lexical lifetime.
The original construction expression supplies result provenance and the
full-expression boundary. No native constructor lookup or new escape rule is
introduced. Borrowed class elements use their exact stored entry loans under
the same carrier copy/move contract; this does not admit untracked borrowed
closures or manufacture dependencies from representation.

An active-cleanup nominal receiver's `Move` initializes its existing Value
obligation from the source binding. Its `CallInput(Receiver, MoveValue)` aliases
that value without a prepared parameter, destination, or lifecycle transfer.
The invocation cannot transfer out this obligation: the caller's full-expression
stack retains it across argument evaluation, the call, and later siblings.
Verification rejects missing lifetime provenance, duplicate executable uses,
missing activation, and a transfer at invocation. Ordinary argument inputs keep
their existing prepared-parameter transfer contract. The C++ backend constructs
one lifetime slot at the Move, invokes through that slot, and consumes the MIR
normal/failure drops; it must not delegate the lifetime to a native argument.

Ordinary consuming methods and value-producing operators use this same
invocation capability and exact selected function identity. Fresh owned
receivers stage `MutableTemporaryBorrow` from their full-expression slot with
`Once` capability. Verification binds the stage to its unique producer,
mutable owned storage, cleanup obligation, and single invocation use. A
conditional receiver instead names its initialized join temporary through a
transport-only Load/Move identity; initialization and lifecycle dataflow prove
the slot live at the call. In particular, every temporary-borrow input is
bound to the value-drop obligation with its exact place and source identity;
the converged lifecycle state must prove that obligation definitely available
at the input on every incoming path. Another live object of the same type,
an uninitialized arm, or prior cleanup is not evidence of availability.
The backend must not reconstruct that slot into
itself at the join. Fallible arm producers activate only on their Invoke
success edges. Program verification independently rejects whole-This moves
outside consuming instance methods and consuming calls that publish tracked
borrowed state.

`CallInput(Receiver, RetainedReceiver)` is the in-place forwarding counterpart.
It carries a writable, field-only This place and a semantic `ConsumeReceiver`
event (available to moved), but no Move instruction, prepared parameter,
destination, or lifecycle transfer. Availability is consumed independently of
physical cleanup: the enclosing receiver keeps its fields. Body verification
checks exact place/event identity and subsequent availability; program
verification requires an enclosing consuming method and a non-borrowing
nominal method or exact stored-lambda callable target. A retained lambda's complete
closure type must match its selected lambda instance, not just its signature.
The staged capability has one exact invocation use.
The backend emits the selected receiver-qualified call against that retained
place, leaving outer full-expression cleanup unchanged.

`MirFunctionInstance::ownedPointeeProjection` describes a transparent source
accessor, not a consuming call. The bounded proof requires one direct declared
`UniqueOwner<T>` or compiler-bound polymorphic-slot receiver field and its
matching private read/mutable borrow, followed by the exact returned loan.
Unique-owner access has the intrinsic's empty-owner failure edge; inline-slot
access is one block with no defined-failure edge. The function-level failure
summary may remain conservative. Calls to other functions, writes,
alternate return origins, extra effects, and virtual dispatch do not satisfy
this proof. The verifier checks the concrete owner field/type, access, intrinsic
operand lineage, returned loan, failure path, and full-expression boundary;
ordinary receiver-derived borrow metadata is insufficient. This is the
accessor-side proof for retained pointee consumption.

For that caller, a `RetainedReceiver` stage has `retainedOwnerPlace` naming the
mutable field-only This owner anchor (including the unprojected consuming
receiver itself), while its executable operand is the
accessor's actual unprojected mutable CallResult loan. The semantic ownership
event consumes the anchor, not the borrowed referent. Body verification checks
anchor/loan identity and preserves every other live-loan conflict. Program
verification traces the loan to the exact independently verified accessor,
checks its receiver against the anchor, and requires a single consuming
invocation use with no escape, reborrow, or additional executable loan use.
There is no synthetic caller access to the wrapper's private owner storage,
and no cleanup transfer: the enclosing receiver still owns destruction at
the caller's full-expression boundary.

Each drop obligation retains a stable HIR construction ordinal. Reached
full-expression drops are a contiguous suffix immediately before their path's
boundary marker in reverse ordinal order. Each emitted lexical cleanup sequence
has its own table entry and marker, and every binding-kind `Drop` instruction is
covered by exactly one such sequence. Non-executable `EndBorrow` instructions
may occur between its drops: loan flow separately checks their activity and
ordering, including that no owner is dropped while borrowed. They do not alter
the boundary's required runtime drop sequence. Resolved `Call` and `Construct`
instructions retain their exact parameter types; only a non-reference input
role can justify an ownership-consuming lifecycle event, and program
verification cross-checks those roles against the concrete target signature.
Ownership-consuming ordinary calls and construction retain that exact target
identity. A confined callable forwarding edge retains the exact source
parameter binding and target contract. When that contract requires `Once`
directly or through another forwarding edge, every matching concrete edge must
be rooted in an ordinary MIR ownership move; a copied source value cannot
satisfy the cardinality proof. Closure construction names one concrete lambda
instance and retains one ordered operand, capture mode, exact type, and
environment symbol for every capture. A copy operand must name an exact
readable place; an owned-move operand must be the single use of an ordinary MIR
`Move` with matching ownership state. A cleanup-bearing moved value may retain
one non-executable value-root place only when that place is the exact value-drop
obligation; an alias place or executable use through it invalidates the move
proof. Lambda-body symbol places identify their exact capture index, and
program verification ties that projection to the concrete instance. Closure
movement and drop use the ordinary lambda lifecycle obligation, including
recursively cleanup-owning captured values. For captures with complete cleanup
recipes, the obligation retains their exact reverse-order aggregate schedule,
including nested class, payload-enum, owner and collection cleanup. A direct
owning enum capture keeps its exact enum instance, active-cleanup fact and
variant-selected child schedule. Program verification derives that fact from
the enum catalogue independently; clearing the capture's cleanup flag is invalid.
The closure environment owns its concrete captures independently of any enum
mentioned by its callable signature. Destruction failure therefore belongs to
the enclosing MIR cleanup edge, not native closure teardown.
The caller's active failure remains authoritative across calls made by cleanup;
a callee's next failure cannot enter its own local-cleanup schedule before the
existing cleanup-emergency path consumes the exact primary and secondary records.
This inherited dynamic fact does not require a second source-level control-flow
rule or a public failure-context type.
Class lifecycle metadata contains every lexically dropped field in
declaration order; its independently retained drop projection must be the exact
reverse order. Trivial fields remain structural HIR/layout facts rather than
lifecycle-verifier authority.

A concrete fixed-array obligation retains one aggregate schedule rather than
inventing a backend-visible drop for every element. Its extent sequence and
leaf cleanup identity must exactly match the array type. The aggregate `Drop`
still occupies one lifecycle position, while execution visits every leaf in
reverse index order and routes a failure-capable leaf destructor through the
ordinary MIR failure edge. This representation scales to nested fixed arrays
without making the backend rediscover element order or destructor identity.
When elements have an exact recursive cleanup recipe, the array also retains
one immediate-element recipe, recursively for each dimension. This includes
non-failing active cleanup, such as shared-owner release: the backend executes
the verified reverse-order recipe before retiring the inert native array
shell. Arrays embedded in allocated objects use the same recipe. Native array
destruction is not a substitute for releasing checked ownership resources.

Borrowed elements with observing destructors retain every lifecycle-bound
loan until the array drop completes, including its failure cleanup edge.
The loan verifier follows element cleanup into an array only when the
aggregate's exact SSA operands transfer their individual obligations into
that exact result obligation. Array element types alone are insufficient
proof. Failed construction retains the individual obligations for elements
already constructed; a later element never acquires cleanup before success.

### Signature-only declarations

Editor analysis omits the bodies of library-only instances in HIR (see
"Library-only instance bodies" in [hir.md](hir.md)); each such function,
constructor or destructor arrives marked `bodyOmitted` with its parameter
bindings and signature facts. MIR lowers it as a `Declaration`: the exact
bodyless skeleton above, with the instance's recorded parameter types, return
and constructor borrow summaries, owned-pointee projection and published text
relay facts unchanged, and no initializers. Code generation and `gti check` never
omit bodies, so their MIR is unchanged.

A declaration is not yet a complete signature contract for every MIR rule.
Program summaries derived from bodies treat it conservatively: it may raise a
defined failure, and its persistent-storage access is unknown, so a caller
holding a borrow of a global across the call is rejected. Several verifier
rules also admit a call shape only for a `Source` callee (a temporary argument
input, owned hosted-startup arguments, callable argument descriptors, and
dependent text relays), and the summary proofs of a declaration's own
owned-pointee projection, stored-carrier and receiver-carrier returns,
stored field mappings, constructor borrow summary and published text result
are checked against a body it does not have. Each of these makes verification
stricter, never weaker, so the editor publishes a signature-only result only
when MIR accepts it and otherwise analyses again with the bodies (see
[lsp.md](lsp.md)). Accepting signature-only callees exactly as lowered bodies
requires a signature-only definition kind whose summaries come from the
signature contract in those rules.

### Async frames

RFC 0015. Frontend MIR gives an async function an ordinary body
marked `async` whose awaits end in `Suspend` terminators; borrow checking,
carrier flow and the task-consumption audit treat each `Suspend` as an ordinary
edge to its resume block. A loan may stay open across it, including a call
argument borrowing a fresh temporary (`use(make(), await next())`) and a
reserved subscript store (`cell[0] = await next()`): the body's storage lives
in a frame that does not move, and other code reaches a frame local while the
task is suspended only through a loan the body itself granted, as described
below.

Task loans. An async instance's result contract is synthesized from
its signature, never inferred from its body: semantics treats the declaration
as an explicit contract (`hasExplicitBorrowContract`) whose region every
parameter is written in (`genericReturnBorrowContract`). The task is supplied
by exactly the reference parameters and the by-value parameters that hold
borrowed state, each at its own access, with a mutable supplier first; with no
such parameter it is implicitly `static` (origin `Global`), like any carrier
result no input can supply. An async member's task is supplied by its
receiver, the primary supplier at the receiver's access (origin `Receiver`),
and by every reference or borrowed-state parameter at its own access
(`returnBorrowParameters`): the receiver-plus-lanes shape a class region
already names for synchronous results. The program verifier checks that a
member instance's contract is exactly that union (origin, receiver access,
sorted supplier list, no complete contract, field map or place), and at each
call that the task loan holds the receiver and every argument supplier at its
own access, with the carrier shell of a reference-to-carrier argument, as it
does for a free function's. A call is then an ordinary borrow-carrier call:
the caller's MIR gets a `Stored` loan on the first supplier with the others as
`additionalDependencies` (the primary at the call's declared access,
so a shared task relayed through a task parameter is held exclusively; every
other supplier at its argument's own access, found through the loan its value
retains when it is a temporary or a moved carrier, and recorded even when it
lends the primary's own place at another access; the program verifier checks
exactly that), carried by the binding that owns the task and moved with it, and the loan ends with the task's last use, which the
task-consumption audit makes its consumption by `await` (`await_resume` passes
it to `async_task_take`) or by `std::async::run`. So the caller cannot use a
borrowed owner in a conflicting way while the task lives, and the frame's own
uses of the parameter, across its suspensions, need no rule of their own: the
referent is unavailable to everyone else until the frame has completed.
Every `await` of a task resumes through `async_task_take`. A result that can
lend (a reference, text, or a type with `containsBorrowedState`) gets a loan of
its own from that call, which holds each place the task's loans hold:
`verifyMirTaskTakes` compares the two sets, with carrier flow naming the task's
loans, and rejects an unknown set as `AwaitedBorrow`. An owned result that may
keep text (`mir_detail::textReach`) has no loan; carrier flow gives it the text
operands' loans instead. In the callee, `verifyMirAsyncReturn` proves that each
loan a returned value carries, with everything it depends on, is of a supplier
or of static storage, and that an owned result stores only text of the text
parameters.
A reference parameter is kept by the frame itself, so when its referent is a
borrow carrier (a task, or any type with `containsBorrowedState`) the task
lends the carrier's own storage too, not only what the carrier references:
the call's relay (`borrowedSourcePlace`) records the carried referents, and
the call-result loan also gets a dependency on the argument's place at the
reference's access (the carrier shell). A relayed referent reached through a
reference parameter is recorded at the primary's declared access when it is
the primary supplier and at the reference's access otherwise, with the
argument's own non-entry loan as its parent. A receiver that is a borrow carrier lends its own storage in the same way. In
`deriveRetainedShape` the shell dependency keeps no parent, because the shell
is not storage the carried referent's loan protects; neither does any other
input of the task's call that the parent group does not protect.
An async lambda has an async member's contract with the closure as
receiver: `MirLambdaInstance::returnType` is the task, the body returns `T`,
`returnBorrowOrigin` is `Receiver`, mutable exactly when a capture borrows
mutably, and `returnBorrowParameters` lists the borrowing parameters. Its frame
record is `MirLambdaInstance::async`; records refer to a frame's body by
`MirBodyAddress`, so a callee may be a function or a lambda. The frame keeps
the closure's address, and the caller keeps a closure that is a temporary in
its own frame: a call's inputs share the residency of the task they supply. A
fresh closure whose captures own their state is lent as its own value; one that
borrows lends its captured referents, and semantics admits a temporary closure
only when its call is awaited or run in the same full expression.
An async `main` is an ordinary async function: the parser adds the synchronous
entry, whose body semantics binds to `std::async::run` by declaration
identity, so no later stage knows of it. The program verifier checks the shell with
a physical canonical origin (`canonicalBorrowOrigin(..., true)`), so a
contract that drops it or weakens its access is rejected; a synchronous call
needs no such rule, because its result can hold the reference only as a
field of matching type (`storesCarrierReference`).
`std::task<T>` is a borrow carrier (`containsBorrowedState`) whose one
mutable stored-reference field the prelude declares, never initialized or
read, so the existing carrier vocabulary names its loans; the representation
remains the frame pointer. The contract is a multi-supplier base origin, not a
`completeReturnBorrow`: a complete contract cannot map several mutable
suppliers to one path. `verifyMirFunctionBorrowSummary` checks an async
instance's contract against its parameter types instead of its returns, which
produce `T`, not the task.

For a direct async function or lambda, `describeAsyncTaskContract` derives
the retained receiver and parameter occurrences from the concrete signature
and checks the frame result when present. It keeps each reference's access
mode and distinguishes values that carry dependencies.
A missing description leaves retention unknown.
An empty input list means the verifier rule identifies no eligible retained inputs.
Callers must still check argument binding, the recorded borrow summary,
frame cleanup and the dependencies of the resumed result separately.

On verified MIR, `observeDirectAsyncRampCall` matches retained inputs to
the ordered receiver and argument stages of a direct call in one block.
For a forwarded parameter loan, the runtime place must dereference the
same input binding as the entry loan. `observeAsyncRampCallFromHir`
also checks the source places and call plan in the same lowering snapshot.
An unsupported operand or missing identity leaves the call unproved.
These queries supply comparison evidence only and grant no borrow permission.

A synchronous function that returns a task has the same form of contract, over
the inputs its body ties the task to. Once its body is checked, semantics
records the inputs its returned expressions may reach (`FunctionInfo::taskInputs`,
`returnedTaskInputs`); until then, and for good once a call has read the
contract before the body was complete, the contract names every input an async
function's would. `verifyMirTaskReturn` then checks each reachable return: every
loan the returned task carries or depends on must be of an input the contract
names, of a call whose task no input supplies, or of read-only static storage.
Semantics therefore only has to cover what the body does, and a missing input
rejects the body (`GTI-S2017`, or `GTI-S2045` for an input) instead of freeing
the caller's owner. A function with a written
region keeps an ordinary carrier result's contract. A virtual member or an
operator always has the full contract, an async function's over its receiver
and parameters: an override's contract must be its root's, which the dispatch
table's verification compares, and an operator's call does not wait for its
body. That holds too where a class's type argument makes a virtual member's
result a task (`dispatchedTaskResult`), so the source-defined erased callables
need no rule of their own: each model's body is verified against the contract
that callers of the interface rely on. A call through an open callable type is
accepted in the generic body and its loans are checked in each instance.

A parameter that may hold text (`mayHoldText`: a `std::string_view`, a
`c_string`, or a type that contains one) is a supplier too, although its type
holds no borrowed state: the task keeps the text, so it holds the loan of the
text's owner. Text with no local owner, such as a literal, has no loan to hold,
so one call's contract may name fewer suppliers than its target's.
`narrowTaskSuppliers` drops those inputs from the call and
`narrowedTaskSuppliers` derives the same set again when the verifier compares
the call with its target.
A relay's own text parameter is the caller's text, so a relayed task may hold
it: `verifyMirTaskReturn` accepts a `Stored` loan of a by-value text parameter
where a task-returning call took that parameter, or fields of it, by value and
took everything else from elsewhere. A text element of a parameter pack has an
entry loan of its own, which the expanding call's task loan names. What a class
parameter holds has no loan, so semantics treats a kept task's copy of one as a
use that stores its text (`recordTextFieldUses`), and refuses callers whose text
has an owner. A lambda keeps no trace of captured text either, so
`storesTextLambda` refuses it to a unique allocation, which is how the erased
callables own their models.

A task that reads a receiver which a call returned for writing (an element of
a mutable container) holds the receiver for reading, as a reference argument's
does, with the returned reference as its parent.

The task-consumption audit sees a task that any owner holds: a drop obligation
whose type owns a task through a field, base, payload, capture, array element
or type argument (an owning pointer, a library container) counts as a task, so
destroying an aggregate that may still own a running task is `GTI-S2137`. A type
argument of a source class counts only where a field may reach a task, through
a raw pointer too: an interface or an erased callable's model may name the task
in a signature alone.
Without that rule the aggregate's destruction would end the loan while the
frame could still run from the queue and write through it. Moving out the one
field that owns the aggregate's task empties it as moving the aggregate does.
The await-hold audit (RFC 0015 question 17, `auditMirAwaitHolds`, beside the
task audit and sharing its lifecycle dataflow) reports each value of a
`[[not_across_await]]` type, or of a type that owns one, that may be owned at
a `Suspend`. The attribute is a declaration fact of the semantic class; the
audit finds the owning types structurally from MIR's concrete class, enum and
lambda types, so MIR carries no extra field and the program verifier has no
rule: nothing generated depends on it. The frontend runs the audit on the
application program's valid MIR and turns a finding into `GTI-S2141`. An
obligation counts while its lifecycle may be active and its place may still
hold the value, per owning field of an aggregate, so a guard moved out of a
field is gone. Storage without an obligation (an SSA value of a type without
cleanup, an enum without cleanup) counts from its definition to its last use.
The RFC states the check on the liveness that builds the frame; the audit does
not use that analysis (`analyzeStorage` below), because it is conservative
about moves, joins unrelated storage and runs only when a backend is reached.

A consuming (`&&`) member owns its receiver as a by-value parameter owns its
argument, but its body has no drop obligation for `this`: the audit gives the
body one must-finish unit per task-owning field of the receiver's class and
its bases (the whole receiver when only the class or a type argument owns a
task), ended by a move of `this`, of that field, or of a path below it that
is its owner's only task, and reports a normal `Return` that may still hold
one. The caller's side matches: a consuming call ends the obligation of a
caller-owned receiver temporary it aliases (a receiver with active cleanup),
and a non-consuming call whose moved receiver is transferred into the call
(`TransferOut`) is a destruction point for a task that receiver may own.
Failure cleanup still ends a task without consuming it. Its frame stays
allocated and may stay queued, or await a queued frame, while holding loans
whose referents the same cleanup destroys, so `std::async::run` refuses to
run during failure cleanup (described below) and the frame never resumes.

`lowerMirAsyncFrames` runs as the last optimizer stage at every level,
including O0, on bodies no pass has edited. It keeps the body, its blocks and
identities and turns it into the frame's resume body (`asyncResume`):

- a new entry block runs `AsyncLoadState` and ends in `ResumeDispatch`, whose
  one successor is the original entry; state `k` enters the resume block of
  the `k`-th suspension, recorded in the frame's state table;
- each suspension block runs `AsyncStoreState(k)` and ends in `SuspendReturn`,
  whose successor is its resume block;
- each `Return` block ends with `AsyncComplete`, which publishes the result,
  marks the frame done and calls the function's recorded `completionTarget`
  with the frame itself;
- each `PropagateFailure` becomes `ContainFailure`.

`ResumeDispatch` and `SuspendReturn` present the CFG before lowering, so every
existing lifecycle, loan, dominance and failure proof applies to the resume
body unchanged. Representation is what that CFG hides, and the instance's
`MirAsyncFunction` record states it: the result type, the ramp (the call entry
that allocates the frame, or builds it in a caller's child-frame storage,
moves each by-value parameter into `ramp.parameterSlots[i]`, runs the resume
body until its first suspension and returns the task), the state table, the
slot table and the placement of each async call. `completionTarget`
names the scheduler's completion hook, described below.

Residency (RFC 0015 question 6) is decided here, once, from the body, and is
identical at every optimization level. Every by-value parameter keeps a slot.
Other storage is in the frame only when a suspension separates two of its
uses, so storage used only between two suspensions stays a stack slot of the
resume function. The analysis (`analyzeStorage` in `mir_async_frames.cpp`)
works over the virtual CFG, where each suspension's `Suspend` or
`SuspendReturn` leads to its resume block:

- storage entities are binding and temporary roots, SSA values and loans.
  Entities that may alias form one storage class: an instruction's outputs
  (result, destination, retained owner, allocation) join each other and its
  non-scalar inputs, since a result may hold or point into an input; a
  lifecycle transfer joins its source with its target only; a scalar value
  joins nothing; a drop or end of borrow only uses its operand. A loan's
  protected sources join its class, as does every output of an instruction
  that starts or carries the loan, and the loan is live from its start to
  every reachable `EndBorrow`;
- a class whose address escapes (an `Address` operand) is resident and never
  shares storage. If a loan lacks a complete protected-place set, every
  class in a suspending body is resident and shares no storage. Alias and
  retention analyses assume every place may be protected. An escaping loan
  then exposes every argument, the receiver and unknown memory. Transforms
  that require precise owners decline the optimization. This conservative
  analysis does not relax structural verification of loan identities;
- otherwise a class is resident exactly when it may be live across a
  suspension: some use reaches the suspension block's exit and some use is
  still needed from the resume block's entry. A scope-end drop of a binding
  with no cleanup (a scalar or a class without a destructor or droppable
  children) is not a use;
- each place of a resident root carries its root's `frameSlot`; a resident loan
  gets a `Loan` slot; an SSA value gets a slot when it is live into some resume
  block or belongs to a resident class and is not scalar. A slotted value lives
  in its slot from its definition, so lowering adds no spill or reload.

Slots then share storage. Each slot's `storage` names a frame storage; each
parameter owns one, and other slots are packed greedily, in slot order, into
the first storage no interfering slot holds. Two slots interfere when their
classes are joined, when either escapes, or when their lifetimes (per-block
intervals, from first reach to last need) overlap. A body that never suspends
keeps only its parameter slots. The LLVM backend lays out one frame field per
storage ([backend](backend.md#llvm-async-frames)).

Placement (RFC 0015 question 6) is also decided here, by a
fixed rule over the bodies and the call graph, never by the optimizer, so a
program allocates the same frames at every level. `MirAsyncFrame::calls` lists
every call of an async function the body makes (`planPlacements`), with one
`MirAsyncPlacement`:

- `Inline` when the body keeps the task until one of its own awaits takes it.
  `taskStaysInBody` follows the task from the call's result through every
  storage that may hold it: the places rooted at a carrier value, a binding or
  temporary it initializes, and the value a `Move` or by-value `CallInput`
  produces from a carrier. Every other mention of a carrier must be a
  read-only borrow (`await_suspend`, `await_cancel`, any `T&` argument; a
  reference can neither move a task out, `GTI-S2018`, nor replace it while it
  is owned), a drop, an end of borrow, a lifecycle event, or the by-value
  operand of the `await_resume` call of an await of this body (the call whose
  HIR value is a suspension's await), which takes it: only `std.async`
  declares awaitable conformance, and a task's `await_resume` calls
  `async_task_take`. Roots are followed as a whole, whatever they hold at a
  given point, which only over-approximates. So a directly awaited call, and
  a local that is only awaited or passed by reference, are inline;
- `Moved` (heap) when anything else may happen to the task: a move into
  another call (`std::async::cancel`, a combinator, a group's `spawn`, a
  wrapper), a copy, a mutable borrow, an address, a field projection, a
  return, a store, or a block argument;
- `Recursive` (heap) for a call that would otherwise be inline when its caller
  is reachable from its callee over inline candidates (direct or mutual
  recursion). Inline placements therefore form an acyclic graph and every
  frame has a finite size;
- `External` (heap) when the callee is not an async source body of this
  program (`definitionKind` other than `Source`). No such call exists today:
  the compiled-library interfaces of ADR 032 admit no task-returning function,
  so every async callee's body is in the program.

A task created by a synchronous function is not in any table and always gets
a heap frame. Each inline call gets a `ChildFrame` slot (`callee`, the call
`instruction`, and the call's task value), appended after the other slots in
call order. Its storage class is the task's, so the child frame lives from the
call until the await's `await_resume` takes the task, a span that always
contains that await's suspension; the ordinary interference test then lets
child frames of awaits never live at once share one storage
(`frame_placement.gti`: the two awaits of `sequential` share storage 7, and a
loop's one await reuses its slot every iteration). The analysis has no kills,
so two awaits inside one loop body, or within one full expression (whose
moved-out task temporaries are dropped at its end), keep separate storages.
A child frame's size is the callee's frame size, which only a backend knows
([backend](backend.md#llvm-async-frames)).

A child frame stays valid in every state in which the scheduler can reach it.
The scheduler reaches a frame only through its task (owned by the caller's
storage until the take), its waiter link (cleared before the take), the run
queue, timer heap, reactor and group lists, and a frame is in none of those
once it is done; the take requires it done. The owner frame cannot complete
first: a normal return while a task is owned is `GTI-S2137`, and a `?` exit
waits for the tasks its locals own. A failure inside an async body terminates
(or, on a managed worker, abandons the thread's frames, which never resume),
and an inline frame is part of an owner chain that ends in a heap frame,
which then also leaks, so a leaked inline frame is never overwritten while
reachable.

The final verifier checks the record against the body: states `1..n` match
their `SuspendReturn`, stored state, await and resume block; no `Suspend` and
no unrecorded `SuspendReturn` remain; the dispatch is the entry; the frame
instructions appear only in their positions; `PropagateFailure` is absent; the
call placements equal the ones it re-derives from the whole program; the ramp
and slot table equal the ones it re-derives from the body, with storage
numbering included; no two slots that share a storage may both be live; and
the record's `completionTarget` is the instance's own. A forged table that
leaves a live root out of the frame, that puts two live slots in one storage,
that inlines a moved task or a call on a recursion cycle, that heap-allocates
a frame the rule places inline, or that gives a synchronous function a frame
record, is rejected (`gti_unit_tests` `async_frame_lowering`). Coherence
replays the lowering on the source program and requires exactly the recorded
`AsyncFrame` records (`AsyncFrameReplay`) before replaying the other records.

The scheduler (slices 1e and 3d) is the standard module `std.async`
(`stdlib/std/async.gti`, namespace `std::async`; `async` is a keyword but an
ordinary name as a later path segment, see the
[lexical chapter](../language/lexical-and-syntax.md)). It owns every
scheduling policy; the compiler provides frame-header storage, plain accessor
intrinsics for it (prelude `gti_internal::async_*`, each a fixed-offset read
or write that cannot fail; the program verifier checks each accessor's handle,
field type, result and empty failure contract), and one call. Semantic
analysis marks exactly one function as the completion hook: the non-generic,
non-member `gti_internal::async_completed` declared in that standard unit. The
mark is the declaration's identity in that unit, never a name lookup, so a
program that declares the same spelling is not the hook. HIR lowering enqueues
the hook beside every async instance and records it as
`asyncCompletionTarget`; MIR copies it to the instance and frame lowering to
`completionTarget`. The verifier requires the target to exist, to be another,
non-async function, to return `void`, and to take one waker. Closed-world
optimization keeps it as an open root. Every completing frame calls the hook
with itself, unconditionally; the compiler reads no waiter. The hook decides
whom to wake: a task group member's group (below), else the frame's recorded
waiter, if that waiter is parked.

The source scheduler keeps one invariant: a frame is exactly one of running,
queued (its park kind is none and it is linked through `next`), parked (its
park kind names what it waits for: a task, a timer or a task group) or done. A task await
that must wait records the awaiter as the child's waiter and parks the
awaiter on the child; a sleep parks on its timer; whoever queues a parked
frame (`async_wake`, timer expiry) clears its park kind first, so a frame is
never queued twice. `async_enqueue` appends to the run queue;
`async_wake(waiter, finisher)` queues a parked waiter and ignores a running or
queued one.

Cancellation is source policy over the same fields and adds no
compiler contract. `async_cancel(frame)` ignores a done frame and one whose
sticky cancel-requested flag bit is already set; otherwise it sets the bit
and ends the frame's current wait: a frame parked on a task forwards the
request to that task (a loop down the chain of awaits), a frame parked on a
timer leaves the timer heap, gets the interrupted flag bit, has its park kind
cleared and is queued, and a running or queued frame keeps only the flag. A
sleep's `await_suspend` under a set flag marks the wait interrupted and does
not suspend; a task await under a set flag forwards the request before it
parks; `await_resume` of a sleep reads and clears the interrupted bit and
reports `wait_error::cancelled`. Each parked sleeper's `wait_token` holds its
timer heap index, rewritten on every swap, so removal is swap-with-last and a
sift up or down, O(log n). A request never resumes, frees or tears down a
frame; it only queues one whose park it cleared, so the state invariant
holds. A frame cannot reach its own task (its owner holds it), so no request
targets the running frame except through that frame's own flag.

Task groups. `std::async::task_group<T>` is an ordinary
`std.async` class whose one field is a prelude token class,
`gti_internal::async_group`, bound by trusted-prelude identity to the
`AsyncTaskGroup` compiler capability: a pointer-sized, bitwise-relocatable,
unique, non-copyable value with no destructor and no borrowed state, whose
word holds the group's registry slot. The task audit's `ownsTask` counts
`AsyncTaskGroup` like `AsyncTask`, so a group and every aggregate that owns
one must finish (`GTI-S2136`, `GTI-S2137`), a `?` exit waits for a local
group (semantics `isMustFinishType` feeds the plan's `exitWaits`), and the
verifier's normal-path drop rule applies unchanged. Five trusted intrinsics
carry the representation, each checked by the program verifier's exact
frame-operation contract (handle and value shapes, empty failure contract):
`async_task_release<T>` consumes a task and returns its frame as a waker,
ending the task's obligation while the frame lives on (effects: moves its
operand); `async_task_adopt<T>` re-wraps a frame as a fresh task owner that
must again be consumed; `async_group_make` initializes a token from a slot;
`async_group_slot` reads a token's slot without consuming it; and
`async_group_release` consumes a token and returns its slot, which is the
only way to end a group's obligation. `await group`'s `await_resume` takes the
group by value and moves the token into that release, so the audit's
emptied-aggregate rule sees the group end there. The token field is public
but its type is compiler-private, so application source cannot name it
(`GTI-S2058`). Everything else is `std.async` source: a thread-local
registry of group records (running members doubly linked in spawn order
through the header's `sibling` field and, backward, the `waiter` field that a
member never otherwise uses; finished members in a completion-order list
through `next`; the parked owner; join mode; the sticky cancelled bit) with a
free list, and a completion-hook branch that moves a member whose `group`
header field is set from the running chain to the finished list and wakes the
owner (at every completion while it waits in `next()`, at the last one while
it joins). A frame parked on a group (park kind 3, `wait_token` the slot)
forwards a request to every running member.

Combinators need no compiler support. `all`, `race`, `timeout`
and `timeout_at` are generic `async` functions in `std.async` whose tasks are
ordinary by-value task parameters, so the synthesized multi-supplier contract
(3a) makes the combinator's task hold both tasks' loans. They wait on a
private `gti_internal::async_select` awaitable holding both members' frames:
the frame parks with park kind 4, `wait` naming the first member and that
member's `sibling` the second, and both members name it as their waiter; the
first completion wakes it, and a request on it forwards to both members.
Every completing frame stores a thread-local completion sequence number in
its `wait_token` (free once the frame is done), which orders two members that
both finished before the waiting frame looked.

The no-borrow rule of `spawn`. Releasing a task into a group ends the
caller's loans on it while the frame keeps running, so the task must hold
none. A standard-library declaration states this with the function attribute
`[[unborrowed(parameter)]]` (reserved to standard units until RFC 0004;
`GTI-S2099` elsewhere), which the function instance carries as
`unborrowedParameters` through HIR and MIR (printed as `unborrowed=[...]`).
Semantics accepts an argument whose complete borrow dependency set is known
and empty: a value of a type without borrowed state, a call whose result
borrows nothing (no reference or borrowed-state argument, non-intrinsic), or
an `std::move` of a local that cannot be reassigned, retained no dependency
and was initialized by such a value; anything else is `GTI-S2140`, checked in
every generic instance. MIR re-checks it (`firstMirBorrowedUnborrowedArgument`,
`mir_task_audit.cpp`): a forward may-live dataflow over the body's loans (a
loan starts at the instruction that names it, or body entry, and ends at its
`EndBorrow`) rejects a call whose unborrowed operand may carry a live loan
that protects storage outside the operand's own value: a loan produced with
the operand's value or relayed through the operations that staged it, a live
loan carried by a binding the operand moves or copies out, or borrow
dependencies on the operand value. A loan whose every source is rooted at a
value protects only that value's own shell, as the stored-dependency loan of
a task call that received no borrowed argument does, and is not carried.

Propagation exit waits. A `?` in an async instance whose HIR plan
carries `exitWaits` emits them on the residual path, after the residual
return value is formed, its return-expression loans have ended and the
propagation's own temporaries are dropped, and before the scope exit
destroys the locals. Each wait is emitted as its own full expression: the
cancel calls first, then each await, whose `Suspend` is an ordinary edge, so
borrow checking, carrier flow, the task audit and frame lowering need no
rule of their own: the awaits consume the tasks (with drop flags cleared, as
for any move), the audit still proves no other task survives, and frame
lowering numbers their suspensions like any other. Loan liveness is
statement-granular, so each exit await ends the loans of the tasks its full
expression moves before the next wait begins; a task waited for after a task
that borrows it is therefore free. A task mutably borrowed by another live
task stays a conflict (`GTI-S2017`): its cancel request, issued before any
await, uses it while the borrower lives. The formed residual stays
live across those suspensions, so its return slot gets the fallible-return
rollback lifetime a cleanup that may fail would give it. A reference to a
waited task that is still live conflicts with the await's move (`GTI-S2017`);
since the wait has no source, the conflict anchors at the `?`. Tasks the
exit cannot wait for remain `GTI-S2138`, whose hint distinguishes a
synchronous function, a maybe-moved binding, an aggregate owner and a task
the propagating expression still uses.

`std::awaitable` is declared by `std.async` too, with its blocks, and the
compiler binds `await` to it by declaration identity in that unit. A unit that
writes `await` without `std.async` visible (imported) is rejected with
`GTI-S2134`, never an internal error.

A program that does not import `std.async` has no completion hook. Its async
instances carry no target, and the driver stops an artifact that still holds
one after optimization with `GTI-S2131`, telling the author to import
`std.async` and start the outermost task with `std::async::run`. Executables
lower reachable bodies only, and synchronous code consumes a task only through
`std::async::run`, so in practice the stop is reached when application bodies
are retained. Safety-check discharge skips async bodies: a discharge must
replay on the frame-lowered body, whose resume dispatch enters suspension
blocks past the guards that proved it.

Only `std::async::run` resumes frames (through `async_waker_resume`, which is
compiler-private), and it first asks the `async_failure_cleanup_active`
intrinsic whether the thread is inside a failure-cleanup scope, panicking if
so. The argument that this suffices: the task audit rejects every normal path
that may destroy a task, so only a failure chain destroys one; every body
whose failure chain runs code enters the thread's cleanup scope at the
chain's first instruction and leaves it only to propagate, and a chain never
rejoins normal execution, so every later call to `run` on that thread is
inside a scope until the process or managed worker ends. A failure inside a
task `run` drives is contained in that frame and terminates without returning
to the loop. The abandoned frames are never released; the failing process
ends first (a managed worker's failure re-raises when it is joined).
Cancellation does not change this: a cancelled frame must run to observe its
error, and failure cleanup cannot suspend.

Await locations (RFC 0015 question 16). `MirBody::awaitLocations` gives the
source unit and line of each await of an async body: the `await` token's, the
`?` token's for an exit wait, or the macro call's inside an expansion. They
come from the semantic await record through HIR's await plan, because an exit
wait has no source of its own. The verifier requires exactly one row, with a
known source and a line, for every frame state, and none in a body that is not
async. Only a failure report reads them.

Debug ranges. MIR proves where a source local is initialized, which
in a resume body does not mean its storage still holds it: a local outside the
frame is gone after a suspension, and one in the frame may have given its
storage to another slot. `mirAsyncLostStorage` derives those points from the
same lifetimes that assign frame storage, and the lowered program cuts its
readable ranges there. A debugger therefore shows no value rather than a wrong
one.

The LLVM backend's frame representation is described in
[the backend document](backend.md#llvm-async-frames).

## Controlled Optimization Edits

The private `verifyMirBodyWithPlaceQueries` entry observes the same body verifier
used by ordinary validation. It does not accept a cached proof or mutate MIR.
Its existing-storage profile covers direct integer/bool/char scalar roots and
direct non-borrowed-state owned roots with one exact binding/value-drop obligation.
The canonical scalar-initialization or lifecycle transfer supplies initialization;
ownership and the ordinary loan verifier's read-access check supply the other
required facts. Unsupported storage remains `Unknown`, with an `Unproven` reason.

Scalar worklist solving and stable-state observation replay share one transfer
implementation. Ownership observations run only during the existing stable
validation replay. Lifecycle observations use its existing stable replay, never
the path-refined exception used for a consuming operation. Borrow observations
reuse the ordinary read-access check and replace a block's observations when its
joined entry changes; cuts are reconsidered only after actual loan-state writes.
Neither observation changes a transfer or grants a verifier exception.
A requested readable point requires all applicable proofs; an inactive
point does not pretend to distinguish a moved/dropped/never-initialized history
that its current facts cannot establish. Required cuts retain consuming and
ambiguous CFG-entry boundaries even when later reinitialization restores
readability. Empty queries take the ordinary verifier path and allocate no
observation tables. Block entry and the boundary before a terminator are
distinct points, including in an empty block.

A separate private program-aware entry query checks concrete formal binding
identities and aliases against the canonical parameter-role comparison, and
ordinary member receiver roots against their exact concrete owner and access.
Its observation coverage includes non-borrowed-state member receivers and
concrete trailing packs whose nontrivial elements each have an exact,
entry-active Binding obligation. The read-only lifecycle replay requires every
such obligation to remain available; retiring one element ends whole-pack
readability. Unmatched overlapping obligations remain unproven. It still
requires the ordinary ownership and loan-flow observations; body-only queries
cannot invent these entry facts. Constructors do not acquire an initialized
whole receiver at entry. Source-local range production consumes the exact
receiver and concrete-pack entries alongside canonical body observations.
Lowered parameter fragments preserve the source pack binding, existing root,
concrete element index and freshly derived readable interval. Independent
verification reconstructs their complete inventory; missing or forged entries
cannot become positive debug availability. Borrowed packs without a complete
canonical referent/dependency proof remain unproven. A separately queried entry
boundary binds parameter metadata to the actual native entry block. Parameter
fragments query every instruction boundary and retain continuous proven
readability across source-inert glue, with explicit lexical, ownership and
borrow stops. Root-scoped source pack parameters do not need a statement anchor
to remain lexically visible; ordinary locals do. Generated operations receive
no invented source statements. Boundary and lexical-end indexes avoid repeated
body scans in the batched source-local query.
The semantic receiver-state producer records its accepted concrete type and one
implicit local with no binding, symbol or source token. HIR verifies that origin
against its accepted producer; MIR joins it only to an existing, unprojected
`This` root in the same place domain. A missing root stays unproven: debug
collection does not create execution places. Constructor partial objects and
borrowed-state receivers do not acquire blanket availability.

Opt-in lexical-debug transport carries the requested profile into MIR
and deep-copies collected HIR scopes, concrete local declarations, and source
membership into `MirBody::sourceDebug`. Initializer-region IDs are flattened
deterministically within that body. `None` allocates no table. The actual normal
scope-exit lowering records descriptive local ends even for trivial locals;
it does not emit fake destruction or change cleanup planning. The builder joins
source MIR declarations and membership back to exact accepted HIR facts.

Lowered receiver field fragments derive from existing verified scalar `Load`
results and their exact direct-field place identities. They are intersected
with freshly queried source-local readability and lexical ranges; unknown
availability cannot become a positive fragment. Canonical memory effects end a
cached field value after a possible write, including during an unreadable gap.
Lifetime and loan boundaries remain owned by canonical readability, not by a
second debug transfer implementation. Unrelated direct scalar local stores do
not invalidate caller-owned receiver fields. Fragments do not cross CFG edges,
and independent lowered verification reconstructs their complete inventory.

`queryMirDebugAvailability` validates local/binding/type/place-domain identity
before invoking the private canonical place query. It clips positive facts by
known source membership and lexical ends, returns `Unproven` when membership
cannot be established, and reports both execution and lexical required cuts.
Neither this transient batch nor a collected table is a reusable certificate.
The frontend selects collection before cache lookup. Lowered-program range
construction queries its owned final MIR, forms block-local half-open intervals
within known scope segments, and clips them at every required cut. A subsequent
initialization or assignment can reopen a range only with a fresh readable fact.
Independent lowered verification recomputes the range inventory, and its full
serialization participates in the ordinary construction seal. Native emission
consumes these registered boundaries; full representation coverage and the
complete two-host debugger matrix remain required for production admission.

`MirSourceValueEvent` binds a concrete local to an existing typed SSA value after
a specific instruction. Original source-MIR verification reconstructs the event
inventory from canonical scalar loads, initializations and assignments; ordinary
SSA dominance/order verification also checks every event. The bounded profile
requires unique direct scalar binding storage and excludes loans, address
escape, ownership moves, receiver/drop obligations and place-bearing edge
transport. It does not infer source readability from a value's type alone.
Lowering independently derives and verifies block-local value intervals from
these events, lexical membership and local ends. Indexed scope segments and
per-local event lists avoid rescanning all events for every range. No range
crosses an unknown lexical segment or merges values across control-flow edges.

The canonical scalar-promotion, unreachable-block and in-place dead-instruction
mutators share source-table repair. Promotion invalidates the affected existing
place; deleting a lexical anchor invalidates that local's value location and
removes the dangling cut. Declarations and scopes survive as `OptimizedOut`,
without new storage. Promotion retains eligible value events at the original
instruction identities, including tombstoned storage operations. Removing a
referenced value definition, event point or lexical endpoint invalidates that
local's value events. Optimization provenance replay and independent lowering
verification bind this repair to the actual transformation. The in-place
mutator journals changed local policies, removed cuts and value events and
restores them on refusal. These are transport and repair controls, not an
alternate lifetime model or permission to fabricate optimized availability.

The compiler-owned optimizer vocabulary gate is described in
[Optimization](optimization.md#language-growth-conformance-gate). Body
verification runs its structural admission check before CFG, ownership, and
lifecycle reasoning, including for hosted startup. Unknown instruction,
operation, intrinsic, terminator, projection, operand, or failure vocabulary
cannot become a harmless fall-through. The same gate is used by optimizer
analysis entry points and independent source replay; effects remain owned by
`mir_effects`, not by the coverage catalog.

`mir_editor.h` exposes a deliberately narrow `MirEditor`.
Core MIR identifies bodies by `MirBodyAddress`, a GTI body kind plus owning
instance ID; instructions use stable `MirInstructionId`, and blocks use
`MirBlockId`. The editor never exposes mutable program vectors or retains
instruction pointers across an edit.

Current client-backed edits replace a computation with a local-fold or SCCP
literal, replace a branch terminator, promote one scalar place, attach one
safety discharge, refine one independently proved exact receiver call,
tombstone one dead computation, or remove one unreachable block. Exact
receiver edits preserve IDs, operand evaluation, invoke edges, failure origins,
and cleanup while refining the receiver place/type and selected static target;
canonical replay checks the complete evidence record. All queued claims are
checked before mutation and applied to a copy in
deterministic identity order. Touched bodies have required value-use/CFG facts
repaired, then the complete candidate is verified before commit. The editor
owns analysis invalidation: semantic edits invalidate the body cache, while a
metadata-only safety discharge advances the body revision and preserves the
explicitly valid analyses. Invalid, stale, duplicate, or malformed batches
leave the input byte-identical.

`MirPass` and the body-scoped `MirBodyAnalysisManager` provide the current
small pass framework. The manager revisions bodies and caches CFG/reachability,
dominance, value uses, effects, scalar-promotion inputs, safety proofs,
place-alias/escape facts, natural-loop/range facts, and sparse constants.
Each reachable block records its immediate dominator and the inclusive preorder
interval of its dominator subtree. An interval containment test answers each
dominance query in constant time. Unreachable blocks dominate no block.
Explicit preservation retains an analysis; unknown preservation invalidates
conservatively. There is no arbitrary insertion API, ID compaction,
incremental dominance update, memory SSA, or loop/memory transformation.

Semantic analysis chooses proven borrow endpoints; HIR carries them; MIR emits
and verifies them. Verification is an integrity gate, not an alias or last-use
analysis that invents missing semantics.

A global-origin function summary and every matching call instruction retain
one `BorrowOriginPlace`. Lowering materializes a symbol-rooted MIR place with
the summarized projections and creates the call-result loan from it. The
verifier rejects missing, forged, mismatched, receiver/argument-attached, or
wrong-return places. Under signature contracts (RFC 0004) a free or static
function's read-only `T&<static>` result that does not return one exact place
is a `Global` summary without a place: the declaration is the contract. Each
return then proves that its loan, every ancestor, stored dependency and
additional dependency is rooted in immutable, non-thread-local namespace or
static-field storage; any other root is an escape. At the call, the result loan
is a root whose source is the call's own returned reference value, so reads
load through the returned address and no caller place is conflict-tracked.
A free or static function's carrier result that no input can supply (no
reference parameter and no parameter holding a borrow) is implicitly `static`
in the same way when every stored reference path is read-only: its stored
call loan is rooted at the returned carrier value, a return that holds no
reference proves its empty alternative through the reconstructed complete
flow, and any other root is an escape reported as GTI-S2127. Writing, moving
or dropping that carrier's own storage (including its materialization as a
temporary receiver) never conflicts with the self-rooted loan: no caller owner
protects the static referents it holds.
Unretained loans must still reach their selected
full-expression `EndBorrow`; retained mutable loans follow the semantic lexical
endpoint. The MIR profile remains metadata: mutable process-wide storage is
rejected by semantics in the concurrent profile rather than reinterpreted by
lowering.

Temporary read-only carrier receivers may relay a stored reference nested inside
another carrier. The program verifier matches the complete source field path
against the receiver class's stored-reference inventory; a nonempty path alone
or an owned carrier prefix does not establish an external referent. The result
keeps that referent's owner loan after the temporary shell is destroyed.

A singleton argument reference-return contract checks every retained owner,
including secondary owners relayed by a consumed carrier. Immutable non-thread-local
static storage may additionally supply any region. Field-selected reference returns
may use a narrower dependency set only when complete-flow reconstruction actually
observed every normal return and normalized its dependencies against the enclosing
signature. The program-local proof cache retains these observations separately
from conservative declaration claims, including for functions without a complete
claim. Verifier-only flow composition may use an independently observed callee's
selected fields; public contracts remain unchanged upper bounds. A well-formed
claim with unknown body flow is not this proof. Unknown and recursive edges fall
back conservatively and retain owner checks. The cache is rebuilt for each MIR
verification, so no proof survives a program edit or optimization pass.

A call whose result is written in its receiver's class region
(`receiverClassRegionRelay`) borrows what the receiver stores, never the
receiver. Lowering parents a fresh temporary receiver's call-result loan to
the ancestry of the stored dependency its complete source field path designates
(the primary path or the matching additional dependency), so the shell may
end with its full expression while only that region's external owner stays
borrowed. A carrier result that maps the same single source field to its own
fields (a subview such as `holder.items().as_span().subspan(i, n)`) is the
same relay: its Stored group takes that ancestry too, rather than the
temporary's group, and the verifier admits it when the group designates
exactly the mapped result fields. A returned call result parented to a carrier formal's stored entry
relays that entry, as returning the designated field does; when the carrier
is a local relayed by a reference formal, `canonicalPlace` identifies the
dereferenced field as the formal's whole referent. The verifier admits the
temporary receiver input under the same summary shape, accepts the
call-result source one dereference below the designated stored path
(`staticStorageLoan`, `independentlyStaticTextBinding`), and lets
`referenceParameterReturnPublication` accept a local carrier whose single
initialization stores a call result sourced at the formal.

A transient call-result loan used only as the receiver of a non-borrowing
member call ends immediately after that call. Lowering carries the source HIR
receiver identity through call preparation and emits the same selected
call-result chain retirement used for consumed arguments. Reference and
borrowed-state results are excluded because they may retain the receiver's
provenance. This makes two independent scalar reads from a mutable container
within one larger expression sequential rather than leaving the first
receiver loan active until the expression boundary.

One MIR loan may name multiple carrier bindings for a shared read-only
borrow. It still has exactly one producer and one path-sensitive loan
state; a shared loan uses its active and inactive states. Ending it invalidates
every carrier simultaneously, and verification rejects any subsequent carrier
use or inconsistent state at a join. Each local reference carrier's
`Initialize` separately retains its physical address-source place, so sharing
one provenance identity does not erase the runtime alias chain.

Copy construction of a read-only stored-reference carrier adds a binding to
that same loan while copying ordinary shell fields into independent storage.
Moving transfers a binding, and destroying one alias does not end owner
protection while another carrier remains live. Assignment is absent because it
would reseat an established dependency. A mutable stored-reference carrier has
an exclusive loan and is noncopyable rather than gaining this shared state;
moving it transfers the exact carrier edge, and ending the final carrier
reactivates its suspended mutable parent.

A bounded exclusive reborrow instead lowers as a distinct mutable or read-only
child loan linked to one mutable parent. Producing the child suspends the
parent; `EndBorrow` for a child reactivates it only when no other active child
remains. Nested chains apply the same transition recursively. Known-disjoint
sibling-field children may coexist, and a suspended parent may still be used
through a known-disjoint projection. An ordinary reference without a stored
carrier dependency may also lend and read shared access while all overlapping
child accesses are read-only. Local and call-result shared children use the
same rule in either creation order; any overlapping mutable dependency still
excludes that access. A checked read-only call input retains this permission
both when prepared and when consumed by its invocation; the call need not
return a borrow. Its staged loan, when present, must still be active, and
call-input alias and stored-dependency checks remain required. A read-only child of a parent that
grants no mutation over the child's place shares access with every
overlapping read-only sibling, whatever the parent's loan kind; reborrowing a
payload of one read-only matched-enum binding therefore coexists with the
other read-only payload bindings. Verification rejects overlapping exclusive
use of a suspended parent, reads overlapping an exclusive child, a
read-only-to-mutable transition, or
inconsistent active/suspended state at a CFG join. The precise place model for
this analysis handles stable roots with named-field and checked-dereference
projections; it does not claim indexed, raw, or opaque provenance.

`MirLoan::exclusiveSource` marks a read-only loan produced through exclusive
access: the call or construction that produced it borrows a source read-only
from a `mut` receiver, from an argument bound to a `mut T&` parameter, or from
an input that carries a loan taken exclusively.
`excludesOtherAccess()` is true for a mutable loan or one with this flag, and
every rule above that lets shared children coexist uses it instead of the
loan's access, so such a loan admits no overlapping read and no shared
sibling, and its own access stays read-only. Lowering sets the flag from
`mirCallBorrowsExclusiveInput`, re-run to a fixed point over the body, and the
verifier recomputes the query for every producer and rejects a loan whose flag
disagrees. Because both use the same query, that check catches a cleared,
forged or stale flag, not an error in the query itself.

The query matches each read-only source the result borrows (the loan's own,
and each read-only additional dependency) to the inputs that may have
supplied it: `BorrowedFieldOrigin` entries whose result fields overlap its
designated field path, else every possible supplier. Among those, when some
input holds a loan whose source has the same root as the result's source,
only loans with that root count for what inputs pass on. A receiver is
exclusive when the callee's receiver is `mut`, or when it holds a loan taken
exclusively whose designated fields the call relays (a shared method
returning the region of a stored `mut T&`). An argument is exclusive when its
parameter is `mut T&` or the operand is a mutable borrow. Any input, a shared
receiver included, also counts when it passes on a loan taken exclusively
that the result does not descend from: lowering roots a carrier passed by
value, a reference stored into a nested carrier or a container, and a result
assigned or inserted rather than bound afresh on its source, so the lost
ancestry is read from what the input held. A loan the result descends from
already protects its source while the result is live.

A held loan was taken exclusively when it, or a loan it derives from
(through parent, stored-dependency and additional dependency edges), is
flagged or is a mutable loan other than a `Local` one, or has a mutable
additional dependency. The walk skips the body's own authorities (parameter
and entry loans) and the own access of a mutable `Local` loan (a named
`mut T&`), so a `mut T&` parameter or binding lent to a `T&` parameter or a
shared receiver, and a shared reborrow made through one, stay shared; a
`Local` loan's ancestors still count. Held loans are traced through
Loan operands; places (their loan, the loans carrying their binding, the
receiver's entry loans for a receiver field, and the producer of a value a
place is rooted on); `CallInput`, `Move` and `Load` definitions; and, for a
binding that carries no loan, the operands stored into it as a whole. A
literal holds none. The trace gives up after 8 steps, and an input whose held
loans cannot be traced counts as exclusive unless its type is a built-in
scalar. A consuming (`&&`) receiver is exclusive when a loan it holds, and
whose fields the call relays, was taken exclusively, and is treated as
unknown in the same way.

When the only reason a result is flagged is a loan taken exclusively that a
shared receiver or a `T&` argument passed on, the result is a shared reborrow
of that loan. `mirExclusiveResultThroughLoans` returns those held loans and
their parents up to the one that took exclusive access (or the held loan
alone when exclusive access reached it off its parent chain), and nothing
when the call's own access, an unknown input, or a loan passed on by value or
relayed also makes the result exclusive. The verifier lets a read-only loan
derived from one of them, a shared lend of one of them, and a read through
one of them proceed beside the flagged result, and lets a later iteration
store such a parentless shared result again, as Rust lets shared reborrows
of one `&mut` coexist. A write through them, a mutable child, and any other
access to the source still conflict.

A flagged loan whose producer took exclusive access itself (the query without
the shared-receiver relay) also protects the whole-binding places of the
carriers of its `Stored` ancestors, so a shared method on the carrier a `mut`
method was called through conflicts with the result. A result relayed by a
shared method leaves its carrier shared. Lending a mutable parameter, `Local`
or call-result loan conflicts with a live stored group on an overlapping
source when the group is flagged, even when the lend is shared, unless the
lent loan retains that group. `mirLoanAdmitsSharedAccess(loan)` is the
per-loan shared-only query for other checks: it is true only for an unflagged
read-only loan whose additional dependencies are all read-only. Using a
carrier shell beside an abstract stored entry does not touch the entry's
referent, but lending the shell (a borrow operand of a place that contains the
designated reference field) reaches the referent through the reference, with
no more than the reference's access: a mutable lend through a read-only
stored reference only reads the referent. It inspects
that loan alone; a caller that reasons about a chain applies it to each
ancestor. Carrier-flow shared-dependency matching (`mirPlainSharedDependency`)
excludes flagged loans. These conflicts report
`MirBorrowRejection::exclusiveLoan`, which the frontend words as access to
storage "while a reference obtained through a mutable borrow of it may still
be live".

Scalar-initialization dataflow covers integral, boolean, character,
floating-point, raw-pointer and null-pointer local storage. A checked local
`Borrow`, load, move or call input requires definite initialization, even when
later reads use a reference projection. Full-expression value temporaries keep
their separate exact lifecycle producer protocol. Debug queries retain their
existing integral-or-lifecycle coverage, and recoverable source-value event
publication retains its narrower integral type profile.

When lowering re-roots a projected place at a loan whose source is a
reference carrier itself — a reference parameter's entry loan rather than a
body-local referent place — the composed loan-source place spells the carrier
dereference explicitly before its remaining field or index projections.
Disjoint sibling-field receiver borrows reached through one mutable reference
parameter therefore each name their exact `[dereference, field…]` place, which
keeps them field-disjoint for verification and lets the backend key every
field projection to one concrete class instance.

Borrow-source canonicalization preserves a projected call-result referent.
The dependency origin of a call is not necessarily the address it returns:
`unique_ptr<Left>::operator->`, for example, depends on the owner but returns a
`Left` reference. A second call through `root->next` therefore retains the
loan-rooted `Left::next` place, with the first call-result loan as its parent;
it must not compose `Left::next` onto the `unique_ptr<Left>` binding. Program
verification independently requires this exact projected source rather than
accepting equality of flattened dependency keys. This repairs nested checked
arrow chains without backend inference or a public-wrapper name rule.

Reference initialization records both the retained provenance loan and the
exact runtime address place. Those identities may differ when several shared
aliases protect the same owner but accessors select different referents.
`referenceAddressRetainsLoan` checks a loan-rooted address against that retained
loan: it is either a descendant with exact typed call publication or a parallel
read-only publication over identical source and dependency identities. The
body verifier and independent C++ admission use the same identity query;
neither infers an address from carrier order or a coarse owner key.

A read-only local reference may capture an active, unretained read-only
call-result descendant while its mutable provenance parent is suspended. This
is permission only for exact `Initialize` into a reference binding already
listed as a carrier, not for an executable read or write through the parent.
Loan flow requires the complete address-producing ancestry and stored
dependencies to be definitely active, and permits no live mutable sibling.
The child keeps its existing full-expression endpoint and the retained parent
keeps its existing carrier lifetime. Calls, loads, mutations and returns do not
gain a general suspended-parent exception. This supports read-only nested
container references and unrelated source-defined accessors without changing
overload selection, escape rules, IR serialization or runtime loan tracking.

For a field or element projected from a fresh accessor result through a
shared local alias, lowering retains the checked call-result chain before
considering a shared join with the alias. In `auto& x = path[i].item`, the
accessor publishes the row address, the projection selects `item`, and the
ancestor loan still protects `path`. Joining the ancestor alone would leave
the field address without its typed base.

A reference binding that retains a borrowed call result keeps that call
result's own loan and adds itself as a carrier, whether the loan is a root or
already hangs from a parent. Lowering does
not end the call result and recreate a child loan from the receiver or
argument origin. Such a recreated loan cannot name the returned address for
backend publication, and its source place would record the returned referent's
type over a projection chain that derives the receiver subobject's — a place
no later stage can key coherently. A derived call-result chain whose links do
not already end at the retained loan's parent still normalizes
through that parent, so parent suspension and reactivation are preserved.

When the call's own argument or
receiver was already a borrowed call result, the retained loan is the outermost
link of a call-result reborrow chain: lowering keeps that link rather than
ending the chain and recreating a loan from the receiver or argument origin,
because the recreated loan cannot name the returned address and its source
place would record the returned referent's type over a projection chain that
derives the origin's. The links the retained loan reborrows carry nothing
themselves, but a parent must outlive its child on every edge, so they stay
live past the full expression that produced them and end together with the last
loan that reborrows them, child-first. Loan release by expression extent alone
would end such a link while the retained child is still active, which
verification rejects.

A reference binding that retains a call-result reborrow chain keeps that
chain's outermost link and adds itself as a carrier, including when the chain
already bottoms out at the retained loan's parent.
That is the shape a reference carrier produces: a reference parameter's entry
loan, or a local reference binding's loan, is what gives a retained loan a
parent at all. Lowering does not end such a chain and recreate a child
loan from the semantic place, and it decides before materializing that place.
The place records the returned referent's type over a projection chain that
stops at the parent loan plus the receiver subobject, so it can name neither
the returned address for backend publication nor one coherent referent for any
later stage — and a body that records it fails the emitter's place-coherence
scan even when nothing uses it. The links the retained loan reborrows stay
live for its extent, keeping every parent outliving its child on each edge, and
the owning scope ends the whole chain child-first.

Returning a read-only reference parameter directly uses the same transfer as
the by-value carrier and summarized call-result returns above. The parameter's
seeded `Parameter` entry loan is the body's whole-extent capability and has no
producing instruction, so it cannot become the escaping `Return` loan by
reclassification: nothing in the body would ever name the address the return
publishes, and a backend can only default-initialize that pointer. Lowering
publishes a fresh parentless escaping `Return` loan from the entry loan's own
source through one `Borrow` whose single `Loan` operand names the entry loan,
and retires the entry loan at that same instruction boundary. Local read-only
aliases of the formal still share the one entry loan and extend its carrier
set; only the escaping dependency is published separately. The verifier admits
exactly this forward — a `Parameter` entry loan carried by its own
projection-free reference-typed formal place, matching source place, non-
widened access, and an immediately following `EndBorrow` of the forwarded loan
— and continues to reject every other parentless `Borrow` from a `Loan`
operand. No body may record a loan that is at once `entry` and `Return`.

A local read-only alias can retain that same parameter authority while its
runtime address denotes an accessor's subobject rather than the parameter
itself. Such a return also carries the exact dereferenced alias place in the
`Loan` operand. Verification follows unique, dominating reference
initializations back to the same parameter dereference or a verified
call-result address, preserving type, access and stored dependencies throughout.
An accessor's dependency may instead name a checked field projection of that
formal, or of a uniquely initialized reference carrier retaining the same
parameter loan. `referenceParameterContainsPlace` proves that stable field-only
path back to the formal; it does not substitute the projected owner for the
accessor's returned address. Typed call publication still checks the exact
physical projected receiver, while a captured reference may retain the whole
formal's conservative lifetime authority. Raw, indexed or opaque origin paths
are not admitted by this field-containment proof.
Without an explicit runtime place, only the exact parameter referent type is
valid. Carrier membership or a same-typed unrelated alias cannot substitute
for this executable address evidence.

A lambda body holds each by-reference capture through a `Parameter` entry loan
on the capture slot, the closure-body analog of a reference formal's entry
loan. Call and construction lowering resolve a capture-rooted operand through
that loan exactly as a binding-rooted operand resolves through its binding
loan. A carrier made by a method of the capture's referent is therefore a child
of the capture entry, and it borrows the dereferenced capture slot, the
referent place a reference formal's receiver supplies, not the slot itself. A
read-only formal entry parents only read-only carriers: an exclusive borrow
taken through shared access to synchronized storage, such as a mutex guard, is
a root loan, as it is when the formal has no entry loan. A carrier returned by
a method of an accessor's result keeps that transient accessor chain alive,
child-first, up to the semantic owner, exactly as an accessor result passed to
a constructor does.

A capture whose referent is text, or holds stored references, also gets the
abstract caller-owned `Stored` entry a reference formal gets. The capture's
`Parameter` entry names that entry as its stored dependency, so a view read,
edited or replaced through `[&view]` or `[mut &view]` has the same exact shell
owner a view reached through a `std::string_view&` formal has. The shell check
matches the entry to its own capture slot; another capture of the same lambda
never supplies it. In the enclosing body, forming such a closure over a view
that borrows a local owner keeps that owner borrowed until the closure's last
use, as described under closure capture dependencies.

The closure environment, not a binding, holds a capture's entry loan for the
whole call, so that loan has no carriers and a body-local reference alias never
joins it as a formal's alias joins the formal's entry. The alias carries its
own physical loan below the entry instead: the call-result loan of an accessor
on the capture's referent, a fresh `Local` loan of the referent place it names
through the capture or through another such alias, or the loan of the alias it
copies. Releasing a finished
alias never folds the entry in as a transient link, so the body can still use
the capture after the alias's last use.

Semantics decides structurally whether a closure is a cleanup-bound carrier
(owner decision 2026-10-27): its environment is an aggregate of its captures,
so moving in an owner with a destructor beside a borrowing capture leaves an
ordinary loan that ends at the closure's last use. Only a capture that is
itself cleanup-bound makes the closure bound. Each lambda instance records
that decision (`lifecycleBoundBorrowCarrier`, `mir-v118`); program
verification re-derives it from the captures, as it does for a class from its
fields. A closure formation that moves such a carrier in produces the
closure's lifecycle-bound `Stored` loan. That loan follows the closure's
obligation through moves and by-value parameters, and ends only after the
closure's drop or a complete handoff, under the same rules as a class
carrier's. Inside the lambda body a by-value capture belongs to the closure
environment, which owns any release obligation it contains, as a caller owns
a method's receiver; the capture's stored entry is therefore not
cleanup-bound there, so the body is not bound by a destructor it never runs.

A payload enum whose alternative holds a cleanup-bound carrier by value is a
cleanup-bound carrier too. Its payload construction produces the enum's
lifecycle-bound `Stored` loan, whose complete dependency set the conditional
origin flow proves from the exact ordered inputs; the loan then follows the
enum's drop obligation like a class carrier's. Moving a constructed carrier
into the payload forwards that carrier's external ancestry: the payload's
dependency is not a child of the consumed carrier's group, while a copied
carrier's still is.

A body-local reference may share an existing semantic owner identity while
capturing an accessor's different runtime referent. Lowering accepts that
address only when its live, nonescaping call-result chain reaches exactly the
retained owner without widening access. The reference `Initialize` records both
the owner loan and the actual returned-address place. A later field projection
through this binding (or a direct reference alias of it) stays rooted at its
captured address; canonicalization must not append the referent's fields to the
enclosing owner or range. The transient accessor loans still end normally,
while the reference retains the owner's checked lifetime and overlap authority.
The same identity applies to a directly captured projected field address and
to an unprojected dereference of its reference carrier, not only to another
field access on that carrier.
This applies equally to source-defined accessors and allocation-backed members.

`MirRangeIteration` owns the bounded range exceptions. It names the exact
owner/range/iterator/sentinel bindings, strategy, access mode, parent range
loan, child element loan, condition/body/increment/cleanup blocks, and
owned-temporary drop. The consuming strategy has distinct source, cursor and
value bindings, no range or element loan, and an exact source-to-cursor move.
Body verification checks the condition's read-only cursor receiver, the
producer's mutable cursor receiver and original HIR identity, initialization
of the value binding from that producer, and the loop's cleanup successors.
Program verification binds the producer to the selected independent-value
method. Ordinary loop, call, failure and lifecycle lowering owns execution;
backends do not recognize a public container or consuming method name.
A fixed-array plan ties its dynamic index place to that
inventory rather than claiming general indexed-place disjointness. A
structural mutable plan carries the exclusive parent through the
source iterator returned by `begin_mut()`. An inline reference proxy keeps
three distinct identities: traversal authority, the producer-owned stored
cursor dependency, and the dereference call-result loan protecting cursor
storage. A projected accessor retains that actual returned address, not a
field appended to the coarse range owner. Nested shared loops cannot reattach
physical cursor/element bindings to a reused semantic owner loan. External
stored-reference-field dereferences remain a separate ordinary projection
shape; borrowed element type alone does not select the inline-proxy profile.
The hidden reference binding itself always contains borrowed state. Physical
proxy classification instead uses the selected dereference producer's resolved
nominal result traits. An ordinary owning class reached through an abstract
Stored-parent cursor retains that exact parent's iterator carrier and dependency,
without inventing a second physical cursor. Body verification checks the
producer's original HIR identity, receiver place, access and referent type;
program verification independently checks its selected dereference declaration
and nominal traits against the concrete class catalog. Rewiring a physical
cursor and falsifying the producer traits cannot manufacture the abstract
profile or shorten the proxy's lifetime.
A cursor-region value yield (`elementBorrowsCursorRegions`, published by
semantics and preserved by HIR) is a copyable borrow carrier whose
`operator*` signature writes only the iterator class's own lifetime
parameters. Its element retains a read-only, non-escaping Stored loan produced
by that dereference call; the loan's sources must be protected by a Stored loan
the iterator binding carries and must not lie in the iterator place. By value,
the element binding carries it directly; under `auto&`, the hidden
materialized owner carries it, the element reference's loan names it as its
stored dependency, and the owner's lexical drop starts at the direct
initialization from the nonfailing call. Program verification binds the
producer to a read-only zero-parameter `operator*` whose receiver result is
supplied by stored fields. Clearing the fact, borrowing the cursor, escaping,
detaching the cursor's protecting loan or erasing the supplier fields fails
verification.
A read-only reference yield in the cursor's stored region (`T&<owner>` from
an `operator*` of `Cursor<lifetime owner>`) over a borrowed-state formal keeps
no proxy: the element binding is carried by the cursor's own Stored loan, a
direct child of the range loan, and the selected dereference's CallResult on
the iterator is that loan's child. Verification admits that shape only for a
read-only structural range with one unambiguous, non-entry, non-escaping
cursor loan and exactly one dereference call on the iterator place; a mutable
element, a second cursor loan or a result parented elsewhere still fails.
Lowering ends descendants child-first before
increment and on `continue`, `break`, `return`, normal cleanup, and failure
cleanup. An escaping owned temporary is impossible because its drop follows
the final parent loan on every path. Every owned temporary with lexical drop
names its exact obligation, whose cleanup type is the owner's type; that
includes passive cleanup, where the class has no source destructor and no
field needing cleanup.

Read-only reference bindings over independent value yields additionally name
their iteration-local `elementOwner`, original `elementAccessSource`/value,
selected dereference declaration, and exact producer/owner drop obligations.
The producer is the selected read-only dereference on the hidden cursor, not
an arbitrary same-type call. A lexical result transfers its existing drop
obligation into the hidden owner through ordinary verified publication;
primitive values retain their trivial cleanup. The written element borrows
that owned place. Parent, stored and additional dependency paths must all end
before condition, increment, range cleanup or exit, and a body-local guard must
drop before the value it borrows. Both source and owner obligations are retired
at those boundaries. Out-of-body place accesses and escaping loans are invalid.
Reference yields instead preserve the producer's exact physical loan through
the hidden alias without copying or shortening its dependency set.

`mirRangePublishedInstruction` and `mirRangePublishedElementOwner` expose these
authoritative publication identities to the editor and optimizer. Current
canonical replacements preserve the producer, initialization and stable owner;
independent evidence replay checks the same rule. Unrelated computations in the
loop body remain optimization candidates. An actual scalar-promotion miss for
this owned binding reports its stable per-iteration publication requirement.

For a fresh hidden exclusive cursor, a zero-argument read-only endpoint may
need the range shell while the cursor retains its exclusive child dependency.
Semantics/HIR explicitly prove that the selected endpoint returns a value with
no reference or stored borrow. `MirRangeEndpointParking` then binds the exact
begin call, endpoint receiver stage/call, cursor, source range, and
`ParkRangeCursor`/`RestoreRangeCursor` instruction identities. Parking suspends
permission, not lifetime: the cursor and its retained dependencies cannot be
used, transferred or retired. The only permitted intervening instructions are
that exact read-borrow receiver stage and static endpoint call. Restore is
immediate after a nonfailing call or first on both Invoke continuations, before
sentinel publication or failure cleanup. The prior loan states are restored
before a cursor destructor can access its owner. Arbitrary control-flow edges,
extra operations, borrowing sentinels, forged origins and missing restores
fail closed. Ordinary independently written endpoint calls gain no such
permission. These instructions are loan-schedule optimizer barriers with no
runtime state; backends only erase their verified neutral representation.

A read-only plan may share a mutable parent. When the range expression is a
call returning `mut T&`, the plan's range loan is that call's mutable result
loan, and the element-owner and element loans may name that loan directly
instead of a read-only child. Verification still requires the declared
element access to be read-only in that case, and a mutable element access
requires a mutable range loan.

A mutable plan whose `disjointElements` holds lends elements that never
overlap. Loan verification uses this for a parentless shared Stored group that
a call or construction borrows from that plan's element, from a reborrow of it,
or from a value holding only such borrows: once the traversal
has entered its increment block, the group no longer conflicts with accesses
and reborrows made through the plan's own range loan. From the group's producer
until that edge it conflicts as usual, on any path. Only the traversal's hidden
bindings may carry the range loan, so every access that does not go through it
conflicts throughout: one to the owner after the loop, or the borrow that
starts another traversal.

Verification requires semantic, HIR, and MIR access modes to agree; a mutable
element loan must be a non-escaping child of the exact mutable range parent.
It rejects a detached or widened child, overlapping active owner use, missing
or premature `EndBorrow`, inconsistent loop edges, and a mismatched or missing
temporary drop. The backend consumes this verified plan. It does not infer range
lookup, invalidation, extraction lifetime, or cleanup from emitted C++.

`MirPrinter` must remain deterministic and address-free so tests and future
tooling can compare snapshots.

## Current Completeness Boundary

MIR is the sole executable-body authority for the production C++ backend. It
represents CFG, scalar and aggregate operations, places, calls, moves, loans,
raw-memory operations, drops, construction metadata, exclusive-reborrow
parent/child transitions, full-expression/lexical obligations, normal and
defined-failure edges, and use-def relationships. It does not own object or
vtable layout, calling conventions, native ABI spelling, or declaration and
generated-representation inventory. The `LoweredProgram` frontier combines
optimized MIR with those complete backend-neutral facts before any backend
runs. Some operation families also retain bounded verifier contracts rather
than one uniform materialization model; that is verification debt, not an
executable AST/HIR fallback.

It also does not yet completely implement
[Execution Section 4.2](../language/execution.md#42-evaluation-order). For the
admitted ordered call, method, operator and construction profiles, the verifier
requires a function receiver when applicable, argument inputs in exact
source/parameter order, and the final `Call` or `Construct` to form a strict
dominance/order chain. A read or mutable callable receiver uses its exact
borrow capability; an explicitly moved receiver uses a `MoveValue` receiver
checkpoint with its caller-owned full-expression lifetime, while a fresh
consuming receiver uses
`MutableTemporaryBorrow` with the exact once-callable capability. This
preserves an enclosing once-callable contract when exact selection falls back
to a read or mutable call operator. A scheduled constructor must have
no receiver and must retain its exact ordinary constructor target.
Verification rejects a direct unprepared operand, wrong
call-site, duplicate or abandoned checkpoint, swapped argument index,
type/role drift, and invocation before setup. Class-copy inputs additionally
require the exact copyable, non-borrowed source place. Class-move inputs require
the exact movable, non-borrowed materialized value. For ordinary calls, both
forms require a distinct caller-owned prepared-parameter obligation: copy
initializes it, move reparents the exact active source obligation when present,
and the final call transfers every stage exactly once. Scheduled ordinary
constructors use the same prepared-parameter transfer at invocation; their
verified construction-rollback obligations own the subobjects completed after
entry.
Borrow-source, callable-source, ownership, and loan-flow checks trace through
the checkpoint's one underlying operand.

A `ReadTemporaryBorrow` or `MutableTemporaryBorrow` receiver input names one
mutable materialization place produced by exact construction or a GTI
function or lambda call. A linear value uses its
value-rooted place; a branch-only value uses
the one hidden temporary slot already required to carry its conditional drop
through a CFG merge. The shared MIR materialization query accepts only those
two exact forms and resolves one producer/source identity for verification and
backend consumption. The producer strictly precedes the input; the input
strictly precedes all arguments and invocation. Exactly one matching value-drop
obligation is activated by successful production and remains attached to the
enclosing full expression. Verification also requires the selected non-static
GTI target, a call dispatch equal to the target's own (`Virtual` exactly when
the target is virtual, for read, mutable and consuming members alike), an
owner that is the temporary's concrete class or one of its recorded base
instances, receiver qualifier, result
non-escape traits, producer type, place type/access/source identity, and drop
descriptor to agree. This is an explicit MIR borrow schedule, not a native
rvalue convention.

An admitted borrowed carrier reuses this materialization and drop schedule.
`findMirTemporaryCarrierDependency` binds the exact producer/value, one
nonescaping `Stored` loan with its complete owner-dependency set, and
full-expression value obligation. A call-scoped reference argument can retain
another temporary in that same HIR full expression. The helper requires its
exact root, successful materialization and matching value/drop type; naming a
temporary place alone does not prove its lifetime. Independent loan and
lifecycle verification still rejects premature owner cleanup, mutation, moves,
missing dependencies and escaping references. This extends admission without
restoring semantic body-local loan identities removed by RFC 0004.
A separate `CallArgument` loan over the
temporary's physical shell
names that loan through `storedDependency`, not `parent`: the shell is not a
subplace of the external owner, and mutable shell access cannot upgrade the
external dependency. The receiver input records this physical loan and ends it
after invocation or before failure cleanup. The complete stored dependency set
and required ancestors remain live until the carrier's drop. Lifecycle verification rejects
early dependency retirement or transfer of the ephemeral receiver obligation;
ordinary returned/stored carriers keep their independently verified transfer
rules. Program verification checks the exact ordinary producer and selected
non-borrowing method, and the backend consumes this same verified schedule.

The exception is a carrier whose drop obligation has no active cleanup and whose
group is not lifecycle-bound. Its drop runs no code, so the dependency set need
only outlive the loans on the carrier's shell, which loan flow already orders.
Program verification checks the obligation's `requiresActiveCleanup` against
its exact type. Lowering uses this for a sequenced operand: the left operand of
`&&`, `||` or a binary `Compute`, and the condition of `?:`. When such an
operand completes to a built-in scalar, `retireCompletedScalarOperandLoans`
ends the loans it created that are no longer needed, child first, before the
next operand. It ends only:

- `CallResult` loans;
- the stored groups of fresh class, `std::string_view` or C-string temporaries
  that need no active cleanup and are neither lifecycle-bound nor observing.
  A composed carrier's group ends with all its additional dependencies.

It keeps any loan that is carried, escaping, an entry, lifecycle-bound,
two-phase, conditionally retained or reachable from the operand's result, and
any ancestor of a loan that stays live. It retires nothing at all when any
temporary drop registered during the operand has active cleanup
(`requiresActiveCleanup`) and a type that `typeMayHoldBorrow` cannot prove
borrow-free. That query is structural: built-in scalars and `void` hold no
borrow; classes and enums recurse into their type arguments, bases, fields and
payloads, and a class that records borrowed state, is a lifecycle-bound or
mutex-guard carrier or an opaque C handle, or is not described by the program
may hold one; arrays, unique and shared owners and raw pointers recurse into
their arguments; null pointers and function values hold none; every other
kind may hold one. MIR does not model every borrow such a temporary holds as a
`Stored` loan (the elements of a `std::vector` of guards built from
`o.get().n` read `o.n` in their destructors with no dependency edge to the
call's loan), so the absence of a hanging loan is no evidence that the
cleanup cannot use one. The temporaries themselves are still destroyed at the
end of the full expression.

For a conditional `std::string_view`, lowering keeps the union of the arms'
stored loans on the loaded result. Each completing arm initializes the same
hidden slot. Actual arm groups are retained even when an earlier expression
trait describes the view as ownerless. When classifying a call input's held
loans, a fixed-array initializer contributes the union of its element inputs;
an unknown element remains unknown and an exclusive element remains exclusive.
The verifier reconstructs the possible shared groups from the
initialization operands. This permits conditional join and cleanup only.
An arm's view made through a transient reference (`r->view()`,
`holder.get().view()`, a reference local) is a reborrow of that reference,
which ends with the arm. Initializing the slot roots such a group at the
storage the reference names, as a replacement store does (`rootGroup`), so
it is a plain shared group the verifier proves from the initialization.
A read-only call argument can borrow that exact slot through its matching
copy load and full-expression drop. The argument aliases the slot, so carrier
flow observes its current and expired contents again at invocation. The shell
loan has no single external owner to stand in for the arm set.

Calls inside conditional and short-circuit arms retain these dependencies
through the arm's existing conditional value drop. Only dependencies proven
against that drop, and their required ancestors, may have joined loan-state
sets at the CFG merge. An executable loan use still requires definite active
authority, and conflicts treat possibly live dependencies conservatively.
Direct child-borrow creation also rejects joined conditional states instead
of turning uncertain parent authority into an active child. Two-phase
reservations remain distinct from active siblings: a reservation does not
prevent a completed read sibling from reactivating their parent.
Conditional retirement is permitted only after independent lifecycle flow has
proved the carrier obligation inactive. This does not admit arbitrary
conditionally initialized references or add runtime lifetime tracking.

If construction fails after publishing a reference field, its stored loan
remains live through the partial object's rollback. Lowering inventories those
published loans separately from ordinary scope loans and retires them only
after armed subobject obligations are inactive. Independent verification rejects
early retirement, missing failure retirement, and retirement on the successful
constructor path, which must export the dependency to its caller.
Non-lifecycle-bound constructor entry loans also remain live until rollback
finishes. A later initializer can publish such a reference into a field and
change its final loan classification after earlier failure edges were built.
Those edges retire entry capabilities together with published dependencies,
child-first after subobject cleanup, rather than ending them before rollback
based on an incomplete publication inventory.

A read-only operator on an eligible stable-dependency borrowed-class prvalue uses
the same explicit `ReadTemporaryBorrow` schedule as an ordinary method. Other
already-supported read-only borrowed-class operator observations retain their
ordinary ordered `Value` receiver stage. Its source has an explicit full-expression
materialization/lifetime obligation and retains its separately verified stored
dependency loan. The stage aliases the source result without copying, moving,
or transferring that obligation. Native emission requires the exact source
value, stage site/role/type, unique result slot, activation, and scheduled drop;
it does not reclassify this carrier as a fresh owning temporary.

An ordinary-call argument may use `ReadTemporaryBorrow` only when its HIR
input names an exact fresh class/struct producer or a passive payload-enum
construction, and its selected parameter is read-only `T&`. Lowering
materializes the producer's exact mutable place, emits `BorrowRead`, and
attaches one `CallArgument` loan to the `CallInput`;
an explicit zero-input ordinary class `Construct` can be the bodyless generated
default producer. Body verification recognizes its exact structural shape; independent
program verification also requires the concrete owner's generated default
constructor and no missing initializer schedule. This shares the receiver
producer query and preserves all materialization, call-loan and drop checks.
The shared invocation-target query uses that same shape and concrete lifecycle
proof to classify this producer as executing no source body, rather than an
unknown call that could access unrelated persistent storage. Per-instruction
and transitive summaries retain its initialization without inventing user-code,
runtime, allocation or escape effects. An unproven construction boundary keeps
conservative unknown memory/call/trap and escape effects; persistent-storage
checking cannot dismiss it merely because the instruction is a construction.
A required explicit
or implicit field initializer, or inherited-base initializer, instead has an
exact concrete constructor schedule whose transitive effects remain checked.
Missing or forged generated-constructor authority cannot suppress those effects.
As for receiver inputs,
a linear value uses its value-rooted place. A call evaluated only in a
conditional arm or a `&&`/`||` operand borrows the one hidden temporary slot
that carries the producer's conditional drop through the CFG merge. The merge
retargets the producer to that slot, and the loan, which already ended inside
the arm, names it. Both the loan rule and the input rule admit only those two
forms through the shared materialization query.
On an invocation failure edge, lowering retires the failed producer's
provisional result loan, if present, then ends its temporary argument loans in
reverse argument order before draining surrounding expression loans and
owners. A reference returned while evaluating a later argument cannot move
ahead of this call-scoped epilogue merely because it was created later.
The normal successor has the same reverse temporary-input epilogue; the
independent verifier checks both successors.
An argument may also name an initialized join-result slot through that
query's exact self-slot Load/Move transport. It does not create a second
object or activate a second owner. The independent lifecycle check requires
the slot's exact value-drop obligation definitely live at the borrow on
every incoming path; the non-escaping loan still ends before its later
transfer or cleanup. This applies equally to ordinary conditional results
and scoped macro results, without a library-type exception.
A passive scalar or plain-enum value owns no storage another value could
borrow, so any call that publishes one, including a closure invocation or an
intrinsic, is an admissible producer; the other referent families keep their
exact construction, callable or source-call producers.
The loan is active while later arguments are prepared and ends in
reverse temporary-argument order immediately after the call, or at the start
of both normal and failure successors for an `Invoke`. The producer's one
full-expression drop remains independent and follows the loan end; for a
branch-only value it is the conditional drop after the merge, and failure
edges inside the arm drop the definitely active slot. Verification rejects a
mutable/projected/wrong-type place, a hidden slot detached from the exact
producer identity or naming another temporary's slot, a native or
declaration-only target or non-scalar producer, borrowed state, an escaping result,
producer/input reordering, premature or missing loan ending, and a missing,
duplicate or unconditional post-merge drop. The backend therefore consumes a
complete schedule rather than relying on C++ reference lifetime rules.

Fresh read-only callable arguments extend that same schedule with exact
`Closure` and `FunctionItem` producers, not an implicit owning copy. A closure
containing borrowed captures must have its own producer-published `Stored`
dependency group. Its `CallArgument` shell retains that exact group as
`storedDependency`; independent closure verification still proves every capture
identity, selected origin, access and parent dependency. The shell loan ends
after the call, while captured dependencies survive until the full-expression
closure cleanup finishes. Missing, substituted or prematurely ended capture
dependencies are invalid MIR. The ordinary confined callable contract and
invocation capability checks remain required independently of materialization.

An ordinary enum observer and the generated `has_value` observation for
source-defined propagation use the same schedule. Their materialization may be the
exact typed `PayloadConstruct` producer, checked against the enum's alternative
table, rather than a class constructor. The complete full-expression lifetime
obligation remains mandatory, including for passive payloads; the call loan
still ends on every normal and failure successor. This does not permit an
observation to return or retain a reference to temporary enum storage.
Passive enum representation retains the existing SSA value, rather than
allocating a class lifetime slot. Its view requires an exact unique
`PayloadConstruct`, typed alternative, materialization, read loan, call stage
and full-expression obligation. Subsequent passive copy/transfer stages keep
that same value; owning or reference-bearing alternatives are not admitted by
this representation rule.

An ordinary-call or constructor argument may use `MoveBorrowedTemporary` only
for the corresponding HIR input: one exact fresh GTI call result of the same
concrete class type as the selected by-value parameter. Lowering assigns the
successful producer result its one value-drop obligation, emits the move checkpoint, and
reparents that obligation to the prepared parameter before invocation.
Verification requires the producer, parameter, concrete selected instance,
input order, full-expression, and success/failure cleanup edges to agree. It
also rejects a copy, duplicate transfer, abandoned producer drop, or second
destruction. The owner's stored loan survives the shell transfer until its
existing full-expression endpoint. Other supported constructed/copied borrowed
carriers use the ordinary exact copy/move input contracts; they do not acquire
permission to escape or shorten an owner loan.
Borrowed lambdas retain their separate confined-callable lowering; this input
rule covers nominal class/struct carriers, not arbitrary borrowed values.

This schedule admits a completed mutation before a later overlapping borrow:
the mutation and its success edge precede the borrow producer, that producer
precedes its indexed input, and all inputs precede invocation. Existing loans
still conflict with mutation. The reverse written order remains invalid, as do
simultaneous exclusive aliases and later reads under an earlier exclusive loan.

Other calls and expression families still rely on ordered MIR produced by
recursive lowering rather than a dedicated verifier-visible materialization
schedule. Their emitted execution still comes from MIR, but the verifier has
less structural evidence with which to reject a malformed producer. The
remaining schedule work includes broader borrowed-state class parameters,
generated special construction, target/result placement, general pack
operations beyond `PackFold`, unresolved callables, and more uniform partial-
construction and rollback contracts. Module MIR owns the verified source-
graph-derived initialization schedule, and the hosted adapter executes that
schedule through the implemented `Module/0` body.

`PackFold` retains a bounded HIR expansion proof, but each concrete element now
has a unique ordinary call identity and the same `CallInput` schedule as other
calls. HIR verifies the source-pack order, concrete types, source-prefix copies,
parameter positions and selected function instances before MIR lowering. MIR
independently verifies the concrete pack binding, read-only element projection,
resolved traits, exact target/signature, unique staged-input consumer and input
order. Prefix borrowing therefore starts at its checkpoint, not merely at
invocation: later input evaluation, including a TLS initializer, cannot
invalidate it. Each invocation completes before the next element's fresh input
evaluations. An empty expansion evaluates none of those inputs.

Legacy compact reference operands retain invocation-time protection against
hidden persistent-storage effects even without a named source loan. This
general operation-family check does not substitute for the earlier checkpoint
of an ordinary staged input or authorize new complex input producers. Scalar
reference inputs of calls also require independently initialized storage;
raw address formation and storage-lifetime-start destinations remain distinct.
Physical pointee checks distinguish an object place from a reference-valued
formal-pack element. For an exact single `PackElement` projection, the verifier
resolves the binding's concrete pack and element index, checks the complete
projected type and carrier facts, and derives the element reference's pointee
and access. The immutable carrier does not make its referent immutable. This
does not unwrap arbitrary reference-typed places or waive unrelated type,
origin, index or access mismatches; ordinary exact/public-base compatibility
still applies to the derived referent.
No metadata asks a backend to iterate a source pack or instantiate a target.

Program v103 adds the resolved `threadConfinedCallback` declaration fact and
`ThreadConfined` adapter policy. It represents first-use binding in the existing
`NativeCallback` instruction, not an AST-only emission path. The program-aware
effect query preserves passive legacy pointer formation, but thread-confined
conversion is runtime-invoking, potentially trapping, non-removable and
non-speculatable. The context-free query conservatively permits binding effects.
MIR verifies adapter policy against its target's declaration fact, and detached
LoweredProgram v19 also verifies that fact against its declaration row.

Native callback conversion has one program-level representation contract.
Each `MirNativeCallbackAdapter` copies the exact HIR adapter identity and adds
the concrete target's defined-failure effect, the
`TerminateInvocation` containment policy, and the requirement to catch native
exceptions. The producing MIR value references that row. Verification rejects
a missing, stale, reordered, owner/member, external, signature-mismatched, or
unsupported concurrent GTI adapter before a backend sees it. The exact
C-thread entry additionally retains `CThreadCallbackKind`: `ThreadEntry` for
`int32_t(void*)`, `OnceInitializer` for `void()`, `ThreadConfined` for an explicit
source contract independently of native signature, and `None` outside the concurrent
profile. HIR/MIR reject missing, swapped, or forged roles. The
backend consumes the role to enter/leave the exact registered runtime callback around
the verified target invocation, retaining the existing terminating failure
firewall. Callback thunk text
and calling-convention spelling remain backend representation choices; MIR
owns the executable target and containment decision.

An indirect native `Call` instead carries `nativeCalleeType` and a staged
receiver value. It has no function, lambda, constructor, body, or adapter
target. `isMirNativeIndirectCall` checks the exact admitted signature, result,
argument roles/types, receiver `CallInput`, lexical `ForeignPointerCall`, and
absence of a GTI failure channel. The ordinary ordered-input verifier checks
callee-before-arguments scheduling and single invocation, while generic
callable verification retains the concrete parameter boundary. Empty concrete
semantic failure facts shadow deferred generic facts rather than falling back
to an inapplicable callable failure channel. Foreign effects remain
conservative: no GTI body-effect summary is inferred from an arbitrary address.
Production emission reads this verified signature and staged value, reusing
the ordinary native ABI operand bridge; it does not resolve a source name or
consult AST/HIR to discover a target.

MIR v57 retains `CThreadRuntimeOperation` on exact private native declarations.
Create/join stay ordinary native `Call` instructions with explicit
`ThreadSpawn`/`ThreadJoin` synchronization, not managed-task intrinsics. Verified
hosted plans include exact `BeginCThreadRuntime`/`EndCThreadRuntime` native calls
after module initialization and after normal entry cleanup, respectively.
Verification checks declaration signatures, synchronization identity, callback
policy, and the complete hosted ordering. The C++ backend admits these rows as
part of the hosted schedule; it does not discover lifecycle from public wrapper
names. The detached declaration/adapter contract is serialized as
`lowered-program-v9`.

`mir-v101`/`lowered-program-v17` retain `ProcessMemoryRuntimeOperation` on the
exact private native declarations of the process allocator's runtime ABI
(`std/detail/memory_capabilities`'s `gti_internal::runtime` block): the native size and address
alignment queries, the POSIX pointer-size/`ENOMEM`/`EINVAL` queries, POSIX
allocation and release, and the Windows aligned allocation pair. Semantics
classifies only C-linkage, bodyless, non-generic, compiler-private
declarations of the trusted `std/detail/memory_capabilities` unit whose symbol and signature both
match the shared table in `process_memory_runtime.h`; an application
declaration of the same symbol stays an ordinary native boundary. HIR and the
lowered builder exact-compare the field, the lowered verifier requires private
identity, and MIR verification re-derives the operation from the symbol and
signature and requires C linkage, declaration definition kind, no owner or
arguments, and the target-selected family (Windows aligned pair, POSIX family
elsewhere). Calls remain ordinary native `Call` instructions; no body
operation changes.

`deriveMirProgramEffectSummaries` gives a classified declaration this local
summary instead of the conservative native boundary, and `summaryForAddress`
lets callers consume its verified stored summary. Every operation invokes the
runtime and is target-dependent; none synchronizes, runs GTI code, traps,
reads place or unknown memory, or retains an argument. Allocation additionally
`allocates`; POSIX allocation writes its `int32_t*` status pointee, and release
retires a block that holds no live object under the lease contract. Both are
stated as `writesUnknownMemory`, the current vocabulary's sound stand-in for
an exact-pointee write and for retiring storage. The free-to-next-allocation
ordering inside the native allocator carries no GTI-visible value, so it is
not `maySynchronize`. Removal, reordering, and speculation remain denied;
allocation elision is a separate mechanism. Verification rejects a forged
symbol, signature, linkage, definition kind, operation, unrelated
classified declaration, or target family, and an erased classification
whose callers keep the precise summary.

MIR tracks temporary identities, lifetime starts, transfers, reparenting,
active drops and LIFO full-expression obligations. Ordinary calls have
caller-owned parameter stages and can initialize cleanup-owning results on
an edge. Verify borrowed inputs, result and target places, operators, branches
and constructor publication through their exact contracts. Extend these facts
for new inputs, inline publication or immovable transport.
Program initialization already has a dedicated plan, per-block
`ProgramInitializationStepId`, production body route, and hosted containment
adapter.
The verifier must reject use before materialization, duplicate target
evaluation, invocation before parameter setup, cleanup-state mismatch at an
edge, and a boundary with a live untransferred obligation. A structural edit
that changes those regions invalidates and rebuilds their schedule and cleanup
facts.

MIR now carries exact local possible-outcome sets, snapshot-local origin
anchors, their verified artifact-local site IDs, the immutable artifact
descriptor, and direct/virtual/constructor/callable propagation identity. Any
such operation projects conservatively to `mayTrap`, making it
non-speculatable, non-removable, and non-reorderable, but the structured
identity remains the authority. Eligible checked scalar computations, loads, and ordinary calls now carry
verified fixed record, normal/failure successor, LIFO cleanup, and propagation
edges in every value position of a function, lambda, module, destructor, or
hosted-startup body: eligibility is position-independent, a nested detector's
failure edge drops the live temporaries and prepared owner stages recorded at
that point, and a full-expression-root ordinary call may still initialize one
cleanup-owning result on its success edge. Any call that arms a result drop on
its success edge receives this failure control flow, whatever the result's
drop kind: a cleanup-free payload enum materialized in a temporary slot for a
call's read borrow arms its slot obligation there too. A lexical result that is the direct
initializer of one binding may instead name that exact destination; its sole
`Initialize` consumer is required on the normal successor. The original
checked-scalar profile is not the
complete present-day failure vocabulary: owning results, constructors,
field/module initialization, failure-capable destructors and double failure
have their separate publication and cleanup contracts described above.
A completed constructor subobject arms `ConstructionRollback`, so failure
drains only already-built subobjects. Selected generated-default and
field-initializer schedules preserve the same successful-publication rule;
an unstaged construction shape is not automatically admitted. Loan-producing
operations likewise need their exact success-publication proof: a failure path
must not end or use a loan that the operation never produced, or end its
parent ahead of a live child. The admitted checked-borrow and reference-result
protocols supply those facts; they do not establish a blanket exemption for
new borrowed-result families. The general body emitter validates each complete
caller-to-callee record route and hosted containment before emitting failure-form text. Broader
forms are still required by
[Execution Section 4.10](../language/execution.md#410-defined-runtime-failure).

The checked-scalar verifier no longer accepts an arbitrary valid failure
code/detail pair on the first integer production family. Signed and unsigned
addition, subtraction, and multiplication name their exact overflow detail;
division always names `division_by_zero:integer_division` and adds
`integer_overflow:division` only for a signed result domain; remainder names
only `modulo_by_zero:integer_modulo`. Each shift always names its direction's
`shift_count_out_of_range` outcome and adds `negative_shift_count` only when
the count domain is signed. Negation requires a signed result domain and names
`integer_overflow:negation`. An integer conversion names
`numeric_conversion_out_of_range:numeric_cast` exactly when the complete
source domain is not contained in the destination; a widening/safe-domain
conversion must carry no stale origin, site, or record. Float conversions remain
outside this bounded integer verifier family. Physical-place integer compound
assignment and increment/decrement lower to an ordered
`Load`/`Compute`/`Compute(Convert)`/`Assign` schedule, omitting the conversion
when the arithmetic and destination domains agree. Semantics records the
promoted arithmetic domain in `ExpressionInfo::updateArithmeticType` and
authors separate arithmetic and narrowing failure origins at the source
operator. HIR retains those facts; MIR never splits or invents an origin.
The prior destination is read before the right operand, and the only write
occurs after both checks succeed. Postfix retains the original narrow value;
prefix and compound assignment retain the committed narrow result. Bare
instance-field destinations and explicit receiver projections use the same
primitive schedule. The general C++ MIR emitter consumes every
physical-place operation in this family. A selected class subscript stages its
exact returned reference as one loan-rooted place before the primitive update;
the accessor is evaluated once, not separately for the read and write. The
older unstaged class-index representation retains its closed compound boundary
only where no returned-reference place has been staged. The emitter admits
each operation in this fixed-integer allowlist only after both MIR verification
and representation preflight.

The bounded `Invoke` family accepts a trivial scalar result, an eligible
cleanup-free nominal call result, or the exact cleanup-owning result obligation
of an eligible ordinary call. A nominal call needs its failure edge in nested
argument positions as well as at a full-expression root, even without a result
drop identity: the consumer's prepared slot is initialized only after the
producer succeeds. A fresh class constructor used as
a prepared by-value argument has the same requirement, including when the class has no active
cleanup. Fixed source expressions before a pack expansion use the same
evaluation context as ordinary arguments. A fixed closure input uses its
ordinary copy or move stage, including cleanup of captured owners. When
one trailing pack binding represents zero or multiple concrete parameter
slots, the verifier checks its exact suffix before reconstructing entry
dependencies for the fixed prefix, including enum alternatives.
The verifier independently derives
that context from the exact indexed `CallInput`; earlier prepared owners remain
live until invocation and are unwound if construction fails. Other constructor
destinations retain their own publication contracts. Scalar values
remain usable only from the normal successor. An owning result stays
uninitialized on the failure edge and is initialized by an explicit lifecycle
event only on the normal edge. A value-rooted producer slot cannot claim to
be initially available independently of its drop activation; the verifier
rejects that contradictory lifetime as well as failure cleanup or use that
assumes otherwise. For a class result, production C++ emission additionally
proves that the result has one exact consuming `Initialize` into matching
uninitialized lifetime storage, or uses a dedicated discard slot. A cleanup-free,
non-borrowing class result may also replace a bare mutable binding through the
existing uninitialized SSA lifetime slot. Its exact single-use assignment must
immediately follow the call or begin its `Invoke` success block; generated
move assignment publishes only after success and immediately ends the moved-from
representation shell so loop re-entry can reuse the stage. This is a structural
rule for ordinary classes, including fixed-array fields, not a container-specific
exception; owning or borrowed results retain their separate MIR lifecycle and
loan protocols. The callee
constructs directly into that address and the caller engages the slot only on
the normal edge; default construction followed by assignment is not a valid
publication implementation. A plain class-returning call uses the same exact
destination proof and direct construction. Eligible class-value parameters are independently staged in
caller-owned storage before the call and transferred only when the callee
begins. If a later exact scalar argument root detects a local failure or
propagates through an otherwise ownership-free static direct call, its `Invoke`
failure edge destroys every earlier prepared stage exactly once. Direct-call
propagation has no local site and forwards its existing fixed record unchanged.
The normal path continues argument setup and only the final outer call transfers
those earlier stages. The verifier derives this relationship from the operation
result, exact indexed `CallInput`, dominance, failure identity, and prepared
obligations rather than trusting new serialized metadata. These focused argument
probes do not certify every combination of nested
owning parameters/results, borrowed results, constructor destinations,
assignments and class-valued joins. Admitted forms use their separate verified
materialization, transfer and cleanup contracts; unsupported combinations must
extend those general facts rather than bypass them. The
implemented scalar block-parameter vocabulary does not change owning result
publication.

A reference return may form its outgoing loan before local cleanup finishes.
If that cleanup fails, no reference is published: its failure edge ends the
pending return loan before draining the remaining locals. Ordinary successful
cleanup leaves the loan available to the Return terminator. Loan dataflow
verification rejects an abandoned return loan that survives a failure exit.

Cleanup blocks forward the same record through supported initialized and
partially initialized shapes to the selected hosted, callback, or managed-task
boundary. A second origin during primary-record cleanup routes the fixed
emergency envelope through `TerminateCleanupFailure`. The generated managed-
task adapter hands ordinary or emergency records to worker-owned runtime state
only after that verified cleanup. Destruction of the transferred callable and
its captures is the final task-entry cleanup phase: one failure becomes the
worker result, a failure after an existing worker record completes the
`GTI-R0014` envelope, and a third failure is an integrity termination. Explicit
or automatic join re-raises the resulting record on the joining thread. The
same representation supplies reusable boundary
primitives consumed by the same-thread native callback adapter. Foreign-thread
callback and E-EMBED-01 rows can integrate without changing the failure effect. The
verifier must reject missing/forged sites, origin-incompatible
categories, a propagating edge that re-sites or rewrites the record, a normal
result used on the failure edge, and cleanup/control-flow joins with mismatched
record state. Optimizers preserve the first observable origin, site, cleanup,
and prior effects.

Functions, constructors, destructors, lambdas, class initializers, module
initialization and hosted startup retain their MIR identities. LLVM consumes
the verified program. Reject unsupported shapes before publishing artifacts.
The [former C++ emission labels](archive/engineering-history.md#mir-emission-history)
have no role in production admission.

MIR retains explicit source or identity-fold provenance for every rewritten
`Compute`/`Literal`. The verifier requires a rewritten literal to retain an
exact dominating, same-typed MIR identity chain to its original literal.
`LoweredProgramBuilder` therefore consumes the MIR proof rather than a HIR
replacement table and exact-checks source-to-optimized coherence before
publishing the backend contract.

When a required operation lacks representation or verification, extend MIR
and its consumers. Preserve phase authority through the [backend handoff](backend.md).
