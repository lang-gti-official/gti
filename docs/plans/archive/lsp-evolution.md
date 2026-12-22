# LSP Evolution Plan

Status (reconciled 2026-10-28): delivered snapshot/query/project foundations
plus the remaining tooling goals below; this is a non-canonical completion
plan. Current behavior is documented in
[`docs/architecture/lsp.md`](../../architecture/lsp.md).

Operational prerequisites and the current tooling queue are maintained in
[`implementation-sequence.md`](implementation-sequence.md), including the
client-gated status of project indexing and process-isolated analysis.

GTI already retains immutable compiler snapshots, compiler-owned symbol
occurrences, semantic tokens, hover, completion, definition, references,
document highlights, document symbols, fail-closed function-local rename,
diagnostics, and diagnostic quick fixes. The next work should extend that
shared model instead of building feature-specific semantic systems.

## Cold edits before first verification (2026-12-12)

[Shared frontend work](https://github.com/lang-gti-official/rfcs/pull/18)
now reuses the opening analysis slot for a progressive client’s first
single-line edit and checks
exact local spelling repairs at declaration registration. No additional
graph is retained. The [LSP architecture](../../architecture/lsp.md) describes
when a completed diagnostic may be withdrawn.

On macOS arm64, compare Release parent `7b3ba024e` with this change on Glazier
`4d2061b`. Each sample starts a fresh server with Neovim's
`openFileDiagnostics` option and the normal debounce. Send a full-text edit
0, 50, 100 or 200 ms after opening, without waiting for diagnostics. Replace
`progress` with `progresz` in `mix` or `py` with `pyy` in `PlaneDepth.at`.
Wait for version 2's GTI-S2001 and semantic tokens, then correct the name.
Time each edit to its first matching diagnostic publication and separately
to its semantic tokens. Alternate build order within 12 paired runs per file.
No first version completed analysis. All 48 version 3 traces verified MIR.

| Median per file | Show (ms) | Clear (ms) | Tokens after repair (ms) | Peak RSS (MiB) | Settled RSS (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| transition.gti parent | 167.7 | 513.4 | 514.5 | 822.5 | 822.5 |
| transition.gti candidate | 117.5 | 83.1 | 508.3 | 818.4 | 818.4 |
| depth_order.gti parent | 132.5 | 263.4 | 264.1 | 419.4 | 419.4 |
| depth_order.gti candidate | 89.3 | 62.8 | 312.7 | 399.2 | 399.2 |

Peak RSS comes from `wait4` and settled RSS from `ps` 800 ms after the last
token response. The largest peaks were 844.2 MiB before and 841.2 MiB after.
Post-repair tokens took 49 ms longer at the median on `depth_order.gti`.
At 50 and 100 ms, the candidate began the repair before the preamble
was ready, while the parent could reuse it. The earlier diagnostic
publication does not imply earlier completion of whole-program checks.

These are process-cold edits with ordinary filesystem caching. Whole-program
checks still run. The faster clearing times apply to confirmed local spelling
repairs and make no claim about arbitrary type errors or cold opens.

## Near-Term Priorities

### Reusing verified bodies across open roots — implemented

The [shared frontend proposal](https://github.com/lang-gti-official/rfcs/pull/18)
targets time to publish and clear diagnostics. The LSP now selects the body
checker from the edited root's retained snapshot. The regression
`tests/lsp/diagnostics/retained_body.jsonl` waits for both documents to finish
analysis before editing the first, waits for the complete error result, then
requires a distinct repair to clear during body checking and pass full MIR.

For an editor measurement, open Glazier `4d2061b` modules
`src/transition.gti` and `src/depth_order.gti`. Alternate edits in `mix`
and `PlaneDepth.at`, introducing an unresolved name and repairing the
return expression. Measure each change to the first matching versioned
diagnostics and wait for semantic tokens before the next edit. Report the
full request time separately. Cold opens, evicted snapshots and roots that
have never verified still depend on whole-document analysis.

On macOS arm64, Release builds of `7b3ba024e` (A) and this change (B)
ran in ABBAAB order with default settings. Each process handled eight error
and repair pairs, alternating modules. Each build had 24 samples per event.
Times in milliseconds include the client round trip.

| Event | A median | B median | A p95 | B p95 |
| --- | ---: | ---: | ---: | ---: |
| Show GTI-S2001 | 241.1 | 4.9 | 601.7 | 6.9 |
| Clear the error | 350.2 | 5.7 | 377.7 | 9.3 |
| Tokens after the error | 242.2 | 81.3 | 602.8 | 447.6 |
| Tokens after repair | 350.9 | 203.1 | 378.7 | 215.1 |

Token times start at the same edit and include waiting for diagnostics.
The foreground result can arrive while full checking continues.

### Declaration and statement snippets — implemented

Compiler-owned completion templates now cover class/struct skeletons, generic
classes, interfaces, scoped enums, namespaces, aliases, functions, owner-named
constructors/destructors, read-only/mutable methods, fields and common statements.
The parser owns their placement context, and normal semantic completion remains
the authority for symbols. LSP-capable snippet clients receive linked placeholders
and tab stops; clients without that capability retain plain symbol completion.
The focused compiler and protocol gates compile expanded catalog templates and
check recovery, cache reuse, UTF-16 edits and lifecycle behavior. There is no new
language feature or project index. See the canonical LSP architecture contract.

### General missing-include actions — implemented

Project, direct-dependency and standard-library declarations now share compiler
discovery and speculative frontend validation. The fixed standard-type header
table is removed. Current scope, snapshot invalidation and conservative limits
are recorded in the canonical LSP architecture document. This does not provide
workspace-wide references/rename or a persistent project index.

### 0. Isolate protocol publication — implemented; shared-cache fault safety remains

`runIsolatedAnalysis` now guards only analysis and snapshot construction. It
catches all C++ exceptions inside the callback and returns them as
`GuardedAnalysis` state, so none crosses an LLVM frame. `stateMutex` is not held
by that guarded callback, so a stack restore there cannot strand the protocol
publication lock.
`publishAnalysis` performs generation checks, diagnostic publication, request
rejection, and protocol-state mutation outside the crash-recovery context.
`lsp_protocol` covers ordinary failed-input recovery with
`test_worker_survives_failed_analysis`, which drives repeated failing analyses
through the worker and then requires ordinary analysis and a semantic request
to still succeed.

The long-lived frontend workers also reserve 8 MiB stacks through
`llvm::thread`. This lets the compiler's 64-level parser budget publish
`GTI-P0005` before Darwin's smaller default secondary-thread stack is
exhausted, including completion's independent frontend analysis. The protocol
regression then edits and formats the same document, proving that the
analysis and completion workers and shared state remain usable.

The 2026-10-11 source audit found that guarded analysis still calls the shared
frontend cache, whose lookup/store operations own a mutex. Recovery from a
signal during those operations can skip unlocking or leave an incomplete cache
update. The existing missing-include and depth-limit tests do not establish
signal-fault safety. The current boundary is best-effort, not generally
state-safe, and in-process recovery also cannot undo heap damage.

The next recovery slice must choose a lock/state-safe cache seam or worker
process isolation before promising continued operation after a compiler fault.
Acceptance needs isolated fault-injection cases at cache access/update and
ordinary analysis, proving no stranded worker/lock, no partial snapshot
publication, stale-request rejection and subsequent healthy queries. Measure
latency/memory impact against current parsed-unit reuse; process isolation is
not permission to duplicate semantics or discard cache identity contracts.
Do not broaden the guard around protocol or additional stateful work.

### 1. Retain documentation comments and declaration extents - hover, completion, and signature help implemented

The lexer now normalizes contiguous `///` blocks as leading trivia, the parser
transfers them onto declarations, and semantic analysis attaches the Markdown
to exact compiler symbols. Hover consumes that value for declarations and
resolved uses, including selected calls/constructors, included source, and
dirty dependency overlays. Completion candidates and signature help now
publish the same symbol-attached value: each function overload resolves its
own declaration symbol rather than the shared overload-set scope entry, and
the protocol adapter follows the client's declared `documentationFormat`
exactly as hover follows `contentFormat`.

Compiler-generated API documentation now consumes the same symbol-attached
value through `DocumentationIndex`; its JSON/Markdown projection is delivered.
Broader documentation coverage remains library/content work, not a second
comment parser or documentation store. See
[the documentation architecture](../../architecture/reference-documentation.md).

Statement-level declaration extents are implemented: the parser stamps every
statement funnel result with its first-through-last-token span, and document
symbols consume them. Exact name ranges stay distinct from full extents.
Expression-level extents remain future work gated on a concrete feature.

### 2. Complete compiler-owned semantic queries

Current-snapshot references by `SymbolId` and occurrence role, document
highlights over the same query, and fail-closed rename (function-local
identities, lambda-capture closure, reserved-name and visibility-collision
validation, source-verified edits) are implemented in `LanguageQueries`.

Concrete generic-instance diagnostics are now published by stopping editor
frontend snapshots after HIR. This deliberately reuses canonical instance
discovery and reanalysis rather than reproducing it in the protocol layer;
failure metadata and MIR remain skipped.

Still extend `LanguageQueries` and `SemanticDatabase` rather than adding LSP
tables:

- preferred declaration/definition and overload-set queries;
- rename beyond function-local scope once reverse-dependency coverage exists
  (a project index or workspace-wide analysis), keeping the fail-closed rule;
- source-unit/default-library/internal visibility as semantic properties.

References and rename must fail closed when identity or coverage is incomplete.

### 3. Make repeated frontend analysis measurable and reusable - implemented

[RFC 0017 stage 4](https://github.com/lang-gti-official/rfcs/pull/18) covers
closed integer returns. The application body reuse regressions compare
fresh body counts, diagnostics and occurrences across a sibling error,
undo and another repair. The protocol fixture checks publication and a
shifted definition. Measuring end-to-end latency on larger projects and
proving dependencies for call-bearing bodies remain open.

The end-to-end `scripts/lsp_benchmark.py` workload now measures cold diagnostics,
root-only edit diagnostics, dirty dependency/dependant analysis, semantic
tokens, hover, completion, cancellation, and superseded generations. Its
opt-in frontend trace records exact load, lex, parse, semantic-analysis, and
cache-hit unit lists, phase times, and bounded-cache occupancy. Schema 2 also
asserts that a root-only edit reuses unchanged dependencies and the prelude,
that dirty dependency invalidation remains scoped, and that the configured
memory limits hold.

The measured implementation reuses exact-content lexical rows and immutable
parsed statement trees through a 256-row/64-MiB LRU. Source generation and
digest, post-directive token identity, transitive dependency generations and
content identities, target data layout, configuration flags, and completion
context participate in identity; dirty lexical overlays compare exact bytes.
Semantic models, symbol IDs, HIR, and other snapshot-local records are always
rebuilt.

On the reference arm64 macOS machine and identical RelWithDebInfo/16-dependency
configuration, the final campaign alternated baseline/current binaries for 30
measured pairs after 5 warmup pairs. Repeated edit-to-diagnostics fell from
5.140 ms to 3.132 ms, a 39.1% reduction. Cold open fell from 5.886 ms to
4.478 ms, a 23.9% improvement rather than a regression.

| Interaction | Baseline median | Current median | Reduction |
| --- | ---: | ---: | ---: |
| cold diagnostics | 5.886 ms | 4.478 ms | 23.9% |
| repeated-edit diagnostics | 5.140 ms | 3.132 ms | 39.1% |
| semantic tokens | 0.148 ms | 0.163 ms | -10.3% |
| hover | 0.065 ms | 0.071 ms | -9.1% |
| completion | 4.647 ms | 2.565 ms | 44.8% |
| dirty-dependency diagnostics | 8.085 ms | 4.504 ms | 44.3% |
| cancellation | 4.493 ms | 2.526 ms | 43.8% |
| superseded diagnostics | 9.698 ms | 5.410 ms | 44.2% |

Semantic tokens and hover operate on the already-published immutable snapshot;
their measured increases were 0.015 ms and 0.006 ms respectively and both
remain below 0.2 ms. The root-only trace lexed and parsed one root while
reusing all 16 dependencies and the prelude. A dirty dependency loaded, lexed,
and parsed that unit; its dependant reused every lexical row, reparsed the root,
and did not reparse the prelude or 15 unrelated dependencies. Maximum observed
cache occupancy was 51 rows and 4.7 MB estimated against the 256-row/64-MiB
policy. The dominant remaining repeated-edit work is whole-program semantic
analysis, followed by HIR; the evidence did not justify a project index,
PCH/preamble, background shards, or per-file workers. The benchmark's
synthetic project loads no standard library, so it understates real editing
cost by two orders of magnitude; see "Per-Keystroke Analysis Cost" below.

### 4. Extract document/snapshot service boundaries - frontend seam implemented

`LanguageServer` currently combines protocol, document overlays, scheduling,
diagnostics, formatting, and feature handlers. Exact frontend cache ownership,
source generations, learned digests, worker capture, and stale identity
publication now live behind the independently tested `FrontendSnapshotState`.
This is the ownership seam required by the measured reuse work.

Keep extracting open-source versions, dependency scheduling, immutable result
publication, and request freshness only when a concrete feature or testability
problem warrants it. Preserve the existing worker model during that
extraction.

### 5. Consume resolved project configuration - implemented for selected-profile host analysis

Driver-owned `ProjectFacts` subsume the earlier bounded nearest-manifest
integration for `[build].defines` and the default profile's execution model.
The managed-thread tooling gate proves that a concurrent default-profile
project receives valid diagnostics, hover, definition, completion, and
semantic tokens without exposing its private capability surface. Standalone
analysis still accepts the same explicit execution-profile selection as direct
compilation. The immutable analysis configuration owns capability derivation;
the protocol adapter does not duplicate it.

The LSP now consumes the driver's read-only `ProjectFacts` for the package
containing each entry document. Analysis and completion receive the same
default/explicitly selected profile configuration and exact dependency source-root graph as
project compilation. Resolution never builds or fetches; locked-Git failures
remain structured driver diagnostics; standalone files retain their prior
defaults; and canonical dirty source overlays remain authoritative across the
resolved graph. Manifest and lockfile watcher events invalidate every open
snapshot.

Named profile selection is implemented through initialization options and
`settings.gti.profile`, with generation-bound analysis/completion, token refresh,
dirty overlay preservation, malformed-setting rejection and unknown-profile
diagnostics. The bundled Neovim plugin exposes `:GTIProfile` and supplies
theme-safe, high-priority inactive-code styling.

Explicit client selection of a different workspace package, target,
or cross target remains a future client-configuration
contract rather than part of this row.

## Project Index Boundary

Add a `ProjectSymbolIndex` only when unopened-file completion, cross-file
definition/references, or project rename demonstrates the need. Records must be
independent of AST lifetime and use a deliberately designed durable identity.
Fresh open-document facts override possibly stale index data.

A first implementation can be an in-memory index of successfully analyzed
files. Do not begin with background shards, remote indexes, persistent caches,
or distributed infrastructure.

## Incomplete Source

The cross-phase [diagnostic-quality campaign](diagnostic-quality.md) owns
producer evidence, causal recovery, repair applicability and explanation
acceptance (Q-DIAG-02 through Q-DIAG-08). This plan owns editor scheduling and
snapshot/protocol integration; it must not create a second semantic diagnostic
engine. Existing explanation and repair support remains the baseline.

Continue parser recovery and completion-marker analysis. Represent unknown/error
facts honestly. Do not use an AST with changed source offsets, and do not grow a
second declaration parser in semantic-token or completion handlers. Bounded
lexical fallbacks are acceptable only when clearly less authoritative.

## Per-Keystroke Analysis Cost

Status: measured 2026-10-13; editor-scoped HIR, the background raw-pointer
audit, demand-driven trusted-body analysis (single analysis per edit),
cross-snapshot reuse of library-only concrete instance analyses, the omission
of library-only instance bodies from editor HIR and the trusted prefix
preamble (registration and library bodies analysed once per include graph)
are implemented. The eight-include file meets the exit measure (see
"Measured After The Preamble"). This is the
compiler-side half of editor responsiveness. The protocol-side half (edit-time
publication, adaptive debounce, refresh policy) is implemented and described
in the architecture document.

### Later Delivered Latency Work (0.480.2–0.486.1)

Edit-time cancellation and shorter adaptive debounce, include-graph reuse of
library-only concept proofs and initializer/storage effects, and request-local
staged constant-call memoization are implemented. The semantic instance-reuse,
frontend preamble and constexpr request caches preserve their existing
identity, invalidation, diagnostic and budget contracts. These later changes
supersede the old benchmark's ranking of remaining work; they do not supply a
durable workspace index or generally fault-safe shared-cache recovery.
See the architecture's current snapshot/reuse contract and the 0.480.2–0.480.5
changelog entries. Measurements below retain their own exact versions; measure
current source before scheduling another latency slice.

The reconciled 0.486.1 source-unit replay change additionally reuses processed
tokens for unchanged configuration-independent source units and avoids a
redundant whole-program reload during include suggestions. Its frontend
cache/source-unit fixtures preserve overlay and configuration invalidation.
This is delivered latency work, with the measured limits in the changelog
and frontend architecture; it does not add cross-project semantic reuse.

### Measured Baseline Before Scope Reduction

Release `gti_lsp` on arm64 macOS, driven by a client-like message flow (open,
`didChange`, tokens and hover requests) with `GTI_LSP_FRONTEND_TRACE`. Every
edit in that baseline re-ran semantic analysis and HIR for every loaded unit;
the parse cache removed parsing from the picture but nothing else. These
figures establish the motivation, not current per-edit timings after step 1.

| Workload | Units analysed per edit | Per-edit frontend time |
| --- | ---: | ---: |
| `001-basics.gti`, no includes | 2 | 4 ms |
| `transit-planner` file, one `<std/cstdio>` include | 11-14 | 190-290 ms |
| `089-library-workflow.gti`, eight standard-library includes | 21 | 580 ms |

Phase breakdown for the eight-include file (one edit, parse fully cached):

| Phase | Time |
| --- | ---: |
| Compiler-trusted (standard-library) function bodies | 247 ms |
| HIR lowering | 250 ms |
| Declaration registration, all units | 37 ms |
| Semantic finalization | 20 ms |
| Application (user-file) function bodies | 9 ms |

About ninety percent of each keystroke re-analyses and re-lowers library
bodies whose text did not change. The reference benchmark did not show this
because its synthetic project loads no standard library.

### Recommendation

Keep the LSP a consumer of `FrontendOptions`. Each step below is a compiler
change that `gti check` can also benefit from, measured with the same message
flow before and after, and none adds a second semantic path in the protocol
layer.

1. **Editor-scoped HIR — implemented in 0.397.4.**
   `FrontendOptions::lowerEntryUnitOnly` seeds the program roots and the
   entry unit's declarations and lowers only what they reach; the LSP sets
   it. Measured: HIR 250 ms to 155 ms on the eight-include file (it reaches
   much of what it includes) and 45 ms to 5 ms per transit-planner file.
   Diagnostics inside library bodies that the open file instantiates are
   still produced because those instances are reached.

   Artifact builds gained a different trusted-library HIR scope in 0.399.3
   (`lowerLibraryReachableOnly`, commit `514b7554`): application/package units
   are lowered completely and unreached compiler-trusted HIR declarations are
   skipped. This is delivered compiler work, not a remaining editor-scope
   task. Neither option makes trusted semantic body analysis lazy; `gti check`
   retains complete lowering.

   The same measurement found a far larger cost next to it: with
   `raw-pointer-audit = "warn"` in the project profile, one analysis of the
   eight-include file took 41 s (trusted bodies 19 s, HIR 17 s). The audit is
   now never part of edit-path analysis; it runs as a background audit of a
   settled generation (see the architecture document), so the figures above
   are the edit-path cost in every project.
2. **Lazy trusted-body analysis.** Determine which facts a caller's analysis
   takes from a callee's body (borrow summaries and inferred borrow origins,
   failure and effect results, lifecycle facts) and analyse a compiler-trusted
   body only when a caller demands one of them, memoising the result for the
   snapshot. Bodies no application code reaches are then never analysed in
   the editor. This removes most of the 247 ms and is a clean generalisation
   of the existing on-demand borrow-summary candidate inspection.
   Precondition, now met: body analysis publishes inferred facts onto
   callable declarations that callers consume, so those facts had to be
   independent of the order in which bodies are analysed. They were not: a
   generic callee returning a moved parameter was rejected (`GTI-S2045`) when
   declared after its caller. The fact is now demanded through
   `ensureBodyAnalyzed`, which advances the resumable lexical pass to the
   callee (see "Body Order And Demand" in
   [semantic-analysis.md](../../architecture/semantic-analysis.md)). The
   mechanical gate exists as the `body_analysis_order` test: the complete pass
   and the `Deferred` test mode (trusted bodies after application bodies, in
   reverse order) must produce identical diagnostics over the examples and
   standard-library tests. Implemented in 0.411.0 using the deferred
   `codex/lsp-lazy-bodies` checkpoint as the starting point. Snapshots and
   completion now use reachable trusted bodies. Artifact builds use the
   same bounded policy, revising the earlier editor-only restriction; full
   checks and artifact raw-pointer audits remain complete. See ADR 024.

   As first delivered, a primary body that only concrete generic discovery
   selected made HIR request it, and the frontend discarded the semantic
   visitor and HIR and repeated the whole analysis with the body required.
   The eight-include file needed that on every edit (two repetitions, three
   registrations, three body passes and three HIR lowerings), so per-edit
   time doubled to about 1,180 ms although 78 percent of library bodies were
   skipped. Since 0.413.2 the semantic visitor completes such a body during
   HIR lowering (late demand): it analyses it in the base model through the
   deferred-body drain, finalizes exactly that batch, and re-runs any concrete
   instance that consulted it. The repeated analysis remains as a bounded
   fallback for the cases late demand refuses (an error in the late body, a
   body an initializer's effect closure consulted, raw-pointer audits). Every
   edit of both measured workloads now runs one analysis; see "Body Order And
   Demand" in [semantic-analysis.md](../../architecture/semantic-analysis.md).
3. **Unit-local semantic reuse** (the true preamble analogue) only if 1 and 2
   leave the eight-include file above about 100 ms per edit. Trusted units'
   registration and body facts would be cached per unit, keyed by the unit's
   content digest and its dependency digests, with identities that survive
   across snapshots. This is the largest change because `SemanticModel`
   identities are snapshot-local today.

   *Trusted prefix preamble — implemented in 0.423.0.* Instead of per-unit
   caching with relocatable identities, the prefix of compiler-trusted units
   is analysed once as a program of its own and every later snapshot resumes
   from a copy of that analyzer state, so prefix identities are the same in
   every snapshot by construction. Library bodies are analysed completely in
   the preamble but held back and reported only when reached, which keeps
   the bounded-analysis contract (see "Trusted Prefix Preamble" in
   [semantic-analysis.md](../../architecture/semantic-analysis.md)). Per-unit
   caching would only matter for include graphs whose trusted units follow
   an application unit, which the prefix does not cover.

   *Concrete instance reuse — implemented in 0.420.0.* After late demand,
   HIR's concrete instance reanalysis was the largest per-edit phase, and
   most of it re-derived library instances whose arguments name only library
   types. The LSP now owns an `InstanceAnalysisCache` beside its parse cache;
   bounded analysis reuses such instance deltas when the trusted units'
   syntax, the analysis configuration and the trusted registration identities
   are unchanged, after validating each delta's journaled body-local
   identities, consulted functions and identity range (see "Instance Reuse
   Across Snapshots" in
   [semantic-analysis.md](../../architecture/semantic-analysis.md)). The same
   measurement found the editor parse cache too small for the eight-include
   graph: every edit reloaded, re-lexed and re-parsed the library and so
   presented fresh syntax identities. The editor now uses a 512 MiB estimate
   bound. Registration (about 45 ms) and primary body analysis (about 150 ms)
   are the remaining per-edit semantic work; reusing them needs identities
   that survive across snapshots, which remains the larger part of this
   step.
4. **Completion scope.** Completion still runs its own frontend analysis per
   request, now with the same trusted-body scope reduction. Consider answering from
   the root's current snapshot when the completion marker does not change
   the visible declarations.

### Measured After Late Demand

Same message-flow probe, Release `gti_lsp`, arm64 macOS, 2026-10-12; steady
edits (parse fully cached), milliseconds per edit:

| Build | 089 total | semantic | registration | trusted bodies | HIR | repeated analyses |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| before demand-driven bodies (`2f4f50ae`) | 605 | 355 | 42 | 270 | 205 | n/a |
| demand with repeated analysis (0.412.0) | 1,180 | 540 | 117 | 140 | 570 | 2 |
| late demand (0.413.2) | 440 | 195 | 41 | 57 | 200 | 0 |

With late demand the 089 edit analyses 284 of 1,250 deferred library bodies,
12 of them late (about 10 ms including their finalization). The
`transit-planner` `network.gti` edit never needed a repeated analysis and is
unchanged at 105-125 ms (about 200 ms before demand-driven bodies). What
remains on the eight-include file is one analysis: registration of every
loaded unit (about 40 ms), the lexical body pass with eagerly analysed library
constructors, destructors, virtual and constant definitions plus application
bodies (about 75 ms), demanded library bodies (about 57 ms), finalization
(8 ms) and entry-unit HIR, whose concrete instance analyses cost about 200 ms
for 478 function instances. Reaching the exit measure needs step 3 or a
cheaper concrete-instance analysis; neither is a demand problem.

### Measured After Instance Reuse

Same message-flow probe, Release `gti_lsp`, arm64 macOS, 2026-10-13, two
alternating rounds per build on a loaded host (load average about 11);
steady edits, milliseconds per edit:

| Phase | before (0.418.0) | after (0.420.0) |
| --- | ---: | ---: |
| 089 total | 470 | 298 |
| source load / lex / parse | 27 / 12 / 12 | 15 / 0.2 / 0.2 |
| semantic (registration 44, bodies 150, finalization 9, late demand 12) | 213 | 218 |
| HIR | 215 | 61 |
| └ reuse lookup, validation and copy | n/a | 6 |
| `network.gti` (transit-planner) total | 115-142 | 96-103 |

Each steady 089 edit reuses 590 instance analyses (function, constructor,
destructor and field-initializer instances) with no misses or rejections;
75 instances of the file's own types stay ineligible and are analysed every
time. The first analysis stores 590 entries (511 distinct keys, about 9 MB
estimated). `network.gti` reuses 29. Peak server memory over the probe rose
from about 355 MB to 440 MB, mostly the retained parsed library. Diagnostics
for both files remain identical to `gti check`.

### Measured After Library-Only Body Omission

Same message-flow probe, Release `gti_lsp`, arm64 macOS, 2026-10-13; steady
edits, milliseconds per edit. The first two rows compare the omission build
against the same main before instance reuse; the last row is the reconciled
build with both:

| Build | 089 total | semantic | late demand | HIR |
| --- | ---: | ---: | ---: | ---: |
| entry-unit HIR, every reached body lowered | 450 | 195 | 10 (12 bodies) | 205 |
| library-only bodies omitted | 300 | 193 | 4 (5 bodies) | 56 |
| instance reuse and omission (0.421.0) | 250 | 200 | 4 (5 bodies) | 30 |

Each steady 089 edit omits 123 library-only function, constructor and
destructor bodies; the instances only those bodies would have requested are
never discovered, so HIR analyses and lowers the file's own instances and the
library instances the file requests directly. Semantic time is unchanged:
registration (about 40 ms), eager library constructors, destructors, virtual
and constant definitions plus application bodies (about 85 ms), demanded
library bodies (about 52 ms) and finalization (8 ms) remain, and are now two
thirds of the edit. With instance reuse, the omitted bodies also leave fewer instances to reuse
(132 reused instance analyses per edit instead of 590, a 1.4 MB cache
instead of 9 MB).

### Measured After The Preamble

Same message-flow probe, Release `gti_lsp`, arm64 macOS, 2026-10-13; steady
edits, milliseconds per edit, with instance reuse and body omission:

| Build | 089 total | load | semantic | HIR |
| --- | ---: | ---: | ---: | ---: |
| instance reuse and omission (0.421.0) | 250 | 15 | 200 | 30 |
| trusted prefix preamble (0.423.0) | 78 | 8 | 31 | 28 |

The preamble of 089's eight includes is built once in about 360 ms (its
1,254 held-back bodies included). Each later edit adopts it in about 17 ms
(the copy of the analyzer state), registers the file's own declarations in
under 2 ms, analyses its bodies in about 11 ms, reaches 180 held-back bodies
and finalizes in under 1 ms. Syntax the preamble synthesized (generated
constructors, `constexpr for` expansions, expression aliases, field
initializer anchors) is the same object in every resumed snapshot, so the
instance-reuse journal treats it as stable and every one of the 132 reusable
instance analyses is reused. The exit measure is met; the adoption copy is
the largest remaining semantic cost.

Exit measure: the eight-include file under 100 ms per edit with the probe,
semantic diagnostics for the open file identical to `gti check` on its
project, and the frontend trace measuring omitted library bodies (constant
definitions, virtual methods and lifecycle bodies remain conservative/eager).
Record the campaign in `implementation-sequence.md`
before starting; it touches semantic analysis and HIR ownership, so the
compiler-architecture review applies.

### Completion reuse and cancellation — delivered repair

Release builds on arm64 macOS, 2026-11-02, with the same saved three-file
statistics project and vector/numeric standard-library imports. The source-equivalent
parent and repaired server received the same open, repeated completion, obsolete
completion cancellation, repair and three real body-edit messages. Reply times
were observed independently, so waiting for a cancelled completion did not hide
an earlier diagnostic publication.

| Operation | Parent | Repaired |
| --- | ---: | ---: |
| Cold open | 1,601 ms | 1,584 ms |
| Two repeated completions | 796 / 794 ms | 80 / 67 ms |
| Cancel active obsolete completion | 749 ms | 13 ms |
| Corrected diagnostic publication | 238 ms | 226 ms |
| Three warm edits | 224 / 157 / 157 ms | 222 / 145 / 141 ms |
| Peak server resident memory during the probe | 1,053 MB | 939 MB |

These are single-run observations, not cross-platform latency guarantees.
The dominant gain is completion's adoption of the compatible trusted preamble;
cancellation now reaches both ordinary and cold-prefix semantic work. The
`lsp_completion_work` regression checks reuse counters, active cancellation,
supersession, close/reopen, changed and newly opened import dependencies, and
diagnostic repair without a machine-speed threshold. A separate open-main then
open-library probe reduces the second file's lex/parse work from 25 units to one
and estimated syntax-cache storage from 162 MB to 81 MB. Discovery itself was
only a few milliseconds, so this repair adds no project-discovery cache.

## Deferred clangd Complexity

Preambles/PCH, compile-command borrowing, macro expansion locations, per-file
workers, retained semantic-AST LRUs and remote indexes are not default GTI
requirements. The implemented bounded lexical/parsed-unit LRU already has
memory accounting; it does not retain a semantic snapshot. Broader cache or
index machinery needs an identified GTI latency/coverage problem and an
identity/invalidation contract. clangd's update debounce was adopted in 0.397.3 after the
measurement above showed per-keystroke whole-program re-analysis; it is
described in the architecture document.

## Acceptance Checks For Every Feature

1. The semantic fact comes from the compiler frontend.
2. The result is tied to the exact source generation and UTF-16 conversion is
   protocol-only.
3. Another feature can reuse the compiler query where appropriate.
4. Broken source produces a safe partial/no result rather than a confident
   guess.
5. Dependency overlays and stale results are tested.
6. Protocol handlers contain no independent GTI lookup or overload logic.

The clangd reference map and evidence that informed this direction were
previously embedded in the retired `gti-lsp-architecture` skill. For deeper
research, start with clangd's `ClangdLSPServer`, `ClangdServer`, `TUScheduler`,
`ASTWorker`, `ParsedAST`, `FileIndex`, `BackgroundIndex`, `Hover.cpp`,
`CodeComplete.cpp`, `FindTarget.cpp`, and semantic-highlighting implementation.
