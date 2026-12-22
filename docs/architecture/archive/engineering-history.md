# Historical architecture evidence

These excerpts preserve earlier measurements, audits and superseded designs
from the [guidance revision](https://github.com/lang-gti-official/gti/tree/a8d2e7f4ae959df2eb91a9ccfbfbb7516f98bc71/docs/architecture).
Commands, limits and recommendations describe their original revisions.
Consult the [current documents](../../index.md) for today's contracts.

## Callable measurements

The 2026-10-25 macOS arm64 checkpoint uses 400-million-iteration workloads so
each measured run exceeds 0.09 seconds. Five-sample medians for C++23/O3 versus
LLVM/O3 were 100.606/100.519 ms for direct calls, 102.091/101.377 ms for a
borrowed-capture closure, 94.638/649.676 ms for an invocation pointer, and
99.422/654.378 ms for the mixed closure/pointer path. Direct and closure paths
are within about 1%; the roughly sevenfold pointer overhead is stable and
material.
The pointer executables were 107,048/122,344 bytes; direct executables were
106,744/105,688 bytes and closure executables 106,744/105,640 bytes. The
separate owned-closure executable was 105,768 bytes and retained no GTI
allocation-provider symbol. This isolates a remaining indirect-adapter/inlining
cost; it is not final O-LLVM-09 performance acceptance.

## Native backend audits

### LLVM Readiness Audit (2026-10-24)

Initial source baseline for the references below:
`a31de551ee796766d38dfd15986257f610f01345` (0.472.0),
including the independent backend foundation and source-defined concept policies.
This is a structural review, not evidence of executable LLVM support. The
foundation's previous integration recorded 759/855 tests passing before the
owner stopped that broad run; it did not complete the full suite. Its focused
backend and installed-consumer checks passed. Neither result certifies future
LLVM-generated programs.

Reconciled main `3cc3b3dc1b39b9cf55f04d1ddae7d533bde2b86d` (0.473.0)
adds thread-local storage. The reviewed contract delta includes
`MirThreadLocalStorage`, initializer bodies, explicit ensure/begin/drain
operations, a generated-storage item and new defined-failure outcomes. These
are part of the campaign's final coverage baseline. The runtime cleanup-entry
and lifetime APIs in `runtime_thread.hpp` are currently C++-only, adding another
concrete C-ABI prerequisite; ordinary class/storage work owns TLS representation,
and the concurrency bucket completes multi-thread entry/drain composition.
O-LLVM-02 subsequently implements the vocabulary, admission and growing-source
dependency gates described above; the table's fixed-two-file observation below
remains the original audit finding, not the current gate behavior.

**Assessment:** retain the sealed input, backend interface, distinct library,
and driver-owned artifact boundary. No replacement IR or pipeline refactor is
justified by this audit. The foundation is a sound starting boundary, but native
execution contracts are still prerequisites, not completed architecture.

| Finding and concrete evidence | Consequence and owner |
| --- | --- |
| `LlvmBackend::generate` verifies the owned input, checks the host, initializes LLVM, and rejects execution (`src/compiler/llvm_backend.cpp:61`). `LoweredProgram` owns MIR and concrete/generated inventories (`include/gti/lowered_program.h:738`). | Correct foundation. Keep one verified immutable input alive for the entire generation session. Shared value types named `SemanticType` or IDs named `Hir*` in that contract are not permission to consult semantic/HIR objects. |
| `LlvmBackendOptions` contains only optimization/debug switches; there is no target machine, module, layout or function ABI planner (`include/gti/llvm_backend.h:18`). Native C/union layout rows exist, but ordinary class layout is not a published C++ ABI (`include/gti/mir.h:1269`, `include/gti/lowered_program.h:241`). | Fix before real lowering: a private target session, recursive type/layout map, symbol/function ABI plans, and explicit failure-result convention. Ordinary object representation remains backend policy; missing language facts must be added upstream with verifier coverage. |
| `LoweredFunctionDeclaration` records linkage and exact external symbols, but not the platform's register/indirect classification of a C call (`include/gti/lowered_program.h:318`). The C record oracle checks physical offsets (`tests/native_record_c_oracle_test.py`). | C record layout alone cannot establish a working foreign call. Native ABI classification needs bidirectional compiled C oracles for arguments, results and callbacks on each shipped target. It must be separate from the private GTI calling convention. |
| `runtime/include/gti/runtime.hpp` adapts C++ text views to C records; `runtime/include/gti/runtime_thread.hpp:12` uses a private C++ exception for worker failure handoff. `src/compiler/cpp_support_preamble.cpp` emits templated lifetime/owner helpers. | Runtime migration is required. Reuse versioned C services, lower type-dependent mechanisms from the verified program, and add narrow C status/callback entry points where needed. Calling a C++ helper or throwing through LLVM frames is not a portable runtime ABI. |
| The LLVM-specific source gate lists exactly two files and its C++ include pattern targets `gti/...` headers (`tests/backend_boundary_test.py:82`). | Strengthen before adding implementation files: discover the backend's complete source/header ownership, inspect local and transitive private dependencies, and add negative mutation controls. Current passing gates do not protect an unlisted future `llvm_*.cpp`. |
| Object publication uses a binary stream, although the helper is named `publishTextAtomically` (`src/driver/build.cpp:1967`). Linking distinguishes source and object (`src/driver/build.cpp:3554`), but object caching is bypassed and project selection remains C++. | Keep the existing byte artifact and publisher. Add real-object execution tests, project/cache identity, target policy, debug artifacts and installed-toolchain coverage before making LLVM the default. A helper name alone is not grounds for a refactor. |

The highest early correctness risks are unchecked LLVM poison/undefined behavior,
success-only publication of call results, partial-construction cleanup, native
ABI mismatch, and thread/callback containment. These cross language buckets and
must be covered from their first use. In particular, GTI `Invoke` expresses a
verified success/failure split; it does not require LLVM exception-handling
`invoke` or a host personality function.

[ADR 031](../../decisions/031-native-llvm-backend-foundation.md) records the
production backend decision.

### LLVM Execution Audit (2026-10-25)

Baseline `237129c6c0ab2974babaeb6c4b9eb226c321e344` includes O-LLVM-05/06
places, ordinary class lifecycles and TLS. The earlier readiness audit above is
historical; its missing session, dependency gates and TLS C registry are now
implemented. The sealed-input/session/layout/ABI separation remains sound; this
audit does not justify another IR or a backend-wide refactor.

The three existing native execution suites passed, but a new differential probe
found an admitted-program bug: a moved named class argument activated its
prepared drop without storing the object in that place. A later argument panic
then destroyed uninitialized storage. `body.cpp` now publishes the `CallInput`
destination before lifecycle activation and uses that same address for class
transport. `llvm_class_execution` checks reverse cleanup of staged arguments,
constructor-argument failure before invocation, and exactly-once cleanup after
callee failure, against C++20/23 and native O0/O1/O2/O3.

This is bounded execution evidence, not whole-language conformance. Native C
aggregate classification, private ownership capabilities, virtual dispatch,
worker/callback containment, object caching and default-backend promotion retain
their campaign prerequisites. No pending admission rule is weakened by this fix.
The sequence owns future implementation instructions. The sections above remain
the authority for what is implemented today.

## Editor reanalysis

- Editor MIR checks callers of library-only instances against signature-only
  declarations, but MIR does not yet accept every call to a declaration as it
  accepts the call to the lowered body (see "Signature-only declarations" in
  [mir.md](../mir.md)). A snapshot MIR rejects is analysed a second time with
  library-only bodies (`mirSignatureOnlyFallback` in the trace), so such a
  snapshot costs both analyses on the first confirmation. Measured with a message-flow probe
  (`didOpen`, then `didChange` edits with `GTI_LSP_UPDATE_DEBOUNCE_MS=0`, time
  to the matching `publishDiagnostics`, phases from `GTI_LSP_FRONTEND_TRACE`)
  on `examples/089-library-workflow.gti`, a steady edit fell from about
  750-820 ms to about 370-410 ms (HIR 107 -> 59 ms over 564 -> 138 function
  instances with 144 omitted bodies, MIR stage 360 -> 52 ms). Of the 197
  single-file examples, 35 valid ones take the second analysis, such as
  `examples/058-formatted-output.gti` (a steady edit 234 -> 320 ms): their
  calls use a temporary argument, owned-pointee projection, stored-carrier
  return or persistent-storage borrow that MIR verifies only against a
  lowered callee.
  Across the test fixtures the share is higher (542 of 1637). Removing that
  fallback needs the MIR rules listed there to take their facts from the
  signature contract.
- In the earlier restricted-container implementation, omitting a library-only
  body also left undiscovered the instances only
  that body requests, and their instance diagnostics with them, even when a
  library-only argument causes the error: `std::vector<std::string_view>`'s
  `push_back` requests the storage helper whose analysis reports
  `GTI-S2045`, so `gti check` rejects
  `tests/coverage/rejections/own-x12-view-in-vector.gti` and the editor
  publishes nothing. It was the only such difference across the examples and
  test fixtures. Reporting them needs the closure of an omitted instance to
  be discovered, or remembered as diagnostic-free from an earlier complete
  lowering.
  The cited fixture now checks an escaping owner lifetime rather than rejecting
  borrowed container elements. The historical measurements above do not verify
  editor parity for the new borrowed-storage implementation.

## Earlier editor design assumptions

### Do Not Copy From clangd Yet

GTI does not need C++ preambles/PCH, compile-command borrowing, macro
spelling/expansion locations, background index shards, remote indexes,
clangd-style full semantic translation-unit AST caches, or one worker per
translation unit. The analysis pool is a fixed, small set of interchangeable
workers. Parsed units, checked integer returns and library instance deltas
each have their own admission rules. None of these caches retains a
translation unit's semantic model.

## Local receiver measurements

The clean `2c8d4561` implementation's paired local-interface benchmark drops
from 223.175 to 120.008 ms without a material control regression. Exact
identities, candidate selection, compiler-time/size/memory controls, and the
arm64 macOS/workload limitations are recorded in the
[performance campaign](../../plans/archive/performance-tooling.md#o-measure-02-exact-head-runtime-facility-campaign-2026-10-01).

## Parameter receiver measurements

On the `interface.gti` runtime probe (an interface helper taking `Update&`,
called with a local `Linear`), arm64 macOS O3 medians drop from 374.97 to
257.02 ms. That equals the local-receiver variant (257.41 ms) and is within 9%
of the direct-call proxy (237.70 ms). Control probes emit byte-identical C++
modulo checkout-path instance digests. GTI-only compile time is unchanged
within noise. See
[performance-tooling.md](../../plans/archive/performance-tooling.md#closed-world-exact-parameter-receivers-2026-10-09).

## Library ownership snapshot

Initial evidence snapshot: 2026-10-08, reviewed against `14caa023`; reconciled
against integrated 0.399.1 on 2026-10-11. Prefix and terminated-string rows
describe delivered S-ALLOC-09 source policy, not an unmerged branch. This ledger
classifies current ownership and remaining boundaries; it does not approve or
schedule migrations. Source and owning tests take precedence when an
entry becomes stale.

## Formatting allocations

Results, spec validation and errors are unchanged. `tests/slow/stdlib/format/`
compares a broad spec matrix with the output recorded before this layout, and
it passes at O0 and O3. A `format("{}:{}", i, j)` result previously cost about
five allocations: a digits string per integer, an exact-size output regrowth
per append, and a regrowth for the literal. That drove a 2-5x gap to C++ in
formatting-heavy code; see
[performance-tooling.md](../../plans/archive/performance-tooling.md#allocation-lean-formatting-2026-10-09).

## Earlier build status

Status: Current implementation. Local and pinned-Git dependencies,
deterministic workspaces, lockfiles, explicit dependency acquisition, and
consumer-approved native package build scripts are implemented. Finer-grained
GTI compilation remains a plan. Source-package registries, SemVer resolution,
explicit add/fetch and deterministic publication are implemented behind a
backend-independent protocol; Gitea Generic Packages is the official bootstrap
backend.

## Earlier bundle scope

The separate scalar driver API below supplies the first executable importer and
performs additional compiler/backend validation.
There is no new CLI flag or manifest mode. Ordinary source stays `.gti`;
`.gtimeta` is reserved but not emitted because no independently usable semantic
metadata artifact exists yet. The existing engine embedding library mode is a
different C ABI contract and retains its current behavior.

## Scalar imports

### Imported scalar declarations (bounded separate compilation)

The executable artifact profile projects primitive parameter and primitive or
`void` result metadata into ordinary exported declarations on a virtual source
unit. The driver marks
the loaded unit with `compiledScalarInterface`; source syntax cannot create this
provenance and the marker grants no compiler-private capabilities. The semantic
source seal and cache context retain it.

Definition closure permits a declaration on that unit only for the bounded
nongeneric, safe scalar signature with no defaults or ownership/callable
summaries. Ordinary unresolved source calls continue to emit the existing
missing-definition diagnostic. Imported calls remain opaque and conservatively
fallible. After lowering, the compiler validates an explicit binding for each
remaining GTI declaration before LLVM can emit it. The producer separately
checks explicit export and the exact signature and preserves checked failure
propagation through the verified linkage plan; object code does not
supply semantic authority. For project targets, compiler-owned export selection
resolves each manifest-selected name against the root unit's lowered declaration
records before constructing keys. The manifest supplies logical package/target
identity; the source graph supplies the root module identity. A selected name
exports its explicitly exported overloads. Missing, entirely private and
imported-unit selections cannot become exports by manifest fiat.

This is not a general semantic metadata importer. Nominal types, borrowed
contracts, generics and semantic-shaping constants still require the F1/F3
schemas and staged query work in [ADR 032](../../decisions/032-compiled-library-bundles.md).
See the [typed driver profile](../build-and-driver.md#executable-typed-separate-compilation-profile)
for linkage, compatibility and the runnable source-absent example.

## Retired storage removal

Historically, program v62/body v54 added an exact `elementCleanup` recipe on private
`StorageDestroy` and `PrefixStoragePop` calls when the element belongs to the
represented cleanup family. Lowering derives it from the concrete operand;
the MIR verifier independently rederives and compares the entire recipe and
its destructor propagation. These calls retain both their local bounds/state
outcomes and source-destructor effects. Proving a local check safe does not
prove element cleanup safe. Effect composition includes every source destructor
in the recipe, and unrelated instructions cannot carry a recipe. Both private
removal families are now retired. Source sparse and prefix policy invoke general
`ObjectDestroy` below with the same exact recipe contract.

## Private storage walkers

Historically, program v61/body v53 extended the cleanup tree with one unprojected
element recipe for owning storage and prefix storage. Both private storage
engines and their native live-slot walkers are now replaced by ordinary source
reverse traversal and general `ObjectDestroy`; the remaining paragraph records
the original protocol. A collection drop walks live
elements in reverse index order (skipping uninitialized sparse slots), runs
the exact child recipe, ends the element representation lifetime, and finally
releases the allocation. The live bit/prefix length is retired before entering
element cleanup. Nested collections share the explicit primary/secondary
failure protocol rather than native exception unwinding. Direct
lifecycle-guarded source-destructor leaves, unique owners, and
generated field/base aggregates compose as elements. The v64 extension adds
source-destructor classes with represented active fields; v65 adds recursive
ownership-type graphs using finite back-edges.
The HIR producer and independent MIR derivation must agree on the entire
element recipe; missing, duplicate, mistyped, projected, or inactive child
descriptors are rejected. `tests/slow/memory/collection_cleanup_failure.gti` covers ordinary
and failure-path drops, sparse slots, nested/moved/empty collections, aggregate
elements, and inherited-base rollback. The v62 extension also tests explicit
pop, slot destruction, clear, and unchanged local invalid-slot reporting.

## Verifier records

Program v44/body v42 added exact proof-carrying safety discharges to instructions
and transformation records. At that stage a discharge named bounds, storage-state, or
arithmetic-overflow family plus the exact local defined-failure origin and
outcome; records retain all related MIR block, instruction, value, and place
identities used by independent replay. The storage-state family and its
initialized-slot proof are retired with the sparse engine; current supported
families are documented in [optimization](../optimization.md). Program v42 adds complete verified
effect summaries for functions,
constructors, destructors, and lambdas. Program v43/body v41 add scalar block
parameters, edge arguments, optimizer instruction tombstones, and edge-value
use provenance. Program/body v41/v40 added the verified range-iteration
inventory; its access and loan fields carry both read-only L-RANGE-01 plans and
mutable L-RANGE-02 parent/child plans without a further schema change. Program
v40 added ordered constructor-local type/value arguments to concrete MIR
constructor identities while body v39 was unchanged. Program/body v39 added
verified call-scoped loans for fresh read-only temporary arguments; v38 added
caller-expanded default-argument provenance to ordered call inputs and
explicit-argument counts to constructor initializers.

## Earlier lifetime scope

M-LIFE-01 supplies body-local temporary identity, lifetime start, transfer or
reparenting, active drop, and LIFO full-expression obligations. MIR v18 added
caller-owned ordinary-call parameter stages and an edge-initialized cleanup-
owning call-result shape. Subsequent slices cover the currently admitted
borrowed-state inputs, result and target places, operators, branches and
constructor publication through their exact verified contracts. A new input,
inline-publication or immovable-transport profile must extend those facts; the
original v18 scope is not a current list of missing whole operation families.

## MIR emission history

Every source executable body now reaches the general verified-MIR C++ emitter.
Functions, constructors, destructors, lambdas, class initializer bodies,
module initialization, and hosted startup all retain their exact MIR identity.
The emitter preflights the complete program before text generation, so an
unsupported body shape rejects the compilation instead of selecting an older
AST/HIR implementation.

The historical labels `scalar-leaf-v1`, `scalar-cfg-v1`,
`scalar-direct-call-v1`, `class-default-cleanup-v1`,
`owned-lifecycle-call-v1`, and `scalar-failure-callgraph-v1` describe the
incremental migration only. Current generated comments retain a small subset
of labels to make ABI forms and body identities observable in tests; they are
not separate executable authorities.

## Frozen template and debug emission

Body-template presentation substitutes the family label and indentation with
two append-only passes, in that order. It does not admit operations or consult
MIR/semantic state. This avoids repeatedly shifting a large cleanup body for
every indentation marker while preserving the established output bytes.

Body-text queries reuse instruction-ID and referenced-place indexes within the
existing representation scope for one immutable verified lowered program.
These indexes contain existing MIR records, not cached permission to emit an
operation. Copies, foreign bodies and unscoped mutation probes use direct
queries; nested consumers of a different snapshot cannot reuse the outer
indexes. Scoped/unscoped
plan comparisons pin byte-identical output and nested-snapshot isolation.

The C++ backend consumes only those lowered rows. Body/template planning emits
escaped standard `#line` directives around admitted source operations and
returns completed text to the formatting-only final writer. Every physical
line in a mapped multi-line expansion repeats its statement-start line;
standalone generated ownership/failure transport, cleanup, adapters, and
unmapped operations reset to `<gti-generated>` rather than inventing GTI source
lines.
Nested lambda and retained generic body plans consume the same owned metadata.
Native Clang/GCC debug information, not a GTI-specific DWARF writer, maps the
resulting machine instructions to those locations.

File-and-line breakpoints and source display are the supported outcome at
`-O0`. Native stepping uses these mappings but can still stop in generated
glue. Initializer-only expressions without recorded statement extents may
remain unmapped. Optimizations can fold, merge, inline, or remove statements.
Several instructions may share one line; columns, native frames,
local names/types, expression evaluation, generated prologue/cleanup stepping,
and GTI function-name breakpoints still reflect the C++ representation. There
is no promise that every source line is executable. Precise expression spans,
GTI-named variables/types, relocatable source paths, and synthetic-frame hiding
remain later slices; this metadata does not bypass MIR verification.

## Former LLVM campaign obligations

No baseline rewrite or equivalence between these effective configurations is
implied. `reconcile-host` validates one retained run; cross-platform campaign
reconciliation, original harness loading, native execution, cleanup and all
promotion/performance gates remain unresolved.

The remaining architecture obligations have explicit owners:

| Obligation | Producer / representation owner | Verification and next gate |
| --- | --- | --- |
| Native layout, private function ABI and failure-result transport | Sealed type/call/failure facts; LLVM target/layout/ABI session | Target/layout/signature and status-publication tests, O-LLVM-03/04. No LLVM facts in the lowered contract. |
| Exact emission roots for a partially supported program | Sealed program kind, declarations, bodies and generated dependencies; backend closure planner | Dormant-prelude, global-init, export, indirect/virtual/callback controls before omitting a body, O-LLVM-04. |
| Versioned host/runtime bindings | Exact runtime declarations plus C ABI implementations; runtime/LLVM binding owner | Link/signature/status/cleanup tests, O-LLVM-03/06/12/13. Existing C++ inline/template services need explicit native bindings. |
| Native C aggregate calling convention | Sealed native declarations/layouts; target ABI classifier | Bidirectional argument/result/callback oracles, O-LLVM-03/11. Field offsets alone are insufficient. |
| Complete virtual dispatch facts | Semantics/HIR/MIR publish exact bases, roots and targets; LLVM chooses representation | Dispatch-plan audit and verifier mutations, O-LLVM-10. Extend the upstream contract first if these facts prove insufficient. |
| Worker/TLS cleanup and atomic wait ABI | Verified task/storage/synchronization schedules; C runtime adapters | Source failure, attachment/drain, memory-order and cleanup matrices, O-LLVM-06/13. C++ unwinding must not cross generated LLVM frames. |

These are implementation prerequisites, not claims that runtime migration or
GTI executable emission is complete. O-LLVM-03 supplies the bounded session,
layout/signature and object machinery described above. The [archived LLVM campaign](../../plans/archive/implementation-sequence.md#llvm-production-backend-campaign) records historical gates.
