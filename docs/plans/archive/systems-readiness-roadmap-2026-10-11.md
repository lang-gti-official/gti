# GTI Systems-Readiness Roadmap — Historical Checkpoint (2026-10-11)

> Archived during documentation reconciliation. This preserves the original
> milestone structure, rationale and measurements; its present-tense status,
> exclusions and scheduling instructions are not current GTI policy. Use the
> [current roadmap](https://github.com/lang-gti-official/gti/blob/a7a05988f55092ad632b40cadb3898778c8a9eff/docs/plans/roadmap-to-1.0.md), [active implementation sequence](implementation-sequence.md)
> and canonical language/architecture documents for current work. Archiving
> this checkpoint does not declare every proposed capability complete.

> **Plan status:** Non-canonical release and implementation roadmap. Current
> language and architecture are documented elsewhere in `docs/`.

Status: planning roadmap

The language direction is a fully usable, independent systems language with
excellent safety, strong C++ syntax familiarity and sound architecture. GTI's
public libraries should use ordinary source over general facilities; necessary
compiler/runtime mechanisms remain part of that architecture. C++ generation
does not make GTI a wrapper or set the limits of its future source language.

This roadmap records goals, prerequisites and evidence. Historical assumptions
and earlier bounded slices are revisable as the language grows. An unmet
prerequisite defines further work and its order, not a permanent exclusion from
the systems-language goal. Current support and intentional safety requirements
must still be described accurately.

This document maps the durable capability and readiness gates between the
implemented GTI language and a future 1.0.0 release. Under
[ADR 012](../../decisions/012-outcome-first-systems-readiness.md), 1.0 is a soft,
revisable goal rather than a feature cutoff: its scope and order may change as
real systems programs expose missing capabilities. It is not the live
prompt-sized work queue and is not a promise that GTI will reproduce every C++
feature or every C++ standard-library header.

GTI should remain immediately readable to a C++ programmer while making
ownership, lifetime, conversion, failure, and evaluation rules simpler to
state. A familiar spelling is worth adopting when GTI can give it complete,
backend-independent semantics. Familiarity alone is not a reason to inherit
undefined behavior, implicit conversions, preprocessor state, overload
ranking, or lifetime traps.

The authoritative implemented surface remains
[`docs/language/grammar.ebnf`](../../language/grammar.ebnf). Existing detailed
plans remain
authoritative for their domains:

- [`docs/language/ownership-and-lifetimes.md`](../../language/ownership-and-lifetimes.md)
  for ownership, references, storage, and
  destruction;
- [`iterators-and-ranges.md`](iterators-and-ranges.md) and
  [`docs/language/ranges.md`](../../language/ranges.md) for iteration and
  owner-tied range lifetimes;
- [`optimization.md`](optimization.md)
  for the MIR optimizer and backend migration;
- [`build-system.md`](build-system.md) for direct and project
  build workflows;
- [`docs/language/native-c-interop.md`](../../language/native-c-interop.md) for the implemented bounded C
  call ABI and current linking boundary;
- [`docs/language/raw-pointers.md`](../../language/raw-pointers.md) for one-level raw pointers, lexical
  unsafe, and audited wrapper obligations;
- [`performance-tooling.md`](performance-tooling.md) for
  measurement and optimization diagnostics.

The archived
[`compiler-roadmap-status.md`](compiler-roadmap-status.md) preserves an
older implementation checkpoint against this dependency plan. It is not a live
ledger; current evidence belongs in architecture documents, tests, and the
operational sequence rather than being inferred from the number of accepted
syntax features.

The prompt-sized, prerequisite-ordered work queue is
[`implementation-sequence.md`](implementation-sequence.md). It is the sole
operational sequencing authority; this roadmap continues to own durable
capability and release gates.

## What 1.0.0 Means

GTI should use the 1.0.0 label only when it is a full-featured language ready
for serious systems programming. This is a readiness claim, not a deadline, a
fixed feature list, or permission to stabilize an intentionally incomplete
subset. The goal is a credible language that can stand alongside C++ and Rust
for its supported systems domains, not checklist parity or market competition.
In particular:

1. representative systems programs can be written through public GTI APIs;
2. the documented language has an explicit compatibility contract;
3. safe application code can be written without depending on generated C++
   behavior or compiler-private capabilities;
4. the standard library covers ownership, dynamic storage, text, containers,
   traversal, foundational algorithms, formatting, I/O, time, and randomness;
5. direct compiler commands remain supported while normal projects can use a
   deterministic manifest, tests, dependencies, and a lockfile;
6. diagnostics, formatting, highlighting, navigation, and package-aware editor
   analysis are reliable enough for daily work;
7. every shipped platform tests the installed compiler, LSP, parser, runtime,
   and standard library as one versioned toolchain;
8. the C++ backend is an implementation of GTI semantics rather than an
   undocumented second semantic checker; and
9. representative systems workloads have published, reproducible runtime
   comparisons that show GTI is practically usable for its supported domains,
   not merely semantically complete.

1.0.0 does **not** require self-hosting, an LLVM backend, a central package
registry, binary GTI modules, separate compilation, a stable native ABI,
exceptions, macros, coroutines, or a complete clone of the C++ standard
library. The implemented one-level raw-pointer surface is a supported tool for
native wrappers, not a requirement that systems readiness expand into C++'s
complete pointer, cast, allocation, or manual-lifetime model.

### Systems-readiness workloads

Readiness is demonstrated by programs rather than a count of syntax features.
Before 1.0, public GTI must be able to support these representative workloads:

1. a safe wrapper for a real C library using layout-stable records, opaque
   handles, and callbacks;
2. an arena or pool allocator implemented by an application or library;
3. a multithreaded work queue using owned tasks, ordered scalar atomics with
   integer fetch operations, mutex/guard access, join, and contained failure;
4. a renderer or game-style update loop using mutable containers, iteration,
   domain arithmetic, files, time, and allocation;
5. a compiler-style AST or protocol modeled with payload enums and exhaustive
   matching;
6. a nontrivial fallible pipeline using ergonomic, cleanup-correct `expected`
   propagation; and
7. a trusted native gameplay module that a C or C++ engine host can load,
   invoke repeatedly through generated versioned C wrappers, receive a
   contained GTI failure from, destroy, unload, and reload without depending
   on ordinary GTI or generated C++ ABI.

Each workload may land as several bounded vertical slices. It is not a reason
to hard-code a public library name or to bypass the accepted ownership,
semantic, IR, and backend contracts. The dependency-ordered delivery and exact
engine handoff gate for item 7 live in the
[engine embedding campaign](implementation-sequence.md#engine-embedding-delivery-campaign).
That bounded C wrapper does not contradict the explicit non-requirement for a
stable native ABI for ordinary GTI values.

### Outcome-first scheduling

- Every substantial row names the user capability it unlocks.
- Prefer a complete narrow path from source to executable behavior over a
  general analysis framework with no immediate client.
- Infrastructure-only work is scheduled when it fixes correctness or is the
  nearest prerequisite of a named workload.
- A safe bounded implementation may establish an extension seam; it need not
  solve every future form before users receive the first useful form.
- Existing safety restrictions remain durable when they improve the language.
  The pivot is away from restriction machinery as the product, not away from
  safety.

### Runtime-performance priority

Runtime performance is the current priority before unrelated language-surface
breadth. The 2026-08-26 exact-main audit showed that this is a targeted
delivery problem rather than evidence that the architecture requires a new
backend: a fixed-array loop was within 0.33% of semantic and idiomatic C++,
while the checked-vector workload measured 109.517 ms for GTI and 50.281 ms
for semantic-equivalent C++. Managed owned threads also reduced the reference
workload from 707.012 ms sequential to 200.902 ms with four joined workers.

An independent audit then identified arithmetic failure side exits as the
dominant candidate. A controlled reproduction held native optimization fixed:
the checked vector measured 117.285 ms versus a 9.519 ms semantic-invalid
overflow-branch ceiling, and a fixed-array overflow client measured 73.684 ms
versus 15.882 ms. These results select the problem; they do not authorize
removing defined failure or importing an unproved speculative transform.

The sole operational order was `O-PERF-00` through `O-PERF-05`, followed by
`O-GAME-01`, in
[`implementation-sequence.md`](implementation-sequence.md). That exclusive
compiler gate closed on 2026-08-27 after every row reached its implementation
or measured-defer exit condition. Unrelated compiler, language, MIR, backend,
runtime-representation, and standard-library work may resume under the normal
queue; this roadmap intentionally does not duplicate the row details.

On the published reference configuration, the fixed-array overflow client
targets at most 1.2x idiomatic C++, core checked kernels target at most 1.5x
idiomatic C++, and the game-style update targets at most 1.5x semantic C++ and
2x idiomatic C++. Controls may not regress conclusively above 5%. Idiomatic
C++ remains visible so semantic parity cannot conceal an avoidable safety cost.
These gates run on stable hardware with raw reports; shared CI remains
threshold-free.

## Implemented Baseline

The current language already has more than parser-level syntax. The following
capabilities are checked by the frontend and represented through semantic
metadata, typed HIR, and structural MIR:

| Area | Implemented foundation |
| --- | --- |
| Values | fixed-width integers, `int`/`uint`, exact binary32 `float` and binary64 `double`, `bool`, `char`, checked operators and conversions, explicit wrapping/saturating/checked-result add/subtract/multiply, bounded scalar and structural-aggregate constexpr bindings/functions/constructors, target-owned `sizeof(type)`/`alignof(type)` constants including passive native records, defined modulo/shift edges, immutable-by-default bindings |
| Control flow | `if`, frontend-selected `if constexpr`, `while`, body-first `do`/`while`, classic `for`, structural range `for`, non-fallthrough `switch`, `break`, `continue`, definite returns, target/configuration conditionals, active `#error` guards |
| Types | classes, structs, scoped enums, aliases, fixed arrays, `expected<T, E>`, `nullptr_t`, local `auto`, one-level `T*`/`const T*` raw pointers, and declaration-identity-bound compiler-private capability types |
| Abstraction | exact overloads, named generics, standard constraints, value generics, restricted packs, typed lexical lambdas |
| Objects | explicit constructors, generated lifecycle, cleanup bodies, read-only/mutable receivers, access control, static members |
| Polymorphism | interfaces, one state-bearing public base, explicit virtual roots and overrides, abstractness, no slicing, virtual dispatch metadata |
| Ownership | non-null references, explicit moves, move-only aggregates, `std::unique_ptr`, explicit polymorphic unique-owner upcast, checked private storage, receiver-tied reference returns, exact global/static free-function and static-method borrow returns in the single-threaded profile, single-origin read-only owner dependencies through parameters and concrete generic carrier relays, shared read-only alias endpoints, bounded exclusive reborrows over stable places, MIR loans and drops |
| Library | prelude, `std::string_view`, read-only iterable `std::string`, `std::array`, the first move-only `std::vector` slice, counted standard streams and unbuffered file I/O, `std::unique_ptr`, trusted-only private partially initialized storage, and an unconnected POSIX `std::tcp::socket` owner |
| Native interop | bodyless `extern "C"` free-function declarations, exact C symbols, fixed-width scalar ABI, passive layout-stable `[[c_abi]]` records by value or one-level pointer, recursively pointer-gated unsafe calls, non-retained counted text inputs, a generated C17/C++20/C++23 bridge header, direct-mode linker arguments, target-selected project native inputs, and manifest-declared C/C++ source compilation |
| Tooling | source graphs with application/prelude/physical-standard-library roles, stable diagnostics including private-access `GTI-S2058`, formatter, Tree-sitter, compiler-filtered semantic tokens/hover/completion/definition, conservative synchronization effects, release packaging |

The main gap is no longer “add classes” or “add generics.” One deliberately
confined read-only owner relationship is now preserved through calls, concrete
generic carrier instances, moves, returns, and drops. It is sufficient for the
current read-only string/vector iterators and small factory-built cursors or
views. Multiple aliases can now share one read-only loan and end after their
aggregate path-aware final use. A mutable local loan can also create a bounded
mutable or read-only child over stable root, field, and checked-dereference
places; its parent is suspended and then reactivated after the child's final
use only when no other active child remains. Known-disjoint named-field
children may coexist, and disjoint projected access through the parent remains
available. The critical remaining gap is extending precise place and
dependency tracking to indexed elements, stored or escaping local child-
reborrow graphs, multiple owners, and dedicated range/element loans. Those
broader relationships are required by mutable container iterators, composable
dynamic views, and much of a robust standard library.

## Critical Path

```mermaid
flowchart TD
  A["Implemented ownership, generics, lifecycle, HIR, and MIR"] --> B["Milestone 1: lifetimes, places, and temporaries"]
  B --> C["Milestone 2: owner-tied iterators, views, and containers"]
  B --> D["Milestone 3: callable parameters and generic capabilities"]
  C --> E["Standard-library foundation"]
  D --> E

  A --> S["Layout, native records/callbacks, and public allocation"]
  B --> S
  D --> S
  B --> L["Payload sums, error propagation, and domain operators"]
  B --> Q["Bounded public concurrency profile"]
  D --> Q

  E --> F["Systems-readiness workloads pass"]
  S --> F
  L --> F
  Q --> F

  A --> G["Parallel track: MIR optimizer and C++ backend authority"]
  A --> H["Parallel track: project builds, packages, and lockfiles"]
  A --> I["Parallel track: specification, diagnostics, LSP, and testing"]
  G --> Q

  F --> J["1.0 release candidate"]
  G --> J
  H --> J
  I --> J
  J --> K["1.0.0 readiness declaration"]
```

The order matters. The initial `std::vector` uses a checked source-defined
read-only iterator instead of relying on a raw pointer. Extending
it to mutable traversal or views must still wait for the matching lifetime
facts, and algorithms should not force lambdas to escape before callable
lifetimes exist.

## Milestone 0: Establish Durable Design Boundaries

Before adding another broad feature family, document the remaining semantic
choices that affect every backend and optimization level.

### Completed evidence

- `float` and `double` are defined as IEEE-754 binary32 and binary64. Literal
  ingestion, NaN and signed-zero behavior, width promotion and conversion,
  one-step round-to-nearest-ties-to-even, no-contraction execution, and the
  supported rounding environment are stated in the language contract and
  checked across frontend folding and the native O3 path.
- The maintained
  [language restriction ledger](language-alignment.md) classifies every
  audited/current specification gap as safety/simplicity, proof, lowering,
  library, or choice work and gives it a readiness role, owner, and evidence
  gate. ADR 012 supersedes its former version-horizon split: bounded public
  concurrency, native records/callbacks, allocator capability, sums,
  propagation syntax, domain operators, and one associative container now
  contribute directly to systems readiness.
- [Execution §4.10](../../language/execution.md#410-defined-runtime-failure), with
  rationale in [ADR 007](../../decisions/007-defined-runtime-failure.md), defines
  stable runtime-failure categories and artifact-qualified sites,
  cleanup-preserving non-resumable propagation, the hosted report/status and
  observer, program/embedding/task/callback containment, allocation, and the
  boundary with recoverable `expected` APIs. The emitter/runtime migration
  remains systems-readiness implementation work.
- [Execution §4.9](../../language/execution.md#49-concurrency-boundary),
  [ownership semantics](../../language/ownership-and-lifetimes.md#concurrency-transfer-and-sharing),
  and [ADR 008](../../decisions/008-safe-concurrency-memory-model.md) adopt the
  concurrency boundary. Safe GTI is data-race-free; transfer/share are
  structural semantic facts; the implemented bounded profile is owned-only,
  ordered-scalar-atomic, automatic-join, and detach-free; worker failure is
  contained and re-raised at join. C-TYPE-01 and C-GLOBAL-01 implement
  transfer/share facts, explicit pre-semantics profile selection, and the
  concurrent global/static policy. The default remains single-threaded. A
  public concurrent profile now includes all accepted scalar orders, integer
  fetch operations, and scoped mutex guards. Detach, scoped cross-thread
  borrows, pointer atomics, condition variables, and advanced reclamation
  remain later breadth.
- [Execution Section 4.2](../../language/execution.md#42-evaluation-order), with
  rationale in
  [ADR 010](../../decisions/010-deterministic-evaluation-and-full-expressions.md),
  defines strict left-to-right evaluation, target-first assignment, direct
  destination materialization, LIFO full-expression obligations, reverse
  partial cleanup, and dependency/source-ordered program initialization. The
  temporary/MIR/backend migration remains systems-readiness implementation
  work.
- [Scope Section 1.6](../../language/scope-and-conformance.md#16-compatibility) and
  [ADR 011](../../decisions/011-language-compatibility-and-editions.md) publish the
  compatibility boundary. Documented 0.x minor releases may change draft
  meaning while patches do not intentionally break source; 1.0 freezes Edition
  1; omission permanently selects Edition 1 once selection exists; unknown
  selectors fail; deprecation does not alter meaning; and Edition 1
  `#include` remains non-textual and direct-visibility. The readiness scope may
  be revised before publication; publishing 1.0 activates this contract.
- [Programs Section 6.2](../../language/programs-and-targets.md#62-target-and-configuration-selection)
  fixes the exact target-property/triple vocabulary and the first GTI-owned
  scalar data layout. Supported arm64/x86_64 macOS, Linux, and Windows triples
  share deterministic 64-bit little-endian facts checked by installed native
  probes; unsupported configurations fail before lowering. This establishes
  layout facts without promising cross-toolchain selection or ordinary
  class/native-record ABI.
- Bounded type-only `sizeof(type)` and `alignof(type)` now expose those facts
  as exact `uint64_t` frontend constants for primitives, one-level raw
  pointers, transparent aliases, and recursive positive concrete fixed arrays.
  Unsupported, symbolic, zero-sized, overflowing, nominal, and backend-defined
  operands diagnose before lowering; HIR/MIR preserve the numeric result and
  the backend never asks native C++ to decide it.

### Required work

- Implement the adopted evaluation/full-expression contract through explicit
  temporary/drop obligations, ordered MIR, and closed production-backend
  families. Do not inherit whichever order the selected C++ mode happens to
  provide.
- Keep the delivered bounded public concurrency profile gated by its
  capability/global policy, lifetime, ordered-execution, failure, runtime,
  MIR-effect, and conformance prerequisites as later families are added.
- Extend the implemented exhaustive MIR effect tables with conservative
  per-function call and synchronization summaries when their first client
  lands.
- Keep the completed compatibility policy independent from capability
  scheduling: revise the soft readiness scope before release rather than
  automatically pushing an essential capability beyond 1.0.

The bounded raw-pointer slice has completed one part of this design work: its
lexical unsafe gates, non-owning/no-loan model, C ABI leaves, and programmer
proof obligations are stated independently of C++. It does not settle manual
allocation, casts, native layouts, callbacks, or a general provenance model.

### Exit gate

Every later milestone can point to a GTI rule for its evaluation, lifetime,
failure, and cleanup behavior without citing emitted C++.

## Milestone 1: Complete Lifetimes, Places, And Ownership Flow

This is the highest-priority language milestone because it unlocks safe
containers, views, iterators, and more expressive ordinary code without making
their users prove raw-pointer invariants.

### 1. Precise lexical loans

- The first layer is implemented: retained borrows have stable semantic loan
  identities, moves transfer those identities, and read-only aliases add
  carriers to one identity. A supported local loan in a straight-line
  statement region ends after the aggregate final proven carrier use. A use
  inside an `if` condition or branch projects to the conditional join. HIR
  carries either endpoint and MIR emits an explicit `EndBorrow` after the
  corresponding statement or merge. Linear `if` arms can also end the loan on
  each path before a branch-local invalidation, using branch entry for a path
  with no carrier use. This endpoint planning now recurses through nested `if`
  trees: it can end after a reachable nested merge or on the nested arms when a
  conflict occurs before that merge. A terminating arm relies on ordinary loan
  cleanup and does not impose state on the reachable merge. The next layer is
  also implemented for ordinary loops: a pre-existing loan remains
  live through every condition, body, increment, `continue`, and backedge, then
  ends once after condition-false and `break` paths converge. A carrier created
  inside a loop may still use precise per-iteration conditional endpoints;
  loans first created in a `for` initializer retain lexical loop-scope cleanup.
  The bounded switch/break layer is also implemented for one loan:
  it ends at a switch's unified exit or after a final same-path use before an
  invalidation immediately followed by the matching `break`. MIR normalizes
  every relevant outgoing edge, and verification requires incoming loan states
  to agree at the join. This does not imply general nested switch/loop analysis.
- The bounded exclusive layer is implemented without new syntax: a mutable
  local loan may produce a distinct mutable or read-only child over a stable
  symbol/receiver root with named-field and checked-dereference projections.
  Semantics validates prefix-overlap conflicts, permits known-disjoint sibling
  children and projected parent access, and selects each child's endpoint plan;
  HIR and MIR retain the parent relation, suspension, and full reactivation
  only after the final active child ends.
- M-OWN-01 fixes the complete planned place authority and M-OWN-02 implements
  its first client: one snapshot/body-scoped value key, exact
  equal/prefix/disjoint constant-index outcomes, conservative dynamic-index
  may-alias, semantic source validity, concrete HIR transport, and MIR CFG
  verification for directly owned fixed arrays. Dynamic/raw/opaque provenance
  remains conservative.
- Extend those graphs to indexed elements, raw or opaque provenance, stored or
  escaping mutable dependencies, and dedicated range/element loans only when
  their place and invalidation rules are represented directly.
- Design explicit return-place transforms before narrowing a receiver- or
  argument-tied result to a field selected only inside the callee body. Until
  then, preserve the caller-visible origin place and protect the whole origin
  when the call is made on a whole receiver or parameter.
- Preserve readable diagnostics that identify both the borrow and the later
  invalidating operation.
- Keep source syntax as `T&` and `mut T&`; do not require explicit lifetime
  parameters for the first complete model.

### 2. Owner-tied borrowed values

- The first slice is implemented: a direct stored-reference carrier retains one
  read-only owner dependency. Instance methods derive it from `this`; free
  functions and static methods may derive it from one eligible read-only
  parameter. Concrete generic carrier relays, calls, explicit moves, returns,
  and drops preserve the same dependency.
- Retain the conservative stored-value boundary: no mutable owner-dependency
  field or return derived from any local child reborrow (mutable or read-only,
  direct or through a stored carrier), more than one or nested origin,
  global/captured/storage escape, dependency-changing assignment, or
  independent dependency changes between aliases. Bounded local exclusive
  reborrows do not widen this carrier contract.
- Extend the model only when semantic types, HIR, MIR, and diagnostics can
  represent the additional owner graph directly.
- Continue to treat every owner dependency as a language fact, not a library
  trait or hidden C++ pointer.

### 3. General place expressions

- Make assignment target any semantically writable place, including a
  receiver-tied call result, instead of growing one AST special case per target
  shape.
- Extend explicit movement from named bindings to fields and indexes when
  definite-initialization analysis can prove the complete place is restored or
  destroyed safely.
- Track partial movement and reinitialization of aggregate places without
  permitting reads of an incompletely initialized value.
- Keep `std::move(place)` spelling, but retain GTI's rule that the source is
  consumed rather than merely cast to an rvalue reference.

### 4. Complete temporary and cleanup semantics

- M-LIFE-01 now makes typed temporary/lexical obligations,
  full-expression lifetime, normal-edge cleanup, exact destructor identity,
  and active-drop state explicit and verified in HIR/MIR.
- Complete ordered materialization and verify failure cleanup across failed
  checks and partially initialized nested construction; normal `return`,
  `break`, `continue`, short-circuit, conditional, and reverse lexical paths
  have lifecycle coverage.
- Remove remaining cases where correct destruction depends on native C++
  temporary rules.

### Parallel ownership extension: shared and weak ownership

The temporary/drop prerequisite for shared ownership is authoritative; defined
allocation-failure cleanup remains before its implementation. Shared ownership
is not a prerequisite for owner-tied iterators, `std::vector`, or the Milestone
1 exit gate.

- Add source-defined `std::shared_ptr<T>` and `std::weak_ptr<T>` over trusted,
  irreducible owner capabilities.
- Make shared-owner copy, move, observation, locking, and drop behavior explicit
  in semantic traits and MIR.
- Ship weak observation with shared ownership so cyclic graphs are not
  presented as safely solved by reference counting alone.
- Keep allocation failure policy explicit and add recoverable `try_make_*`
  factories returning `expected` where appropriate.

### Exit gate

An owner-tied iterator or view can be stored in a local, passed through an
ordinary call that preserves its dependency, moved safely, and rejected when
it would outlive or invalidate its owner. MIR verifies balanced loans and drops
on every exit.

## Milestone 2: Finish Containers, Iterators, And Ranges

This milestone validates the lifetime model through real library types. Public
containers remain ordinary GTI classes over `gti_internal` capabilities; the
compiler must not recognize `std::vector` or another public wrapper by name to
supply container behavior. The exact canonical
`std::vector<std::string>` identity used by the implemented hosted `main`
signature is a bounded program-boundary type check, not container magic.

### Implemented language and IR substrate

- Fixed-array range iteration uses a compiler-owned indexed strategy with no
  pointer decay.
- Use the implemented single-origin read-only carrier and free/static factory
  propagation for source-defined read-only iterators, cursors, and focused
  view APIs; design mutable, nested, or multi-owner variants separately.
- Stable lvalues and owned temporaries are evaluated exactly once and retain
  exact range ownership through cleanup.
- Read-only and mutable per-element loans end before increment and every exit,
  including `continue` and defined failure.
- Mutable traversal uses `begin_mut()` and one exclusive whole-owner loan;
  structural mutation, movement, overlapping reads, and overlapping mutable
  iteration are conservatively rejected.
- Nested non-overlapping read-only/mutable iteration is supported. Public
  effect metadata for proven non-invalidating owner operations remains future
  refinement.

### First container wave

The first source-defined `std::vector<T>` slice is implemented over checked
private storage. It is move-only, constrains elements to `std::movable`, and
provides default/size construction, observation, reserve, clear, push/pop,
checked indexed access, indexed insertion/erasure, variadic exact in-place
`emplace_back`, read-only iteration, and mutable iteration with conservative
whole-owner invalidation exclusion. Storage rejects element
types containing borrowed state. Its by-value pack avoids an intermediate `T`
but is not C++ perfect forwarding: copyable arguments may be copied at the
method boundary and a move-only pack is consumed by its first expansion.

The remaining first-wave work is:

- Complete `std::array<T, N>` with `front`, `back`, fill operations, and
  read-only/mutable iteration.
- Extend `std::vector<T>` with precise public invalidation effects, richer
  construction, iterator-position mutation, and the remaining reviewed
  foundational surface. Indexed insert/erase and mutable range iteration are
  implemented.
- The bounded owner-tied `std::span<T>` borrowed view is implemented for
  vector and string owners without exposing `.data()` or pointer-and-length
  pairs. Mutable and multi-owner views remain.
- Add read-only iteration to `std::string_view` and mutable iteration to
  `std::string`. Read-only `std::string` iteration is implemented through the
  structural protocol and an owner-tied source-defined iterator.
- Dynamic `std::string_view` construction is implemented through
  `std::string::view()` and retains the owning string's lifetime through local
  copies and exact relays. Nested, reseatable, and multi-owner forms remain.

### Deliberate improvements over C++

- No iterator may silently dangle after reallocation or owner destruction.
- A range temporary lives for the whole loop by a frontend rule rather than a
  backend lifetime accident.
- Element syntax states copy versus read-only borrow versus writable borrow.
- Initial iterators do not need category tags, ADL, customization-point
  objects, proxy references, or raw pointer compatibility.

### Exit gate

`std::vector`, `std::array`, `std::string`, `std::string_view`, fixed arrays,
and an application-defined range all pass the same structural protocol and the
same invalidation tests, with no backend range lookup.

## Milestone 3: Callable Parameters And Generic Library Capabilities

Foundational algorithms need to accept predicates and operations. The current
baseline supports both confined forms: a typed lambda or function object may
bind to a direct by-value generic parameter, and concrete instantiation checks
each exact operation or predicate invocation before lowering. Immutable
parameters provide read-only invocation; parameters declared `mut` permit
repeatable mutable invocation. This is enough for the callback half of
foundational algorithms, but not yet a general callable model or generic range
algorithm surface.

### Confined callables

The accepted
[`callable-ownership-and-escape.md`](callable-ownership-and-escape.md)
contract now fixes one GTI-owned concrete identity/signature model and
read/mut/once invocation capability for lexical closures, callable objects,
and future exact function items. The implementation remains deliberately
confined until the lifecycle and owned-callable rows below land.

- The implemented first layer permits typed lambdas and function objects on
  direct by-value generic parameters whose lifetime is confined to one call.
- Semantics, HIR, and MIR record required calls, exact concrete signatures,
  selected lambda or `operator()` targets, and explicit confined call
  boundaries.
- Required calls may return `void`, exact `bool`, or an exact non-reference
  value without tracked borrowed state or lambda identity whose type is
  supplied by an explicit initializer, assignment, condition, or enclosing
  return.
- Immutable confined parameters require read-callable targets. A confined
  parameter declared `mut` accepts read-callable or mut-callable targets for
  repeatable invocation and retains the exact selected receiver capability
  through MIR and backend emission.
- `std::move(operation)()` on a direct by-value generic parameter requires
  once-callable invocation. It accepts an exact reusable target or nominal
  `operator() &&`, consumes the source under ordinary path-sensitive move
  rules, and retains the proving move and selected capability through MIR.
  This checkpoint permits consuming invocation only for receivers that do not
  structurally require active cleanup; cleanup-bearing callables need the
  future owned full-expression receiver representation.
- Proven nested forwarding is implemented only through another direct by-value
  generic parameter whose selected callee contract is confined. Semantic
  analysis resolves chains independent of declaration order, and HIR/MIR retain
  each concrete forwarding target.
- Keep `auto`-deduced, reference, tracked borrowed-state, and inferred
  lambda-identity results and callable references rejected. The implemented
  owned slice permits only explicit movement through an exact same-type generic
  result or the exact sole field of a concrete generic owner.
- Explicit `[target = std::move(source)]` move capture is implemented now that
  semantic/HIR/MIR capture ownership and local closure moves/drop are
  represented. Keep other init-capture expressions unavailable.
- Keep implicit capture defaults and untracked reference capture unavailable.
- Keep consuming invocation confined to named source places and direct generic
  parameters; bounded owned transport does not yet add owner extraction or
  invocation through a stored callable field.
- Defer a general owning `std::function`-style type erasure facility until a
  demonstrated client justifies a separate design; the accepted bounded
  contract deliberately preserves exact concrete callable types.

### Exact generic capabilities

The source concept layer now maps public standard-library declarations onto the
first exact frontend capabilities:

- `std::copy_constructible`, `std::copyable`, `std::movable`, and
  `std::default_initializable`;
- `std::equality_comparable` and `std::totally_ordered` based on exact operator
  contracts, with `std::ordered` retained as a compatibility spelling; and
- public unary/binary read, repeatable mutable, and once-callable relations,
  composed into predicates, operations, comparators, indirect iterator
  operations, and a consuming `once_action` utility.

Lifecycle checks use GTI traits and public construction availability. Nominal
comparison checks require exact public read-only member operators, and
constrained `T()` construction is represented through MIR rather than inferred
by the backend. Public aliases and implications are composed in the prelude;
the compiler owns only irreducible facts. User code may define multi-parameter
concepts and bounded trailing `requires` expressions with conjunction,
disjunction, and parentheses without introducing a second metaprogramming
language. Symbolic bodies receive only facts common to every alternative. The
first relational
slice supplies public input-iterator, iterator/sentinel, exact dereference, and
forward-iterator concepts; ordinary `<std/numeric>` uses them for
`std::accumulate`, and `<std/algorithm>` uses the forward contract for
`std::binary_search`. Requirements affect validity only and do not rank
overloads.
The remaining capability work is:

- structural complete-range, readable, writable, sized, and later bidirectional or
  random-access capabilities after the range protocol is stable;
- heterogeneous accumulation through a separately specified exact operation
  relationship, rather than implicit conversion;
- hashability through an exact hasher call rather than hidden ADL.

ADR 020 supplies the exact qualified class-specialization mechanism needed to
implement `std::hash<AppType>`. It does not itself define the hashability
capability or ship hash algorithms.

These capabilities should affect validity, not overload ranking. Do not import
C++ general requires-expressions, SFINAE, subsumption, partial specialization,
or a second template metaprogramming language merely to describe them.

### Bounded compile-time programming

- Scalar bindings, `static constexpr` class fields, concrete non-pack generic
  free functions and methods, exact scoped enums, fixed arrays, structural
  class/struct values, ordinary constexpr constructors, structured control
  flow, recursion, and frontend-selected `if constexpr` are implemented through
  one checked, resource-bounded GTI evaluator. Typed results retain canonical
  declaration/type/value identity and supply concrete array extents and
  value-generic arguments.
- Backend materialization consumes the exact frontend-proven value; it does not
  delegate selection or evaluation to native C++ constant evaluation.
- Restrict constant evaluation to deterministic, side-effect-free operations
  with explicit resource limits and useful stack diagnostics.
- Exact scoped-enum values, value arguments, array extents, and the initial
  `std::array<T, N>`/`std::gcd<T>` library clients use the same evaluator.
- Declaration-owned trailing type/value defaults and closed dependent
  `uint64_t` arithmetic are implemented by `L-GEN-01`: GTI normalizes them,
  applies them after exact inference, and carries their complete canonical
  identity into concrete reanalysis. Do not widen exact specialization into
  partial or constraint-selected specialization as a side effect.

This is library-enabling work, especially for constants and generic API
ergonomics, but it is not allowed to block the owner-tied container and
callable critical path when ordinary runtime source can express the same API.

### Exit gate

Ordinary GTI source can implement `find`, `find_if`, `count`, `all_of`,
`for_each`, `transform`, and `sort` over supported ranges without compiler
recognition of the public algorithm names.

## Milestone 4: Safe C++-Aligned Language Completeness

These additions are useful and familiar, but they should not displace the
lifetime and container work. Each must have complete frontend, HIR, MIR,
formatter, Tree-sitter, LSP, and diagnostic coverage.

| C++-familiar surface | GTI rule |
| --- | --- |
| `condition ? left : right` | implemented as a lazy owned-value merge with an exact bool condition, exact arm types, explicit move-only transfer, and branch-state merging; branch-selected borrowed results remain later breadth under `R-BORROWED-MERGES` in the restriction ledger |
| `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=` | implemented with GTI checked arithmetic and shift rules and one target-place evaluation |
| `do { ... } while (condition);` | implemented as a body-first loop CFG with the same boolean and cleanup rules as existing loops |
| `constexpr` and `if constexpr` | scalar and structural-aggregate bindings, concrete non-pack generic functions/methods, ordinary constructors, exact scoped enums/fixed arrays, structured control flow, recursion, and frontend-selected branches are implemented with bounded GTI evaluation; references, allocation, aggregate mutation, packs, operators, polymorphism, and payload/union/cleanup-owning values remain staged, and native C++ evaluation is never the language authority |
| `[[deprecated("message")]]` | compiler-owned API migration diagnostic, retained in hover and completion |
| documentation comments | declaration-owned Markdown available to generated library docs, hover, and completion |

### Bounded native interoperability

The bounded C ABI layer is implemented with familiar `extern "C"`
linkage blocks without promising a C++ or GTI binary ABI:

- only bodyless free-function declarations bind, using the exact identifier as
  one program-global native C symbol;
- parameters and results use a closed fixed-width integer, `float`, and `double` allowlist;
  `void` is also a result, and `std::string_view` is an immutable non-retained
  input lowered to the explicit `gti_c_string_view` counted record;
- `[[c_abi]] struct` opts a closed passive field family into compiler-owned
  source-order layout; valid records may cross by value or one-level pointer,
  while initialization policy remains in safe wrappers/native factories;
- `[[c_opaque]] struct Name;` opts one incomplete nominal handle into
  pointer-only passage. The generated C branch emits an incomplete typedef and
  the C++ branch preserves its exact namespace, so either language can complete
  private implementation state without exposing object layout;
- one-level raw pointers may cross when their pointee is `void`, an allowed
  scalar, a valid native record, or an opaque handle; pointer-bearing calls,
  including records containing pointers, require lexical `unsafe`, while
  pointer-free record, scalar-only, and counted-text calls remain safe;
- `c_string` carries a NUL-terminated `const char*` boundary, and
  `[[c_array(count)]]` admits the exact returned pointer-plus-count family,
  including one bounded outer pointer, without introducing general nested
  pointers;
- ordinary GTI classes/structs, enums, generics, ownership wrappers,
  `expected`, references, array parameters, bool, char, variadics, general
  pointer-to-pointer and function-pointer types, callbacks, and backend C++
  types do not cross the boundary;
- direct mode links native libraries through explicit compiler arguments after
  `--`; project manifests provide structured package/profile/target native
  inputs selected from the resolved target; source-level native includes and
  linker flags remain unavailable; and
- direct `--emit-native-header` emits the checked records and prototypes once
  for both C17 and C++20/C++23 adapter sources. The C++ branch preserves source
  namespaces but still exposes only C linkage; classes, overloads, templates,
  exceptions, and ownership stay behind the adapter rather than crossing it;
  and
- the standard runtime declarations use this same surface. The legacy
  compiler-owned `@runtime` allowlist remains accepted as a compatibility
  mechanism, not the only native path and not a general FFI.

Opaque pointers remain nullable and non-owning; ordinary GTI RAII wrappers own
factory/null/destroy policy. The exact implemented rules live in
[`docs/language/native-c-interop.md`](../../language/native-c-interop.md) and
[`docs/language/raw-pointers.md`](../../language/raw-pointers.md). Remaining work
includes callback types, annotated opaque-handle ownership transfer, casts,
array parameters/enums at the boundary, and manual lifetime. General nested
pointers remain deliberately unavailable beyond the annotated C-array return.
Those additions need explicit semantic, lifetime, ABI, build, and diagnostic design
rather than widening the current allowlist by accident.

Other conveniences enter when they unlock a real program or remove significant
friction and can be specified coherently. They are not allowed to delay a more
valuable systems-readiness slice merely to increase C++ syntax coverage.

## Milestone 5: Standard-Library Foundation

The systems-ready library should be layered. Portable policy belongs in GTI
source; narrow native C entries exist only for host services that cannot be
implemented portably and remain behind source-defined GTI wrappers.

### Required foundation modules

| Module area | Minimum systems-ready surface |
| --- | --- |
| utility | move, swap, exchange, pair, comparison helpers, limits |
| ownership | unique ownership, typed recoverable storage allocation, shared ownership, weak observation, and recoverable owner factories |
| optional values | `std::optional<T>` over checked single-slot storage; `expected<T, E>` observers and combinators |
| fixed and dynamic storage | complete array, vector, span, string view, and owning string APIs |
| traversal | structural iterators, sentinels, sized ranges, range-first foundational algorithms |
| text | byte/UTF-8 policy, parsing, formatting, and explicit owning/view conversion rules |
| math | portable primitive math functions, constants, integer utilities, and checked edge behavior |
| diagnostics | implement Execution §4.10's stable runtime failure records and source-facing messages |

`std::optional<T>` is now an ordinary move-only class over private checked
inline storage, not a nullable reference rule. Its first production slice
supports empty/engaged construction, checked access, reset/emplace, move-only
payload transfer, and exactly-once cleanup without allocation. Conditional
copy and assignment remain later `L-VALUE-01` breadth. `std::variant` and
arbitrary tuple packs can wait until independent pack element access and
visitation are justified by real uses.

### Host-service modules

Add narrow, versioned runtime operations and source-defined wrappers for:

- counted stdout/stderr and bounded stdin byte input are implemented;
- unbuffered file open/read/write/seek/tell/close and
  process-working-directory path resolution are implemented in `<std/cstdio>`;
  richer path handling, buffering, and explicit text decoding remain;
- monotonic and wall-clock time;
- deterministic pseudo-random engines plus an explicitly nondeterministic seed
  source are implemented in `<std/random>`; distribution APIs remain;
- process arguments are implemented through the owned
  `int main(int, std::vector<std::string>)` entry form; environment access and
  any owner-tied process views remain;

Recoverable host failures return `expected`; programmer contract failures such
as out-of-bounds access retain stable terminating diagnostics. The public
library must not expose C pointers or backend handles merely because the C ABI
uses them internally.

### Second container and algorithm wave

- Add a hash table and `std::unordered_map` only after exact hasher/equality
  capabilities and iterator invalidation are proven.
- Add a tree map only when ordering capabilities and ownership behavior are
  stable enough to justify it.
- Add sorting, binary search, partitioning, accumulation, copy/move algorithms,
  and range predicates with explicit value/borrow behavior.
- Prefer complete-range overloads. Add iterator/sentinel pairs only where a
  real subrange use cannot be expressed cleanly.

Linked lists, deques, regex, broad filesystem traversal/watch, locale-heavy
text, Unicode grapheme algorithms, parallel algorithms, weak memory-order
breadth, and detached threads are not required for the first systems-ready
library. Ordered scalar atomics including integer fetch operations, joined
tasks/threads, and mutex-guard access are required by the concurrency workload.
Omitted breadth should be documented
rather than covered by thin unsafe wrappers.

### Exit gate

At least one nontrivial application can use only documented public GTI APIs for
dynamic collections, text processing, ownership, error handling, files, time,
randomness, formatting, and testing. No example imports `gti_internal`.

## Compiler Track A: MIR, Optimization, And Backend Authority

This was originally organized as a parallel track and was serialized while the
runtime-performance gate was active. The exact compiler sequence in
[`implementation-sequence.md`](implementation-sequence.md) closed
`O-GAME-01` on 2026-08-27, so unrelated language, MIR, backend,
runtime-representation, and standard-library semantics work is no longer
parked by that campaign.

Implemented foundation:

1. Deterministic MIR printing, stable typed editing, independent proof replay,
   pass management, body-revisioned analysis invalidation, and verification.
2. MIR scalar block parameters/edge arguments, acyclic scalar promotion,
   literal/compute/branch folding, unreachable cleanup, and dead non-trapping
   value elimination.
3. Complete conservative per-instance call effects with exact acyclic static
   refinement and conservative recursion/virtual/native boundaries.
4. One optimized `LoweredProgram` consumed by every executable backend, with
   no source-expression execution authority.
5. Opt-in pre/post MIR, human remarks, versioned JSON reports, and exact current
   safety-operation counts.
6. O2/O3 proof-carrying discharge of exact fixed-array read bounds,
   sparse-storage read bounds/initialization, and checked integer
   add/subtract/multiply/negate overflow outcomes.
7. Deterministic monotone local dataflow with executable-edge tracking and
   proof-carrying scalar SCCP.
8. Dominance-derived natural-loop forests with bounded invariant/affine range
   facts, plus body-local place alias/escape facts used by safety invalidation.

Operational sequence: the exclusive row order, prerequisites, stop conditions,
and implementation exit gates live only in
[`implementation-sequence.md`](implementation-sequence.md). This roadmap keeps
the durable requirements: use verified MIR proofs, preserve exact failure and
partial effects, measure end-to-end runtime, and add general loop transforms,
MemorySSA, devirtualization, or a new backend only when a selected workload
proves the bounded architecture insufficient.

Systems readiness requires one checked executable representation to control behavior. It does
not require an LLVM backend or aggressive `-O3`. Correct `-O0`, deterministic
output, measurable local optimizations, and no semantic dependence on the
native optimizer are more important.

## Parallel Track B: Project Builds And Packages

Keep direct mode permanently available:

```sh
gti main.gti -O2 -o main
```

Add the staged project workflow from the build-system proposal:

1. extract immutable compiler and native-toolchain requests into `gti_driver`;
2. add `gti.toml`, one executable target, and dev/release profiles;
3. add project workflow commands: `gti build`, `check`, `run`, `test`, `clean`,
   and `metadata` are complete; structured native manifest inputs and test
   targets are complete;
4. add deterministic whole-program caching — complete;
5. add workspaces and source-only path dependencies — complete;
6. add exact Git dependency resolution, `gti.lock`, `fetch`, `--locked`, and
   `--offline` — complete for pinned full revisions;
7. make LSP project discovery read-only and use the same target/source-root
   facts as the CLI.

Steps 1 and 2 are complete: direct mode and project builds route immutable
compilation and native requests through the separately compiled `gti_driver`
library. Project mode discovers and validates schema-versioned `gti.toml`
manifests, resolves executable/test targets and profiles, and publishes
artifacts under `build/gti/`. Step 3 includes frontend-only
checking, build-and-run with exact arguments, safe cleanup, read-only
deterministic metadata, and package/profile/target native inputs with explicit
target selection, containment, ordering, and automatic compilation of declared
C and C++ sources. Project test targets build and execute independently in
deterministic order. Step 4 now adds a verified SHA-256 whole-program cache for
project build/run/test requests, with exact source-graph, effective policy,
runtime/toolchain, and admitted-environment identity. Requests with declared
native sources, native search directories (including dependency-injecting
environment paths), opaque native argument vectors, native link operands, or
unresolved library/framework inputs bypass the cache until their transitive
inputs are modeled. Cache hits skip parsing through
native linking; corruption rebuilds before replacement; `--no-cache` bypasses
lookup/publication; and direct mode remains uncached. Step 5 now adds canonical workspace membership, recursive
source-only path dependency graphs, direct package include aliases,
deterministic package selection/shared outputs, schema-9 metadata, and package
cache provenance without network access. Step 6 adds explicit, content-verified
acquisition of pinned full Git revisions and reproducible locked/offline builds.
The read-only driver project-facts bridge is the next independent milestone.

The systems-ready build workflow does not need a registry, package build
scripts, binary GTI libraries, source globbing, or CMake replacement for
building the GTI compiler.

## Parallel Track C: Specification, Tooling, And Quality

### Language and library specification

- Keep a normative grammar and a semantic contract for every shipped feature.
- Document evaluation order, ownership state transitions, runtime failures,
  and target behavior independently of C++.
- Generate public standard-library API documentation from retained source
  comments.
- Implement the bounded source-owned deprecation diagnostic and tooling
  metadata under the already published Edition 1 retention/removal policy.

### Diagnostics and editor tooling

- Finish compiler-owned semantic tokens and remove confident identifier
  guessing from the LSP fallback.
- Add documentation hover, signature help, document symbols, references, and
  safe rename using compiler symbol identity.
- Make completion, definition, formatting, and diagnostics project-aware
  without letting the LSP fetch or build dependencies.
- Keep Tree-sitter structural highlighting usable without the LSP and keep GTI
  visuals aligned with equivalent C++ roles.
- Add a warning/lint policy that does not turn backend C++ warnings into GTI
  language rules.

### Verification and robustness

- Add parser, semantic, HIR, MIR, backend, CLI, LSP, formatter, Tree-sitter,
  installed-toolchain, and standard-library tests for each feature.
- Parse and compile every valid example in CI; keep negative examples tied to
  stable diagnostic codes and precise spans.
- Add fuzzing for lexing, parsing, formatting, source loading, and protocol
  framing; add differential and property tests for numeric and container edge
  behavior.
- Run sanitizer builds and platform release smoke tests.
- Implement the benchmark harness, compiler phase timing, optimization remarks,
  safety-check reports, and deterministic HIR/MIR dumps before making broad
  performance claims.
- Test both supported C++ backend modes where their representations differ.

## C++ Features: Adopt, Adapt, Or Defer

### Adopt or adapt for systems readiness

- bounded `constexpr` and `if constexpr`;
- range-for, iterators, spans, and algorithms with tracked owner lifetimes;
- RAII, smart ownership, and deterministic destruction without the rule of
  five;
- confined callable parameters and explicit move captures;
- deprecation attributes and documentation comments;
- an explicit, audited native service boundary for standard-library host
  operations.

### Preserve the spelling but improve the rule

- one-level `T*`/`const T*` retain familiar declarators, while dangerous
  operations require lexical `unsafe` and raw pointers never imply ownership.
- `T&` is non-null and read-only; `mut T&` is a writable borrow.
- `std::move(place)` consumes a tracked place instead of producing an
  unspecified moved-from value.
- range-for owns temporaries and tracks invalidation.
- `switch` has no implicit fallthrough.
- numeric conversions and dangerous arithmetic edges are checked.
- constructors remain explicit and overloads remain exact.
- classes use generated lifecycle facts instead of C++ special-member
  suppression rules.
- constraints describe exact capabilities without SFINAE or overload ranking.

### Later breadth unless a readiness client proves necessity

- unrestricted pointer-to-pointer and first-class function-pointer types beyond
  the bounded C out-parameter/callback clients, unchecked casts, source-level
  `new`/`delete`, placement construction, and manual lifetime;
- textual macros and general-purpose preprocessing;
- exceptions and native unwinding;
- ADL, free operator lookup, rewritten equality, conversion operators, and
  customization-point objects beyond exact domain-operator capabilities;
- implicit user conversions and conversion-ranked overload resolution;
- unrestricted multiple state-bearing inheritance, diamonds, `protected`, and
  covariant virtual returns;
- initializer-list preference, aggregate list conversion, CTAD, SFINAE,
  partial or constraint-selected specialization, and unrestricted compile-time
  metaprogramming;
- value packs, non-`uint64_t` value domains, and unrestricted dependent
  expressions beyond the bounded `L-GEN-01` default/argument model;
- stored reference captures, general escaping lambdas, and type erasure beyond
  the bounded owned-callable minimum;
- mutable, reference, nested, inherited, or partial-move structured bindings
  whose copy/borrow/move behavior is not represented by the current
  hidden-owner and projected-place model;
- coroutines, generators, and reflection;
- unrestricted manual allocation/lifetime policy, varargs, packing/bit-fields,
  and freestanding execution beyond the bounded systems-readiness clients;
- binary modules, separate compilation, and a stable native GTI ABI.

“Later breadth” is not “never” and is not tied to a version number. It means no
current readiness workload requires the broader form. A focused client can
move it earlier after showing its safety model, IR ownership,
standard-library need, and tooling impact.

## Operational Sequence

The maintained goals, prerequisites, and current ready queue live in
[`implementation-sequence.md`](implementation-sequence.md). At this checkpoint
the source executable-body cutover is complete. Every body identity
recorded by `tests/mir_census_baseline.json` uses verified optimized MIR and
the general C++ body emitter. The no-MIR emitter and executable AST statement
route are gone; the exact census and two-endpoint corpus oracle guard that
result.

MIR failure effects cover functions, constructors, and destructors and permit
conservative true summaries while rejecting unproved false claims and
propagation drift. Broader double-failure, embedding, task, and callback
containment remain explicit feature work rather than retroactive claims of the
hosted boundary.

The generated-item inventory is target-independent and exhaustive for hosted
entry, program initialization, structural/callable adapters, lifecycle cleanup,
native callbacks, and concrete generic functions/constructors. ADR 016 is
complete: C++ declaration/template assembly consumes the immutable lowered
declaration, symbol, instance, layout, ABI, MIR, and generated-item tables, and
the transitional frontend tuple has been removed. A future backend starts from
that same self-contained `LoweredProgram` contract.

Do not copy a numbered implementation queue back into this roadmap. Update the
operational plan as rows complete and update this document only when a durable
capability or release gate changes.

## Soft 1.0 Readiness Gates

### Language

- Every accepted construct has documented frontend semantics and HIR/MIR
  representation.
- Integer, floating-point, evaluation-order, temporary, borrow, move, and drop
  behavior is backend-independent.
- The safe concurrency/data-race boundary, ownership transfer/share rules, and
  bounded public thread/task, ordered scalar atomic/fetch, and mutex-guard
  profile are executable and verified.
- All public standard-library features are expressible through ordinary GTI
  declarations plus narrowly audited runtime/internal capabilities.
- A compatibility and future-edition policy is published.

### Standard library

- The required foundation and host-service modules are implemented, documented,
  and tested with primitive, copyable aggregate, move-only, polymorphic, empty,
  failure, and boundary cases.
- Public examples never depend on `gti_internal`.
- Public names are not compiler-recognized shortcuts.
- API removals and changes follow the compatibility policy.

### Compiler and runtime

- Invalid GTI is rejected before native compilation with stable source-facing
  diagnostics.
- The C++ backend consumes one authoritative checked representation for every
  executable operation family.
- O0 correctness does not depend on native optimization; higher levels preserve
  identical observable behavior.
- Compiler output, package resolution, and report formats are deterministic
  where documented.
- Sanitizer, fuzz, differential, and installed-toolchain tests have no open
  release-blocking failures.

### Project and tooling

- Direct compile commands remain stable.
- Manifest build/check/run/test, path and locked Git dependencies, offline
  builds, and safe cleanup work from installed toolchains.
- Formatter, parser, highlighting, diagnostics, hover, completion, definition,
  references, and rename agree with compiler semantics.
- Project discovery gives CLI and LSP the same target and source-root facts.

### Release

- All supported archives contain matching compiler, LSP, parser, runtime,
  standard library, metadata, checksums, and licenses.
- Release candidates pass a documented compatibility window with no unplanned
  source breakage.
- On a published reference configuration, fixed-array overflow reaches at most
  1.2x idiomatic C++, core checked scalar/container kernels reach at most 1.5x
  idiomatic C++, and the game-style update reaches at most 1.5x
  semantic-equivalent and 2x idiomatic C++. Correctness/failure records match,
  controls stay within the recorded regression policy, and no constituent
  misses a gate without a completed fix or measured-defer record.
- Known omissions are documented as omissions rather than silently delegated
  to the C++ backend.

The gates and feature scope may change as the workloads expose missing pieces.
When every gate and workload is satisfied, 1.0.0 is both a meaningful systems-
readiness claim and a declared compatibility boundary rather than a statement
that GTI has accumulated enough syntax.

## Upstream Reconciliation Supplement (0.402.0)

The following milestone excerpt was retained from upstream `fe2d8751` during
reconciliation of the modern roadmap. It preserves the complete incoming
planning text, including the later environment and reflection updates, rather
than dropping it when the active roadmap changes structure. Only relative
links to the implementation sequence were adjusted for this archive location.
This is historical context, not a second current queue; use the active roadmap,
language/architecture contracts and implementation sequence for new work.

## Milestone 5: Standard-Library Foundation

The systems-ready library should be layered. Portable policy belongs in GTI
source; narrow native C entries exist only for host services that cannot be
implemented portably and remain behind source-defined GTI wrappers.

### Required foundation modules

| Module area | Minimum systems-ready surface |
| --- | --- |
| utility | move, swap, exchange, pair, comparison helpers, limits |
| ownership | unique ownership, typed recoverable storage allocation, shared ownership, weak observation, and recoverable owner factories |
| optional values | `std::optional<T>` over checked single-slot storage; `expected<T, E>` observers and combinators |
| fixed and dynamic storage | complete array, vector, span, string view, and owning string APIs |
| traversal | structural iterators, sentinels, sized ranges, range-first foundational algorithms |
| text | byte/UTF-8 policy, parsing, formatting, and explicit owning/view conversion rules |
| math | portable primitive math functions, constants, integer utilities, and checked edge behavior |
| diagnostics | implement Execution §4.10's stable runtime failure records and source-facing messages |

`std::optional<T>` is now an ordinary move-only class over private checked
inline storage, not a nullable reference rule. Its first production slice
supports empty/engaged construction, checked access, reset/emplace, move-only
payload transfer, and exactly-once cleanup without allocation. Conditional
copy and assignment remain later `L-VALUE-01` breadth. `std::variant` and
arbitrary tuple packs can wait until independent pack element access and
visitation are justified by real uses.

### Host-service modules

Add narrow, versioned runtime operations and source-defined wrappers for:

- counted stdout/stderr and bounded stdin byte input are implemented;
- unbuffered file open/read/write/seek/tell/close and
  process-working-directory path resolution are implemented in `<std/cstdio>`;
  richer path handling, buffering, and explicit text decoding remain;
- monotonic and wall-clock time;
- deterministic pseudo-random engines plus an explicitly nondeterministic seed
  source are implemented in `<std/random>`; distribution APIs remain;
- process arguments are implemented through the owned
  `int main(int, std::vector<std::string>)` entry form; read-only environment
  lookup returns independent optional strings through `<std/environment>`;
  environment mutation/enumeration, child-local overrides and any owner-tied
  process views remain;

Recoverable host failures return `expected`; programmer contract failures such
as out-of-bounds access retain stable terminating diagnostics. The public
library must not expose C pointers or backend handles merely because the C ABI
uses them internally.

### Second container and algorithm wave

- Add a hash table and `std::unordered_map` only after exact hasher/equality
  capabilities and iterator invalidation are proven.
- Add a tree map only when ordering capabilities and ownership behavior are
  stable enough to justify it.
- Add sorting, binary search, partitioning, accumulation, copy/move algorithms,
  and range predicates with explicit value/borrow behavior.
- Prefer complete-range overloads. Add iterator/sentinel pairs only where a
  real subrange use cannot be expressed cleanly.

Linked lists, deques, regex, broad filesystem traversal/watch, locale-heavy
text, Unicode grapheme algorithms, parallel algorithms, weak memory-order
breadth, and detached threads are not required for the first systems-ready
library. Ordered scalar atomics including integer fetch operations, joined
tasks/threads, and mutex-guard access are required by the concurrency workload.
Omitted breadth should be documented
rather than covered by thin unsafe wrappers.

### Exit gate

At least one nontrivial application can use only documented public GTI APIs for
dynamic collections, text processing, ownership, error handling, files, time,
randomness, formatting, and testing. No example imports `gti_internal`.

## Compiler Track A: MIR, Optimization, And Backend Authority

This was originally organized as a parallel track and was serialized while the
runtime-performance gate was active. The exact compiler sequence in
[`implementation-sequence.md`](implementation-sequence.md) closed
`O-GAME-01` on 2026-08-27, so unrelated language, MIR, backend,
runtime-representation, and standard-library semantics work is no longer
parked by that campaign.

Implemented foundation:

1. Deterministic MIR printing, stable typed editing, independent proof replay,
   pass management, body-revisioned analysis invalidation, and verification.
2. MIR scalar block parameters/edge arguments, acyclic scalar promotion,
   literal/compute/branch folding, unreachable cleanup, and dead non-trapping
   value elimination.
3. Complete conservative per-instance call effects with exact acyclic static
   refinement and conservative recursion/virtual/native boundaries.
4. One optimized `LoweredProgram` consumed by every executable backend, with
   no source-expression execution authority.
5. Opt-in pre/post MIR, human remarks, versioned JSON reports, and exact current
   safety-operation counts.
6. O2/O3 proof-carrying discharge of exact fixed-array read bounds,
   sparse-storage read bounds/initialization, and checked integer
   add/subtract/multiply/negate overflow outcomes.
7. Deterministic monotone local dataflow with executable-edge tracking and
   proof-carrying scalar SCCP.
8. Dominance-derived natural-loop forests with bounded invariant/affine range
   facts, plus body-local place alias/escape facts used by safety invalidation.

Operational sequence: the exclusive row order, prerequisites, stop conditions,
and implementation exit gates live only in
[`implementation-sequence.md`](implementation-sequence.md). This roadmap keeps
the durable requirements: use verified MIR proofs, preserve exact failure and
partial effects, measure end-to-end runtime, and add general loop transforms,
MemorySSA, devirtualization, or a new backend only when a selected workload
proves the bounded architecture insufficient.

Systems readiness requires one checked executable representation to control behavior. It does
not require an LLVM backend or aggressive `-O3`. Correct `-O0`, deterministic
output, measurable local optimizations, and no semantic dependence on the
native optimizer are more important.

## Parallel Track B: Project Builds And Packages

Keep direct mode permanently available:

```sh
gti main.gti -O2 -o main
```

Add the staged project workflow from the build-system proposal:

1. extract immutable compiler and native-toolchain requests into `gti_driver`;
2. add `gti.toml`, one executable target, and dev/release profiles;
3. add project workflow commands: `gti build`, `check`, `run`, `test`, `clean`,
   and `metadata` are complete; structured native manifest inputs and test
   targets are complete;
4. add deterministic whole-program caching — complete;
5. add workspaces and source-only path dependencies — complete;
6. add exact Git dependency resolution, `gti.lock`, `fetch`, `--locked`, and
   `--offline` — complete for pinned full revisions;
7. make LSP project discovery read-only and use the same target/source-root
   facts as the CLI.

Steps 1 and 2 are complete: direct mode and project builds route immutable
compilation and native requests through the separately compiled `gti_driver`
library. Project mode discovers and validates schema-versioned `gti.toml`
manifests, resolves executable/test targets and profiles, and publishes
artifacts under `build/gti/`. Step 3 includes frontend-only
checking, build-and-run with exact arguments, safe cleanup, read-only
deterministic metadata, and package/profile/target native inputs with explicit
target selection, containment, ordering, and automatic compilation of declared
C and C++ sources. Project test targets build and execute independently in
deterministic order. Step 4 now adds a verified SHA-256 whole-program cache for
project build/run/test requests, with exact source-graph, effective policy,
runtime/toolchain, and admitted-environment identity. Requests with declared
native sources, native search directories (including dependency-injecting
environment paths), opaque native argument vectors, native link operands, or
unresolved library/framework inputs bypass the cache until their transitive
inputs are modeled. Cache hits skip parsing through
native linking; corruption rebuilds before replacement; `--no-cache` bypasses
lookup/publication; and direct mode remains uncached. Step 5 now adds canonical workspace membership, recursive
source-only path dependency graphs, direct package include aliases,
deterministic package selection/shared outputs, schema-9 metadata, and package
cache provenance without network access. Step 6 adds explicit, content-verified
acquisition of pinned full Git revisions and reproducible locked/offline builds.
The read-only driver project-facts bridge is the next independent milestone.

The systems-ready build workflow does not need a registry, package build
scripts, binary GTI libraries, source globbing, or CMake replacement for
building the GTI compiler.

## Parallel Track C: Specification, Tooling, And Quality

### Language and library specification

- Keep a normative grammar and a semantic contract for every shipped feature.
- Document evaluation order, ownership state transitions, runtime failures,
  and target behavior independently of C++.
- Generate public standard-library API documentation from retained source
  comments.
- Implement the bounded source-owned deprecation diagnostic and tooling
  metadata under the already published Edition 1 retention/removal policy.

### Diagnostics and editor tooling

- Finish compiler-owned semantic tokens and remove confident identifier
  guessing from the LSP fallback.
- Add documentation hover, signature help, document symbols, references, and
  safe rename using compiler symbol identity.
- Make completion, definition, formatting, and diagnostics project-aware
  without letting the LSP fetch or build dependencies.
- Keep Tree-sitter structural highlighting usable without the LSP and keep GTI
  visuals aligned with equivalent C++ roles.
- Add a warning/lint policy that does not turn backend C++ warnings into GTI
  language rules.

### Verification and robustness

- Add parser, semantic, HIR, MIR, backend, CLI, LSP, formatter, Tree-sitter,
  installed-toolchain, and standard-library tests for each feature.
- Parse and compile every valid example in CI; keep negative examples tied to
  stable diagnostic codes and precise spans.
- Add fuzzing for lexing, parsing, formatting, source loading, and protocol
  framing; add differential and property tests for numeric and container edge
  behavior.
- Run sanitizer builds and platform release smoke tests.
- Implement the benchmark harness, compiler phase timing, optimization remarks,
  safety-check reports, and deterministic HIR/MIR dumps before making broad
  performance claims.
- Test both supported C++ backend modes where their representations differ.

## C++ Features: Adopt, Adapt, Or Defer

### Adopt or adapt for systems readiness

- bounded `constexpr` and `if constexpr`;
- range-for, iterators, spans, and algorithms with tracked owner lifetimes;
- RAII, smart ownership, and deterministic destruction without the rule of
  five;
- confined callable parameters and explicit move captures;
- deprecation attributes and documentation comments;
- an explicit, audited native service boundary for standard-library host
  operations.

### Preserve the spelling but improve the rule

- one-level `T*`/`const T*` retain familiar declarators, while dangerous
  operations require lexical `unsafe` and raw pointers never imply ownership.
- `T&` is non-null and read-only; `mut T&` is a writable borrow.
- `std::move(place)` consumes a tracked place instead of producing an
  unspecified moved-from value.
- range-for owns temporaries and tracks invalidation.
- `switch` has no implicit fallthrough.
- numeric conversions and dangerous arithmetic edges are checked.
- constructors remain explicit and overloads remain exact.
- classes use generated lifecycle facts instead of C++ special-member
  suppression rules.
- constraints describe exact capabilities without SFINAE or overload ranking.

### Later breadth unless a readiness client proves necessity

- unrestricted pointer-to-pointer and first-class function-pointer types beyond
  the bounded C out-parameter/callback clients, unchecked casts, source-level
  `new`/`delete`, placement construction, and manual lifetime;
- textual macros and general-purpose preprocessing;
- exceptions and native unwinding;
- ADL, free operator lookup, rewritten equality, conversion operators, and
  customization-point objects beyond exact domain-operator capabilities;
- implicit user conversions and conversion-ranked overload resolution;
- unrestricted multiple state-bearing inheritance, diamonds, `protected`, and
  covariant virtual returns;
- initializer-list preference, aggregate list conversion, CTAD, SFINAE,
  partial or constraint-selected specialization, and unrestricted compile-time
  metaprogramming;
- value packs, non-`uint64_t` value domains, and unrestricted dependent
  expressions beyond the bounded `L-GEN-01` default/argument model;
- stored reference captures, general escaping lambdas, and type erasure beyond
  the bounded owned-callable minimum;
- mutable, reference, nested, inherited, or partial-move structured bindings
  whose copy/borrow/move behavior is not represented by the current
  hidden-owner and projected-place model;
- coroutines, generators, runtime reflection and source generation
  (compile-time reflection over declarations is delivered; see the
  bounded compile-time programming section);
- unrestricted manual allocation/lifetime policy, varargs, packing/bit-fields,
  and freestanding execution beyond the bounded systems-readiness clients;
- binary modules, separate compilation, and a stable native GTI ABI.

“Later breadth” is not “never” and is not tied to a version number. It means no
current readiness workload requires the broader form. A focused client can
move it earlier after showing its safety model, IR ownership,
standard-library need, and tooling impact.
