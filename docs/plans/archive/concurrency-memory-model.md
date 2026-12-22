# GTI Concurrency And Memory-Model Proposal

> **Plan status:** D-MEM-01 proposal complete and superseded for normative
> decisions by [ADR 008](../../decisions/008-safe-concurrency-memory-model.md),
> [execution semantics](../../language/execution.md#49-concurrency-boundary), and
> [ownership semantics](../../language/ownership-and-lifetimes.md#concurrency-transfer-and-sharing).
> D-MEM-02 adopted the boundary; the first owned thread vertical slice landed
> in 0.309.0 and the public `std::thread` plus
> `std::thread_result<Result>` surfaces are complete in 0.313.0. The public
> scalar `std::atomic<T>` surface, including the accepted explicit order
> matrix and fixed-width integer fetch operations, is also complete. The
> owner-tied mutex/guard slice is complete as well.
> Scoped borrowed `std::parallel_invoke`, safe scalar atomic wait/notify and
> source `thread_local` storage are also implemented. Reconciled 2026-10-28;
> remaining families are the omissions in the canonical concurrency contract,
> not these already delivered foundations.
> ADR 012 supersedes this proposal's former pre/post-1.0 scheduling split. Its
> technical prerequisites remain evidence, while the bounded public
> concurrency profile is now systems-readiness work.

Original design baseline: GTI 0.93.0. Current implemented policy is documented
in the canonical language and architecture documents linked above.

This document records the boundary used by delivered managed threads, scalar
atomics and mutex guards, and the remaining prerequisites for broader
synchronization/lifecycle profiles and general callbacks entered from foreign
threads. The separate bounded
unsafe `<std/cthread>` surface is implemented, not a future managed-thread
replacement. It is design and implementation-matrix evidence,
not current source authority. Current behavior remains defined by
[`docs/language/`](../../language/), and implementation order remains owned by
[`implementation-sequence.md`](implementation-sequence.md).

The proposal deliberately uses the neutral semantic terms
**transfer-capable** and **share-capable**. ADR 008 adopted those terms without
requiring them to become source keywords or public concept names.

## Recommended Decision Summary

1. A well-formed program using only sound safe GTI operations cannot have a
   data race. Thread-boundary capability failures are diagnosed before backend
   entry. A data race manufactured through `unsafe`, an unsound safe wrapper,
   or native code is undefined behavior under a specific unsafe obligation.
2. Add two independent semantic type facts: transfer capability permits a
   value's ownership, use, and eventual cleanup to move to another thread;
   share capability permits concurrent shared read-only access to one live
   value. They are not aliases for copyability, movability, ownership kind, or
   a C++ backend trait.
3. Derive both facts structurally for ordinary safe values. Allow a safe
   negative declaration. Permit a positive assertion that overrides a
   structural or cleanup/native-resource denial only as an explicit unsafe
   nominal promise.
4. The first executable thread model transfers only owned values. References,
   borrowed-state carriers, raw pointers, and borrowed captures do not cross a
   thread boundary. Scoped borrows require a later structured-join proof.
5. `mut` remains a local binding/place permission and grants no synchronization
   or cross-thread access. Concurrent mutation is exposed only through
   compiler-validated interior-mutable abstractions such as atomics and
   mutex guards.
6. The atomic surface accepts fixed-width integers and `bool`, defaults to
   sequential consistency, and promises neither lock freedom nor C-compatible
   layout. Explicit orderings are `relaxed`, `acquire`, `release`, `acq_rel`,
   and `seq_cst`; there is no `consume` ordering.
7. The first public thread is an owned, move-only, join-structured handle. It
   accepts one consumed transfer-capable task and owned transfer-capable
   arguments. Destruction joins an outstanding thread. Detach and cross-thread
   borrows are later features.
8. GTI defines sequenced-before, synchronizes-with, and happens-before itself.
   Spawn, successful join, atomic operations, and future lock operations carry
   explicit GTI semantics through HIR and MIR; native C++ ordering is only a
   lowering mechanism.
9. A native thread enters GTI only through a validated runtime attachment and
   generated callback boundary. Raw pointers, retention, synchronization, and
   callback lifetime remain explicit unsafe proof obligations.
10. Adopt the semantic boundary before public execution. Implement
    transfer/share facts and concurrent-global policy first, then deliver the
    bounded public SC atomic/thread/mutex profile for the work-queue readiness
    outcome.

## Baseline Facts This Proposal Preserved

At proposal time, GTI already had a substantial single-threaded memory-safety
foundation:

- semantic values distinguished places from values, read-only from mutable
  access, value/borrow/unique/shared ownership, copy/move availability, and
  lexical destruction;
- `T&` was a non-null read-only loan and `mut T&` was an exclusive writable
  loan; retained loans, reborrows, parent suspension, and proven endpoints were
  semantic facts preserved through HIR and MIR;
- raw pointers were nullable non-owning values, created no semantic loan, and
  required lexical `unsafe` for address formation, access, arithmetic, and
  pointer-bearing C calls;
- violating an unsafe raw-pointer validity, lifetime, alignment,
  initialization, bounds, provenance, aliasing, native-retention, or
  concurrent-access obligation was already undefined behavior;
- class lifecycle was structural, declared cleanup suppressed copying, and
  active cleanup transferred exactly once during movement;
- globals and static fields existed, including mutable scalar storage, while
  unique owners and borrowed-state values were already rejected in global or
  static storage;
- lambdas took immutable copy snapshots or explicit owned
  `[target = std::move(source)]` captures of local values, rejected reference
  and stored-borrowed-state captures, and were non-escaping; and
- MIR had conservative reads/writes, calls, moves, loans, drops, raw-memory
  effects, and `maySynchronize`, but no atomic order, thread operation, or
  cross-thread edge. The C++ backend still emitted bodies from AST/HIR facts.

The proposal composed with those facts. Its implemented thread slice does not
replace the borrow checker with a separate concurrency checker or treat C++
`std::thread` and `std::atomic` behavior as language authority.

## Abstract Concurrent Execution

### Threads And Sequencing

A **thread of execution** is one ordered execution agent with its own call
stack, automatic storage, and thread-local state. The initial thread begins
after program-wide initialization. A managed thread begins only through a GTI
spawn operation. A native-created thread becomes a GTI execution agent only
after the runtime successfully attaches it at an approved entry boundary.

**Sequenced-before** orders evaluations within one thread according to the
strict left-to-right evaluation and full-expression contract adopted by
D-EXEC-01. Compiler or backend reordering may not change observable behavior
or any happens-before relation.

A **memory location** is one live scalar object or one non-overlapping scalar
subobject. Fixed-array elements and distinct non-overlapping fields are
different locations. Object lifetime transitions conflict with access to the
same object or affected subobject.

An access is:

- an ordinary read or write;
- an atomic read, write, or read-modify-write; or
- a lifetime operation that begins, moves, replaces, or ends a live object.

Two accesses **conflict** when they touch the same memory location or
overlapping lifetime and at least one is a write or lifetime operation.

### Synchronizes-With And Happens-Before

**Synchronizes-with** is created only by a GTI operation whose contract says
so. Conservative optimizer barriers and unknown calls do not themselves
create a language-level synchronization edge.

**Happens-before** is the transitive closure of sequenced-before and
synchronizes-with. The first executable profile provides these edges:

- every evaluation sequenced before a successful spawn happens-before the
  first task evaluation;
- completion of a task happens-before a successful join returns;
- every sequentially consistent atomic operation participates in the one
  program-wide sequentially consistent order; and
- a mutex unlock synchronizes-with a later successful lock acquisition of the
  same mutex.

The implemented acquire/release atomics add the edges specified in
[Explicit Atomic Orders](#explicit-atomic-orders). Native code creates a GTI edge
only through an ABI/runtime contract recognized by the compiler and runtime or
through an unsafe wrapper whose correctness proof establishes the same edge.

### Data Races And Undefined Behavior

A **data race** occurs when two different threads perform conflicting accesses,
at least one access is non-atomic, and neither happens-before the other. Mixing
an atomic access with an ordinary access to the same live location is therefore
not a synchronization shortcut; it is still a data race without ordering.

The recommended rule has two layers:

1. Safe GTI APIs, type capabilities, ownership transfer, borrow checking,
   globals policy, and synchronized wrappers make a data race unrepresentable.
   A source-visible violation such as moving a non-transfer-capable value into
   a task is ill-formed.
2. If unsafe raw-pointer code, an unsafe capability assertion, retained native
   state, or foreign code violates its synchronization proof and causes a data
   race, behavior is undefined. The obligation is attached to that unsafe
   boundary, not to ordinary safe code.

This is consistent with the existing raw-pointer contract. Defining arbitrary
races as nondeterministic values or dynamically trapping would require global
instrumentation, would not compose with native hardware, and would prevent
normal optimization. A conforming safe library wrapper remains responsible for
meeting the unsafe proof for every input its safe API accepts.

Conflicting accesses that are all atomic are not data races. Incorrect use of
relaxed atomics can still be a logic error, and it can expose a separate unsafe
lifetime violation, but atomic operations themselves do not become undefined
merely because their interleaving is surprising.

The model guarantees no fairness. Deadlock, livelock, starvation, and priority
inversion are permitted outcomes unless a particular library operation states
a stronger progress guarantee. They are not memory undefined behavior.

## Transfer And Share Capabilities

### Meanings

For a concrete type `T`:

- **transfer-capable** means that exclusive ownership or access to a `T`,
  including responsibility for its eventual cleanup, may move to another
  thread without violating memory safety or a thread-affinity contract;
- **share-capable** means that multiple threads may concurrently hold and use
  read-only shared access to the same live `T` while its lifetime is protected.

These properties are independent. A type may be transfer-capable but not
share-capable. A non-movable type may still be transfer-capable in the abstract
when it remains at a stable address behind a transferable owner. A copyable
type is not automatically transfer- or share-capable.

Capability computation belongs to semantic analysis and concrete generic
reanalysis. HIR preserves the resolved facts. MIR and the backend consume them
at boundary operations; they do not infer them from emitted C++ traits or
names.

### Structural Rules

The recommended structural baseline is:

| Type category | Transfer-capable | Share-capable | Notes |
| --- | --- | --- | --- |
| fixed-width integers, `bool`, `char`, `float`, `double`, enums, `nullptr_t` | yes | yes | Subject to their ordinary value semantics. |
| fixed array `T[N]` | when `T` is | when `T` is | Extent does not change the rule. |
| `expected<T, E>` and other value aggregates | when every contained value is | when every contained value is | Active alternative/lifetime must already be valid. |
| ordinary class or struct | when every state-bearing base and instance field is, and lifecycle policy permits | when every state-bearing base and instance field is, and lifecycle policy permits | Static fields are validated as globals, not instance state. |
| interface-erased value or owner | only when the interface contract requires transfer and every implementation proves it | only when the interface contract requires sharing and every implementation proves it | Method signatures alone do not imply either fact. |
| `std::unique_ptr<T>` | when `T` and any stored allocator/deleter state are transfer-capable | when `T` and shared observer state are share-capable | Moving the handle transfers one owner; sharing never permits handle mutation. |
| future shared owner of `T` | when `T` and control/deleter state are both transfer- and share-capable | under the same condition | The last owner and `T` cleanup may occur on any participating thread. |
| `T&` or `mut T&` | no in the first model | no in the first model | Later scoped eligibility is defined separately below. |
| value containing stored borrowed state | no in the first model | no in the first model | Includes current iterator/view carriers. |
| `T*`, `const T*`, and `void*` | no | no | A nominal unsafe wrapper may assert a stronger contract. |
| lambda or callable object | when every owned capture and its callable lifecycle are | when every capture is share-capable and concurrent invocation uses only a read-only callable contract | A mutable/exclusive callable may still be transferred for one invocation. |
| atomic scalar wrapper | yes | yes | It is not necessarily copyable, movable, or lock-free. |
| `mutex<T>` | when `T` is transfer-capable | when `T` is transfer-capable | Shared mutation is mediated exclusively by its non-transferable guard; the payload need not itself be share-capable. |
| future single-thread cell of `T` | when `T` is transfer-capable | no | Interior mutation without synchronization prevents sharing. |

Recursive nominal types use a cycle-aware structural fixed point. A node that
owns another node through `unique_ptr<Node>` does not fail merely because its
capability query is recursive. Concrete generic instances are independently
checked after substitution, consistent with existing lifecycle traits.

A share-capable type may contain fields declared `mut`: shared access still
cannot mutate those fields through an ordinary `T&`. If a field enables
interior mutation, that field's own share capability decides the aggregate
result.

### Cleanup, Native Resources, And Explicit Policy

Thread affinity is not derivable from representation. A window, graphics
context, event-loop token, or native descriptor may be represented by an
integer or opaque pointer while requiring use and cleanup on one thread.

The recommended policy is:

- ordinary classes without a declared cleanup body derive capabilities from
  bases and fields;
- declaring a cleanup body conservatively suppresses automatic transfer and
  sharing, even when every field would otherwise qualify;
- compiler-owned owners and storage capabilities have explicit generic rules
  rather than being treated as arbitrary cleanup bodies;
- any nominal type may safely opt out of transfer, sharing, or both;
- there is no ordinary safe positive override, because a fact already proven
  structurally needs no assertion; and
- a nominal type may make an explicit unsafe positive assertion. That promise
  may override a raw-pointer field, a cleanup suppression, or another
  non-derivable native-resource fact. The author then proves all use, movement,
  concurrent access, and cleanup obligations for every safe public operation.

The implemented C-TYPE-01 spelling uses safe `[[no_transfer]]`/
`[[no_share]]` opt-outs, unsafe positive assertions, and explicit interface
requirements. The semantic distinction remains required:
a negative declaration is safe policy; a positive override is an unsafe proof
and must be visible in semantic metadata, diagnostics, documentation, and
tooling. Changing fields or lifecycle later must re-evaluate structural facts
and retain the explicit unsafe assertion as reviewable source, never as a
backend-only trait specialization.

A wrapper containing unsafe code is unsound if it permits automatic structural
capabilities that its native contract cannot uphold. Its author must use the
safe opt-out even when the representation is only an integer and would
otherwise derive both capabilities.

## Thread Boundaries, Borrows, And Captures

### First Executable Model: Owned Transfer Only

The first public spawn operation accepts one consumed callable and consumed
arguments. Every transferred value must be transfer-capable. Transfer happens
before task entry, invalidates the source bindings under ordinary move rules,
and makes the task the sole owner of those values.

Transfer capability is an additional boundary condition, not a synthesized
move operation. A value transferred directly into task storage must also meet
the ordinary move and construction rules for that value; a stable-address
non-movable pointee can instead travel behind an eligible owner.

The following are rejected at the boundary regardless of apparent native
lifetime:

- `T&` and `mut T&`;
- any current stored-reference iterator, view, or other borrowed-state carrier;
- a lambda capture containing either of those;
- every raw pointer type; and
- a capture or wrapper lacking the required transfer capability.

An owned capture follows the same rule as an explicit argument. C-CALL-01 now
lets an exact fresh or explicitly moved transfer-safe `void()` or
context-required `Result()` lambda serve as one consumed managed-thread task
over D-CALL-01's accepted
[callable contract](callable-ownership-and-escape.md). Explicit owned move
capture consumes the source and derives the closure's lifecycle and transfer
facts from the captured value. No implicit reference capture is introduced.

An exclusively owned callable may mutate its own captured state during its one
task invocation without being share-capable. Sharing one callable for
concurrent invocation requires the callable and every capture to be
share-capable and its invocation contract to use read-only access.

### Scoped Borrowing

No borrow crosses an ordinary owned-thread entry. The synchronous scoped
extension permits it only when all of these facts are represented and verified:

1. one lexical concurrency scope owns every child handle and joins every child
   on every normal and failure exit;
2. no scoped child detaches, escapes the scope, or stores the borrow in a value
   that can outlive the scope;
3. a shared `T&` crosses only when `T` is share-capable;
4. an exclusive `mut T&` crosses only when `T` is transfer-capable, and the
   parent place/loan is suspended in the spawning thread until join;
5. aliases and disjoint projections use the same semantic place/loan authority
   as ordinary GTI rather than a thread-library side table;
6. child completion happens-before loan reactivation and every later parent
   access; and
7. MIR represents the scope, spawn, join, child loan, parent suspension, and
   all cleanup edges explicitly.

This proof depends on stored/escaping mutable dependencies and complete
temporary/drop authority. A native thread API called inside `unsafe` does not
gain this scoped-borrow permission automatically.

#### Scoped-invocation implementation route (2026-10-11)

The source/compiler path is implemented in the scoped-concurrency candidate;
broader validation, performance acceptance and PR integration remain required.
The first public operation is a synchronous
variadic `std::parallel_invoke(tasks...)`: all admitted tasks complete before
it returns or propagates a defined failure. Tasks are ordinary callable values,
including user-defined carriers of checked references. A carrier owning two
references, or a reference nested in another carrier, uses the same stored
dependency paths as an ordinary call. No public class spelling grants thread
access. Owned `std::thread` entry continues to reject borrowed state.

The scope owns task values and their cleanup; their reachable external places
remain borrowed. A shared dependency requires sharing of its referent; an
exclusive dependency requires transfer and prevents conflicting parent or
sibling access until all children complete. Field and region disjointness
comes from the existing place/loan model. Transfer/share opt-outs and audited
native-resource obligations remain effective. Allowing this confined boundary
must not mark the carrier globally transferable or permit an erased callback
to hide its dependencies.

Semantics selects each exact callable entry and retains each dependency's
origin, access and scope endpoint. Concrete HIR preserves the heterogeneous
task group and its entry identities. MIR carries an explicit combined
spawn/join scope contract, child accesses and transfer/drop responsibilities
on both normal and failure edges; it verifies that all external loans end
only after the group has joined. The backend may erase stack-resident contexts
only from that verified contract. A source wrapper handles recoverable creation
status; generated adapters preserve the established defined-failure channel.

The runtime group primitive and verified backend consumer are connected through
the source wrapper. Completed, failed and never-started task values retain
their separate cleanup states, including a consuming callable and cleanup that
fails while a worker failure is pending. Generated adapters reuse ordinary
managed-task and failure-cleanup machinery. Every started child is joined
before caller-side cleanup can invalidate its referenced storage.

Candidate evidence: Release run `run-9cb27359761043d49c86a303d4a1b7b7`
(snapshot `42b905af00348941423934e82490649f342fe0f3f70f126dcce458c83c46b552`)
passes the production semantic/HIR/MIR/backend checks, all four scoped runtime
fixtures at C++23 O3, and the existing managed-thread and mutex semantic/IR
controls. This includes owned-capture lambdas, erased jobs, borrowed packs,
normal/consuming cleanup, worker and cleanup failures, and creation failure
before any worker or after one worker starts. This focused result does not
certify the remaining optimization/sanitizer, LSP, corpus, installed-toolchain
or performance gates, nor does it claim the branch has been merged.

The immediate cost model is one native worker per submitted task, stack task
descriptors and handle slots, and no extra per-task heap box solely for scoped
transport. This is scoped parallel execution, not a low-overhead persistent
worker pool. Validate allocation counts and optimized runtime/code size against
equivalent spawn/join work; the scope is not a reason to advertise native thread
creation as cheap enough for fine-grained frame jobs.

## `mut`, Globals, And Interior Mutability

### Meaning Of `mut`

`mut` continues to mean that one binding, field, receiver, or borrowed place
may be changed through the current access path. It does not mean volatile,
atomic, synchronized, share-capable, or safe for access from another thread.

Moving a `mut` or immutable owned binding into a task uses the same transfer
rule. Once moved, the original thread cannot access it. A shared `T&` cannot
call a mutable receiver or write a `mut` field merely because another thread
exists.

Interior mutation is available only through a type whose semantics establish
it. An atomic exposes value-returning atomic operations rather than `mut T&`.
A mutex is held through an immutable shared binding; successful lock creates a
guard-tied exclusive access capability. A single-thread cell
(`std::ref_cell<T>`, [ADR 034](../../decisions/034-single-thread-ref-cell.md)) is
not share-capable.

### Process-Wide Static Storage

Current mutable globals remain valid in the single-threaded language. In the implemented
`concurrent` execution profile, the bounded process-wide policy is:

- every process-wide global or static binding is immutable and its value is
  share-capable;
- ordinary `mut` namespace globals and `static mut` class fields are
  ill-formed for that profile;
- synchronized mutation uses an immutable binding of an approved atomic or
  mutex wrapper;
- borrowed-state and raw-pointer globals do not become valid merely because
  their binding is immutable; and
- cleanup-owning process-wide values remain unavailable in the first
  concurrent profile until global shutdown and foreign-thread registration are
  represented completely.

This declaration-wide rule is intentionally conservative. It avoids requiring
whole-program proof that a particular mutable global is accessed only before
spawn. C-GLOBAL-01 now provides `GTI-S2060` as the migration diagnostic for
programs that remain valid in the default single-threaded profile. M-LIFE-01
separately provides profile-independent `GTI-S2061` rejection for recursively
cleanup-owning globals/statics, so that shape never reaches the concurrent
policy check.

Program-wide initialization completes before the initial entry function and
before any managed spawn. Therefore successful spawn publishes initialized
global and transferred state to the child. With no detach in the first model,
all managed threads finish before program-wide destruction begins.

### Thread-Local State

The general source `thread_local` slice implements C++'s keyword spelling for
namespace variables, non-generic static fields and ordinary function-local
variables, independently of application or library type names. The current
contract is specified in [Concurrency](../../language/concurrency.md#thread-local-storage):

- each attached thread owns a distinct instance;
- initialization occurs on first use in that thread, is sequenced before the
  access, and recursive initialization raises `GTI-R0013` with detail
  `recursive_thread_local_initialization` while the detected state is still
  safe to clean;
- initialized thread-local values are destroyed in reverse initialization
  order on that same thread at normal detach/exit;
- a thread-local value cannot retain a borrow that outlives its origin, and a
  checked reference cannot outlive its owning thread. A scoped worker may
  borrow the value when the existing loan and join proofs keep both the owner
  and referent alive through completion. Owned task/result transport cannot
  carry an escaping checked borrow; and
- a primary worker failure cleans initialized thread-local values before the
  task boundary stores its record, while Execution §4.10's failure-during-cleanup
  emergency path may terminate without completing remaining cleanup.

Thread-local values may be mutable without a mutex because each thread has
distinct storage. Access through an existing borrow still follows the normal
aliasing rules, including when another function or a reentrant callback accesses
the same thread's storage. This requires transitive storage-effect checking
against live loans; merely exempting a declaration from the concurrent-global
policy is insufficient. Raw pointers retain their existing unsafe obligations.

The scoped-borrow clause revises the earlier blanket prohibition on references
crossing threads: a joined borrow with a proven endpoint is safe and does not
require a separate transfer-effect restriction. This also matches Rust's
`thread_local!` access composed with `std::thread::scope`.

The implementation distinguishes executable TLS initialization from eager
program initialization in semantic plans, HIR, verified MIR and lowered
declarations. Eligible literal/zero primitive storage requires neither heap
registration nor a dynamic guard. Dynamic and owning storage pay cold first-use
and per-thread intrusive cleanup-registration costs. The acceptance gates include
initialization recursion, reverse cleanup and cleanup failure before worker
result publication, malformed-MIR rejection, alias/escape/scoped-worker tests,
editor behavior and native performance against equivalent C++ TLS. A TLS lookup
during shutdown may observe an initialized live slot, but cannot initialize a
new slot or resurrect one already retired.

Further goals are concrete-instance descriptor identities for generic local and
class-static TLS, lambda-local inventory, lexical initialization that can consume
automatic inputs, and a public native embedding enter/leave ABI. Each needs the
same exact initialization, loan, exit and representation proofs; none is silently
implemented by sharing a source declaration's slot between concrete instances.

## Atomics And Synchronization

### Initial Atomic Surface

The first standard atomic wrapper accepted only `bool` and fixed-width signed
and unsigned integer types. It provided construction, load, store, exchange,
and one strong compare-exchange operation. That initial slice did not provide:

- floating, enum, pointer, reference, owner, aggregate, or interface atomics;
- weak compare-exchange or spurious failure;
- fetch arithmetic, wait/notify, or atomic references;
- a lock-free guarantee; or
- stable object layout or C/C++ ABI compatibility.

All first-surface operations are sequentially consistent. Construction occurs
before publication under ordinary ownership rules. Atomic destruction is not
an access synchronization operation and must occur only after all users have
ended.

The strong compare-exchange succeeds only when the observed value equals the
expected value and never fails spuriously. Success is one atomic
read-modify-write; failure is one atomic load. The operation reports success
and the value actually observed without exposing the atomic's storage through
a reference. Every atomic read-modify-write observes the immediately preceding
value in that object's modification order and contributes its replacement as
the next modification.

Sequential consistency means that all such atomic operations participate in
one total order consistent with each thread's sequenced-before order. A load
observes the most recent preceding store or read-modify-write to that atomic in
the total order. Every atomic object also has one modification order for its
writes and read-modify-writes. A sequentially consistent store has release
semantics, a sequentially consistent load has acquire semantics, and a
sequentially consistent read-modify-write has both. An acquiring operation
that observes a releasing operation therefore creates a synchronizes-with
edge in addition to participating in the total order.

The wrapper is an ordinary public GTI type over a trusted capability. Compiler
semantics bind the capability by declaration identity and record the operation
and order. The compiler does not recognize the public wrapper name.

### Integer Fetch Operations

C-ATOM-02 completes the fixed-width integer read-modify-write surface with
`fetch_add`, `fetch_sub`, `fetch_and`, `fetch_or`, and `fetch_xor`. Each returns
the value immediately before its successful update and accepts every public
read-modify-write order. `bool` remains outside this integer-only family.

These operations are ordinary source-defined policy implemented as strong
compare/exchange loops. MIR therefore verifies their initial relaxed load,
retry, and exact success/failure order pair without adding a public-name or
backend-inferred atomic operation. Add/subtract retain GTI's checked integer
failure: an overflowing attempted result raises defined failure before its CAS
can publish the update. This intentionally differs from C++ integral fetch
arithmetic, which wraps.

### Explicit Atomic Orders

C-ORDER-01 added this complete vocabulary after the sequentially consistent
implementation:

| Operation | Permitted orderings |
| --- | --- |
| load | relaxed, acquire, seq_cst |
| store | relaxed, release, seq_cst |
| exchange/read-modify-write | relaxed, acquire, release, acq_rel, seq_cst |
| compare-exchange success | relaxed, acquire, release, acq_rel, seq_cst |
| compare-exchange failure | relaxed, acquire, seq_cst; never stronger than success |
| fence | acquire, release, acq_rel, seq_cst |

There is no consume ordering. The exact source enum and default-argument
spelling remain library decisions.

For compare-exchange, the legal failure orders by success order are exact:
relaxed permits relaxed; acquire permits relaxed or acquire; release permits
only relaxed; acq_rel permits relaxed or acquire; and seq_cst permits relaxed,
acquire, or seq_cst. This makes “not stronger” a semantic table rather than a
backend-dependent ranking between incomparable acquire and release effects.

A **release sequence** is a release operation followed contiguously in that
atomic object's modification order by zero or more atomic read-modify-write
operations. A release operation synchronizes-with an acquire operation that
reads the value written by the release or by a member of its release sequence.
That edge publishes all evaluations sequenced before release to evaluations
after the acquire. Relaxed operations are atomic and participate in
modification order but create no inter-thread happens-before edge by
themselves. A sequentially consistent operation additionally participates in
the one global sequentially consistent order.

Operation/order mismatches are semantic errors. They are never delegated to a
native template overload or runtime branch.

### Mutexes And Guards

The implemented mutex owns `T` and exposes no direct `T&` or `mut T&`. A
successful lock returns one noncopyable, non-transferable owner-tied guard.
The guard provides exclusive access, unlocks exactly once on every exit, and
prevents the protected access from escaping. Unlock synchronizes-with a later
successful lock of the same mutex.

The guard is a client of the implemented owner-dependent carrier contract,
not a nominal borrowing exception: moving transfers its owner dependency,
the source becomes inert, and guard-derived child loans end before unlock. Execution cleanup
unlocks before propagating a primary failure. The surface deliberately has no
poisoning; lock acquisition failure is a defined host-operation outcome, while
an application needing transactional invariants records them in `T`.

Safe scalar atomic `wait`/`notify_one`/`notify_all` now use existing shared
storage loans, exact MIR waiting/notification effects and host parking. This
supports completion counters and scalar state handoffs without busy polling;
it does not suspend a protected-value loan or implement a job scheduler.

A safe condition-variable API over owner-tied guards still needs verified
release/wait/reacquire and loan suspension. The separate unsafe manual
`cnd_*`/`mtx_*` family is implemented in `<std/cthread>`; its caller-managed
obligations do not establish that safe guard protocol. Volatile/MMIO operations and
signals are separate language problems: volatile is not synchronization, and
neither is added by this proposal.

## Thread Lifecycle, Join, Detach, And Failure

### Creation And Task Entry

Thread creation is a recoverable host operation and returns an `expected`
result rather than terminating for resource exhaustion. The task and arguments
are fully moved into runtime-owned storage before native creation can publish
them. The spawn call consumes those values regardless of its result. If native
creation fails before publication, runtime-owned task storage and all consumed
values are destroyed exactly once on the spawning thread; no partially created
source value is exposed.

The task entry thunk is compiler/runtime-owned. It reconstructs no GTI types
from untyped native bytes, invokes exactly one resolved consumed callable, and
destroys task-owned values on the worker thread after invocation. Spawn
synchronizes the parent evaluations before publication with task entry.

### Join-Structured Handle

The first handle is move-only and owns one join obligation. Moving the handle
transfers that obligation. A successful explicit join may occur once and makes
task completion happen-before every evaluation after join returns.

Explicit join consumes the handle into the operation. A join error is
recoverable only when the runtime can prove that the worker remains joinable;
the error result must then return ownership of the same join obligation. If
a destructor/automatic-join API has no result channel, a coherent retained
state is transferred to the hosted terminal quarantine before raising
Execution §4.10's `infallible_host_operation_failed`. The quarantine is not a
detached execution facility and cannot return to GTI. Truly indeterminate
native state cannot be returned or contained as an ordinary GTI failure
because invocation cleanup cannot prove that no worker still accesses owned
state; it is a runtime integrity fault that terminates the process. No safe
result or embedding record silently abandons a live obligation.

ADR 008 selects automatic join when an outstanding handle is destroyed. This
preserves structured lifetime and ensures no managed child survives program or
scope cleanup. It can block and can participate in deadlock; that cost is part
of the contract. The rejected alternative made dropping an unjoined handle a
defined runtime failure, avoiding hidden blocking at the cost of weaker RAII
and path-sensitive must-join diagnostics. An environmental failure
during an automatic join cannot be returned and raises
`GTI-R0012` on the joining thread. If that occurs while another failure is
already cleaning up, it takes Execution §4.10's `GTI-R0014` emergency path.

The ordinary `std::thread` task shape is `void()` after owned argument binding.
`std::thread_result<Result>` instead requires an exact owned `Result()` task:
explicit join returns the value through `expected<Result, thread_errc>`, while
automatic join destroys and abandons an unobserved value exactly once under
the class's documented policy.

### Detach

Detach is absent from the first model. A later explicit detach operation may
consume an owned handle only when the task contains exclusively owned
transfer-capable state and no scoped borrow, guard, thread-local reference, or
program-shutdown dependency. A detached task performs its own cleanup on its
thread. Process termination is not required to wait for or clean up detached
tasks.

Detach is not inherently an unsafe raw-memory operation once those ownership
conditions are proven, but its process-lifetime and failure-reporting contract
must be accepted before it becomes safe public API.

### Failure And Termination

Ordinary recoverable task errors are returned explicitly as values. Native
thread creation and join errors also use `expected` whenever the runtime can
return a valid join obligation. A task must not silently lose a checked runtime
failure.

The execution specification and ADR 008 select contained worker failure.
Compiler-managed failure edges clean task-owned and initialized thread-owned
GTI state before the task-entry boundary stores the original fixed-size record.
The worker then completes in a failed state; it does not continue user code and
the failure is not reported as normal task completion. Explicit join re-raises
the captured GTI record on the joining thread, distinct from returning a
recoverable native join error. Task capture does not invoke the observer; the
eventual hosted or embedding boundary observes the record once. Automatic join
re-raises the original record in the same way. Detach remains absent from the
first model; a later detach proposal must define an unobserved-failure policy.

The explicit GTI failure channel and any native exception stop at
`extern "C"`, generated callback, embedding, and native task-entry firewalls;
neither may use native ABI unwinding across them. Callback policy, exit status,
diagnostic serialization, and observers follow Execution §4.10 rather than host C++.

## Native Threads, Callbacks, And FFI

The C ABI now includes generated GTI callback adapters and native-indirect
invocation, but not arbitrary foreign-thread entry or an adopted general
thread-safety annotation system. Scalar parameters alone do not prove a native
implementation is thread-safe. Future declaration contracts should distinguish
thread-safe, thread-confined and unclassified operations and recognized
synchronization effects. Their spelling, admission and migration rules belong
to the native-callable/FFI work; this proposal does not claim the current
compiler rejects every unclassified scalar C call. Safe external bindings must
already uphold their declared contract, and pointer/retention/serialization
obligations remain with the unsafe binding or wrapper.

Generated callback adapters already have failure firewalls and bounded runtime
entry. Registered `<std/cthread>` workers and once callbacks have their exact
implemented entry contract in [Concurrency](../../language/concurrency.md).
Explicit `[[thread_confined_callback]]` adapters extend that boundary to existing
attached GTI threads, with first-conversion binding and wrong-thread termination.
This revises the earlier single-thread-only general adapter restriction; it
does not implement a general native-call classification or foreign attachment.
General foreign-thread registration/attachment remains future work and must
satisfy all of these rules:

1. a native thread enters through a generated ABI thunk tied to one exact
   semantically resolved GTI callable;
2. the thunk attaches runtime thread state before GTI execution and detaches it
   after all GTI values and thread-local values for that entry are cleaned up;
3. entry is rejected before user code if the runtime is uninitialized,
   shutting down, or lacks the target `threads` capability;
4. callback arguments use an adopted C ABI representation; no GTI class,
   owner, reference, atomic, or mutex layout becomes C-compatible implicitly;
5. native retention of a callback, context address, or GTI-derived raw pointer
   is an unsafe lifetime and synchronization obligation;
6. a safe registration wrapper owns the registration, prevents callback use
   after unregistration, and establishes completion-before-destruction for
   every in-flight callback; and
7. a native callback cannot create a shared or transferable GTI reference by
   merely receiving an address.

Calling a native thread API with raw pointers remains unsafe. The wrapper must
prove pointee lifetime, transfer/share capability, aliasing, publication,
completion, and exactly-once cleanup. A raw pointer remains neither
transfer-capable nor share-capable; an audited nominal wrapper uses the unsafe
positive capability assertion when the foreign contract genuinely supports
cross-thread use.

Unknown native and runtime calls remain conservative optimization barriers.
That conservatism does not assert a synchronizes-with edge. A future native
declaration contract may state a recognized synchronization effect, but final
spelling and ABI expansion belong to the native-callable and FFI rows.

The runtime must classify every host service callable from a worker: allocator,
failure reporting, stdout/stderr, files, sockets, and future environment/time
services. Thread safety, output interleaving, handle affinity, and blocking
behavior are library/runtime contracts, not accidental properties of libc.

C and C++ atomic object layouts are not GTI ABI. Sharing one atomic object with
native code requires a separately adopted ABI capability or an opaque runtime
operation. Signals, asynchronous signal handlers, and callback entry without
runtime attachment remain outside the concurrency model.

## Compiler And Runtime Representation Plan

### Semantic Analysis

Semantic analysis remains the authority for:

- transfer/share facts on every resolved type and concrete generic instance;
- structural derivation, recursive types, safe opt-outs, and unsafe positive
  assertions;
- interface capability requirements and implementation validation;
- thread-boundary validation of tasks, arguments, captures, owners, borrows,
  globals, and raw pointers;
- atomic domain and operation/order legality;
- process-wide versus thread-local storage policy; and
- exact task, atomic, synchronization, native-entry, and runtime capability
  identities.

Diagnostics should put the primary span on the boundary operation and provide
related information for the first field, base, capture, stored borrow, raw
pointer, cleanup declaration, global, or unsafe assertion that prevents the
capability. They must distinguish transfer failure from sharing failure and
must never cite a generated C++ type as the reason.

### HIR

HIR preserves concrete capability results, nominal policy declarations,
task/callback identities, captured and transferred values, atomic operation
and order, storage class, and runtime target capability. It discovers concrete
task and wrapper instances through the existing instance worklists. It does
not recompute traits or infer thread safety from a public standard-library
name.

### MIR And Verification

MIR needs explicit operation categories for:

- atomic load, store, exchange/read-modify-write, compare-exchange and fence,
  each with an order;
- task storage construction, spawn, task entry, completion, and join;
- implemented mutex lock/unlock, with explicit safe guard wait/reacquire still
  requiring a new protocol; and
- foreign attach, callback entry/exit, and runtime detach where those become
  executable.

Memory effects distinguish ordinary unknown memory from atomic memory and
record whether an operation may synchronize, establishes a known
synchronizes-with category, blocks, invokes user code, may fail, or owns
cleanup. `maySynchronize` remains an optimizer barrier, not proof of a
happens-before edge.

The verifier checks identity, capability evidence, operation/order legality,
task ownership and exactly-one entry, join state, cleanup edges, and the
structural pairing required by known synchronization operations. It does not
try to discover source-level transfer/share validity after semantics or prove
arbitrary native synchronization.

### Optimizer And Backend

Atomic, spawn/join, lock/unlock, attach/detach, unknown native, runtime, and
callback operations are non-speculatable, non-removable, and non-reorderable
until an operation-specific proof says otherwise. Ordinary accesses may be
optimized only while preserving GTI sequenced-before observables and all
happens-before edges. A pass cannot invent atomicity, merge distinct atomic
operations, remove a join, or move lifetime operations across publication.

The C++ backend must lower validated MIR operations with at least the GTI
strength. It may use C++ atomics and threads as representation, but it may not
select memory orders, task identities, lifetime, or failure behavior. Public
concurrency should not ship while complete affected bodies still depend on
host expression ordering rather than MIR-backed emission.

### Runtime And Standard Library

The runtime owns platform thread creation/join, attachment, task-entry thunks,
thread-local bookkeeping, thread-safe failure reporting, and target capability
validation behind a narrow C ABI. It does not expose pthread, Windows, C++
thread, or native atomic types to GTI source.

Public policy remains ordinary GTI source: atomic, thread, join result, and
mutex/guard classes constrain compiler-private capabilities through
trusted declaration identity. The compiler recognizes irreducible operations,
not public wrapper names. I-CAP-01 has closed the `gti_internal` visibility
gap: only trusted prelude and physical standard-library units can access the
namespace, while application declarations, aliases, references, and tooling
presentation are rejected or filtered.

## Staged Delivery And Verification Matrix

The stages below assign semantic and diagnostic authority first, preserve the
facts in HIR, represent and verify effects in MIR, constrain optimization and
backend lowering, then expose runtime and standard-library policy. The evidence
column is part of every stage rather than a final test-only pass.

| Stage / owner | Required implementation | Focused evidence |
| --- | --- | --- |
| D-MEM-02 | **Done:** ADR 008 adopts this boundary, Execution §4.10's contained worker failure, automatic join, neutral semantic capability terms, and the ledger-selected horizon | ADR, canonical execution/ownership docs, restriction ledger, and roadmap agree. |
| I-CAP-01 | **Done:** compiler-private declarations and types bind by trusted source/declaration identity, with `GTI-S2058` and shared tooling filtering | Forged aliases/declarations and direct application access fail; std wrappers still work. |
| C-TYPE-01 | **Done:** structural transfer/share facts, public concepts, and nominal negative/interface/unsafe-positive policy are semantic and HIR facts | Primitive, aggregate, recursive, generic, interface, owner, raw-pointer, cleanup, native-handle, and capture positive/negative semantic tests; deterministic `GTI-S2059` related spans and tooling coverage. |
| C-GLOBAL-01 | **Done:** explicit pre-semantics profile selection plus concurrent-profile global/static enforcement | `GTI-S2060` rejects mutable and non-share-capable storage; immutable share-capable aliases/generics/statics/internal linkage pass; semantic/HIR/MIR and direct/project CLI evidence agree. |
| M-LIFE-01 | **Done:** profile-independent recursive active-cleanup global/static rejection plus normal-exit drop authority | `GTI-S2061` covers aliases, arrays, bases, fields, and concrete generics before the concurrent policy; HIR/MIR lifecycle evidence is shared with later task cleanup. |
| C-MIR-01 | **Done:** synchronization operation metadata and exhaustive conservative effects | Deterministic HIR/MIR snapshots, verifier mutation tests, exhaustive effect-table assertions, and no speculation/removal/reordering. |
| C-RUNTIME-01 | **Done for managed threads:** target `threads` capability, private handle/task storage, fixed failure handoff, and classified host services | Unsupported targets fail before backend; installed runtime smoke, platform linkage, stdout serialization, exact record handoff, class-result publication under ThreadSanitizer where supported, and fault seams pass. |
| C-ATOM-01 | **Done:** source-defined SC scalar `std::atomic<T>`, compiler-private storage, and exact verified-MIR lowering | Closed-domain and private-identity diagnostics; exact SC HIR/MIR metadata; strong-CAS observed-value semantics; O0/O3 and C++20/C++23 modification-order/store-buffer stress; optimizer mutation tests; installed-toolchain workflows; and `atomic_tsan` where supported. |
| D-CALL-01 / C-CALL-01 | **Done:** one owned consumed `void()` task over the accepted callable identity/capability model | Exactly-one invocation/drop, move-only owned captures, and rejection of borrow/raw/non-transfer captures through semantics, HIR, and MIR. |
| C-THREAD-01 | **Done:** source-defined move-only automatic-join `std::thread`, typed `std::thread_result<Result>`, and recoverable creation/join | Spawn/join happens-before tests, move-only task and result transfer, explicit result take or automatic abandon, join on every cleanup edge, creation failure injection, exact worker re-raise, stress, O0/O3, and sanitizers. |
| M-OWN-03 / C-SYNC-01 | **Done:** scoped `std::mutex<T>`/`std::mutex_guard<T>` over the bounded owner-dependent carrier | Exactly-once unlock on normal/failure edges, no protected-reference escape, move-only guard transfer, two-thread contention, defined lock failure, no-poisoning policy, and TSAN. |
| C-ORDER-01 | **Done:** static `std` tag types expose only the accepted explicit orders | Complete operation/order compile-fail matrix, exact HIR/MIR pairs, deterministic release/acquire publication, relaxed no-edge metadata, O0/O3 and C++20/C++23 native coverage, optimizer barriers, installed workflows, and TSAN where supported. |
| C-ATOM-02 | **Done:** fixed-width integer fetch add/subtract/bitwise operations are source-defined verified strong-CAS loops | Every operation/order overload, prior-value semantics, exact CAS order pairs, checked overflow before publication, bool rejection, optimizer preservation, LSP discovery, O0/O3 C++20/C++23 execution, contention stress, installed surface, and TSAN where supported. |
| scoped invocation | **Implemented:** existing loan graph through synchronous structured spawn/join; source `parallel_invoke` and the 0.405.0 acceptance record supersede the candidate checkpoint | The 0.405.0 acceptance record covers shared/exclusive carriers/packs, conflict/identity mutations, parent reactivation, join-all failure, cleanup and its recorded installed/performance matrix. Later extensions retain their own acceptance. |
| general foreign-thread callbacks | Reuse delivered exact ABI thunks/firewalls and bounded registered worker/once entry; add general registration ownership, attach/detach and in-flight completion | Foreign-thread entry stress, post-unregister rejection, TLS cleanup, failure-boundary tests, and no unwind across C. |
| C-WAIT-01 | **Implemented:** safe scalar atomic wait/notify with load-legal order tags and versioned native parking | `atomic_wait_runtime_test.py`, `runtime_atomic_wait_tests.cpp`, MIR effect/verifier and installed/native cost gates; timed waits and guard-aware condition variables remain separate. |
| per-thread storage | **Implemented in 0.473.0:** admitted non-generic namespace/class and block `static thread_local` declarations, thread entry/exit and cleanup | `tests/ui/concurrency/thread_local/semantics/`, `mir_thread_local_tests.cpp`, runtime/LSP/native tests; C thread-specific-storage keys and arbitrary foreign-thread entry remain absent. |
| diagnostics and LSP across public stages | Publish shared frontend capability, boundary, order, and target diagnostics without spelling inference | Deterministic primary/related spans, generic-instance cases, incomplete-source recovery, and protocol snapshots. |
| C-CONFORM-01 | **Done for `std::thread`, ordered scalar atomics including integer fetch operations, and scoped mutex guards; repeat for each later family** | Deterministic semantic/IR tests, O0/O3 runtime equivalence, installed-toolchain coverage, sanitizers where supported, and no timing-only oracle. |

LSP publication uses the shared frontend diagnostics and capability facts. It
must not infer transfer/share from spelling. Hover displays the adopted public
concept results and unsafe assertions;
completion must not offer unsupported atomics or threads for a target lacking
the runtime capability.

## Deliberate Omissions

This proposal does not add or promise:

- dedicated language keywords for thread creation, atomics or memory orders;
  those public APIs are source-defined, while `thread_local` is the general
  storage-duration facility specified above;
- safe owner-tied condition variables, recursive/read-write guard mutexes,
  stop tokens, typed thread-entry argument packs or detach in
  the shipped safe profile; unsafe manual mutex/unlock and condition-variable
  APIs are already delivered separately;
- cross-thread references at an unscoped owned-thread entry;
- pointer atomics without an adopted pointer-domain/access and target-order
  contract; the general raw-pointer/allocation foundation is now implemented,
  but atomic transport must not invent pointee lifetime or checked ownership;
- volatile/MMIO, signals, coroutines, async tasks, work stealing, parallel
  algorithms, lock-free guarantees, atomic aggregates, hazard pointers, epoch
  reclamation, or a C-compatible atomic layout;
- general unwind, exceptions, or recovery from unsafe undefined behavior; or
- a stable GTI ABI or reliance on a particular C++ concurrency implementation.

## D-MEM-02 Adoption Resolution

[ADR 008](../../decisions/008-safe-concurrency-memory-model.md) resolves every
choice this proposal reserved:

1. transfer/share facts and concurrent-global policy precede public execution;
   public SC atomics, joined threads/tasks, and mutex-guard access are
   systems-readiness executable work;
2. concurrent policy selection is explicit before semantics and the default
   executable profile remains single-threaded; managed threads additionally
   require the target `threads` capability, while other public concurrent
   operations retain their later gates;
3. destruction of an outstanding first-model handle automatically joins;
4. worker failure is contained, cleaned, preserved byte-for-byte, and re-raised
   by explicit or automatic join;
5. transfer-capable/share-capable are canonical semantic terms, while
   C-TYPE-01 owns final declaration spelling and need not add keywords; and
6. detach, pointer atomics and general
   foreign-thread callbacks retain their explicit later prerequisites. Mutex
   guards have since completed their bounded profile; broader safe
   synchronization remains separate.

This plan remains design evidence and an implementation matrix. The ADR and
canonical language documents own the accepted rule.
