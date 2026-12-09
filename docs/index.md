# GTI Documentation Map

Canonical GTI knowledge lives here. Source code and tests remain authoritative
for the current implementation when a document is stale or ambiguous.

Canonical source, PRs, issues and CI are on
[GitHub](https://github.com/lang-gti-official/gti), where toolchain releases
are moving too; the reference website and the `gti add` package registry stay
on Gitea. Historical hosting statements do not override the current
[agent workflow](architecture/agent-workflow.md). Issue and PR numbers cited
before 2026-10-29 are Gitea numbers; the
[issue map](plans/archive/gitea-issue-map.md) gives each migrated issue's
GitHub number.

GTI is an independent systems language with strong C++ syntax familiarity,
excellent safety as a design goal, and source-defined public library policy over
general language facilities. The reference C++ backend implements GTI semantics;
it does not define them. [ADR 012](decisions/012-outcome-first-systems-readiness.md)
records this direction and the goal-oriented planning policy.

Runtime performance is a first-class design and delivery requirement.
[ADR 012's performance revision](decisions/012-outcome-first-systems-readiness.md#runtime-performance-requirement-2026-10-09)
removes benchmark-first permission gates for optimization architecture work;
measurement still validates results and performance acceptance.

Read historical decisions and bounded implementation slices in their original
scope. Their assumptions may need explicit revision as the language grows;
neither an old restriction nor a current backend limitation automatically defines
the future language. Plans name goals, prerequisites and acceptance evidence,
while canonical language documents continue to describe actual support.

## Feature Proposals

- [GTI RFC repository](https://github.com/lang-gti-official/rfcs) — new feature
  designs, proposal PRs, decision records, and a generated RFC catalog.
- [Planning workflow](architecture/agent-workflow.md#feature-proposals-and-planning)
  and [plan-feature skill](../.codex/skills/plan-feature/SKILL.md) — requests to
  plan new features produce draft RFCs and draft proposal PRs by default;
  discussion-only and local-only requests remain unpublished. Acceptance and
  implementation are separate decisions.

## Compiler Architecture

- [Overview](architecture/overview.md) — pipeline, ownership boundaries, and
  current transition points.
- [Frontend](architecture/frontend.md) — source graph, lexing, parsing, AST
  ownership, recovery, and `FrontendResult` lifecycle.
- [Semantic analysis](architecture/semantic-analysis.md) — name/type
  resolution, semantic side tables, symbols, tooling records, and concrete
  generic reanalysis.
- [HIR](architecture/hir.md) — concrete instance discovery and executable typed
  values.
- [MIR](architecture/mir.md) — control-flow graphs, values, places, ownership
  effects, cleanup, and verification.
- [Optimization](architecture/optimization.md) — verified local MIR passes,
  reusable dataflow/SCCP, bounded loop and alias facts, stable proof replay,
  per-instance effects, and optimizer observability.
- [Backend](architecture/backend.md) — the sealed `LoweredProgram` consumer
  contract, bug-fix-only C++ comparison backend, primary-development native LLVM
  backend with bounded current coverage, and native
  artifact handoff; [LLVM coverage/admission](architecture/backend.md#llvm-coverage-and-admission)
  records complete vocabulary ownership and the current conservative body inventory;
  [LLVM target/layout/ABI](architecture/backend.md#llvm-target-layout-and-execution-abi)
  describes the native session and object-emission infrastructure;
  [LLVM scalar execution](architecture/backend.md#llvm-scalar-execution)
  records the admitted native program profile and defined-failure transport.
  Later sections cover classes, ownership, callables, dispatch, native/runtime
  services and coverage receipts; macOS arm64 default promotion does not close
  the remaining production/platform campaign.
- [Diagnostics](architecture/diagnostics.md) — structured diagnostics, spans,
  fix-its, recovery, and test expectations.
- [Standard library and runtime](architecture/standard-library-and-runtime.md)
  — ordinary GTI policy, compiler-private capabilities, C ABI, and host code;
  the [operation ownership ledger](architecture/standard-library-and-runtime.md#operation-ownership-ledger)
  separates implemented source policy, migration candidates, compiler facts,
  native services and algorithms delegated by choice.
- [Build and driver](architecture/build-and-driver.md) — direct/project
  orchestration, workspaces/local package graphs, verified whole-program
  caching, and the
  `gti_compiler`/`gti_driver` boundary.
- [LSP](architecture/lsp.md) — immutable frontend snapshots, compiler-owned
  queries, document state, and protocol separation.
- [Formatting](architecture/formatting.md) — current formatter contract and
  syntax-tooling boundary.
- [Reference documentation](architecture/reference-documentation.md) —
  compiler-owned API projection and the standalone
  [organisation reference website](https://git.internal.howetotech.dev/gti-lang/gti-reference),
  which owns authored MDX, examples, validation, and deployment.
- [Verification](architecture/verification.md) — test ownership, broad checks,
  and the optional local language audit. How to write a test is
  [Writing Tests](../AGENTS.md#writing-tests) in `AGENTS.md`.

## Language

- [Language index](language/index.md) — status, authority, reading order, and
  specification maintenance.
- [Scope and conformance](language/scope-and-conformance.md),
  [lexical and syntax rules](language/lexical-and-syntax.md), and
  [programs and targets](language/programs-and-targets.md) — source contract,
  compilation units, entry points, target selection, and configuration.
- [Grammar](language/grammar.ebnf) — implemented source grammar with focused
  semantic notes.
- [Static semantics](language/static-semantics.md) and
  [execution semantics](language/execution.md) — high-level current rules and
  explicit specification gaps.
- [Ownership and lifetimes](language/ownership-and-lifetimes.md),
  [raw pointers](language/raw-pointers.md), and
  [native C interoperation](language/native-c-interop.md) — ownership, unsafe,
  ABI, and lifetime contracts.
- [Concepts](language/concepts.md), [ranges](language/ranges.md),
  [expected values](language/expected.md),
  [concurrency](language/concurrency.md), and
  [async functions and await](language/async.md) — focused feature contracts.
- [I/O](language/io.md), [text and binary encoding](language/encoding.md),
  [filesystem operations](language/filesystem.md),
  [clocks and durations](language/chrono.md),
  [child processes](language/process.md),
  [environment access](language/process.md#environment-observation), [TCP](language/tcp.md),
  [HTTP/HTTPS](language/http.md), [JSON](language/json.md),
  [regular expressions](language/regex.md), and
  [standard library](language/standard-library.md) — current library-facing
  semantics and boundaries.

## Decisions

- [001: Frontend semantic authority](decisions/001-frontend-semantic-authority.md)
- [002: Source units and includes](decisions/002-source-units-and-includes.md)
- [003: Exact overload resolution](decisions/003-exact-overload-resolution.md)
- [004: Standard-library/runtime boundary](decisions/004-standard-library-runtime-boundary.md)
- [005: LSP compiler-semantic authority](decisions/005-lsp-compiler-semantics.md)
- [006: LLVM support-library adoption](decisions/006-llvm-support-adoption.md)
- [007: Defined runtime failure](decisions/007-defined-runtime-failure.md)
- [008: Safe concurrency memory model](decisions/008-safe-concurrency-memory-model.md)
- [009: Bounded `requires` contracts](decisions/009-bounded-requires-contracts.md)
- [010: Deterministic evaluation and full expressions](decisions/010-deterministic-evaluation-and-full-expressions.md)
- [011: Language compatibility and editions](decisions/011-language-compatibility-and-editions.md)
- [012: Outcome-first systems readiness](decisions/012-outcome-first-systems-readiness.md)
  — prioritizes coherent user capabilities and defines 1.0 as a soft,
  revisable full-systems-readiness goal rather than a scheduling cutoff.
- [013: Bounded native C records](decisions/013-bounded-native-c-records.md)
  — defines the passive `[[c_abi]]` record family, compiler-owned layout,
  by-value/pointer passage, ownership exclusions, and the follow-on
  pointer-only `[[c_opaque]]` identity used by C/C++ adapters.
- [014: Native unions and payload enums](decisions/014-native-unions-and-payload-enums.md)
  — separates unsafe passive overlapping storage from safe closed tagged sums
  and defines the bounded first payload family.
- [015: Contextual fixed-array arguments](decisions/015-contextual-fixed-array-arguments.md)
  — gives call-site braces an exact generic `T[N]` meaning without importing
  `std::initializer_list`, list-preferred overloads, common-type inference, or
  CTAD.
- [016: Single lowered backend input](decisions/016-single-lowered-backend-input.md)
- [017: Per-body defined-failure boundary](decisions/017-per-body-defined-failure-boundary.md)
- [018: Loan erasure representation](decisions/018-loan-erasure-representation.md)
  — converges executable C++ generation on one immutable lowered-program
  input (verified MIR bodies plus deterministic representation tables) and
  ends per-body AST/HIR consultation at the backend boundary.
- [019: Generic-owner transformed-member boundary](decisions/019-generic-owner-transformed-members.md)
- [020: Exact qualified class specializations](decisions/020-exact-qualified-class-specializations.md)
  — defines exact source syntax, canonical semantic selection, package
  coherence, and backend/tooling preservation without partial specialization.
- [021: libclang C import adoption](decisions/021-libclang-c-import.md)
  — makes libclang the mandatory private parser behind `gti bindgen`'s
  reader seam, bounds the Clang link surface to exactly that library, and
  defines its acquisition, packaging, and recovery rules.
- [022: Safe typed allocation and storage provenance](decisions/022-safe-typed-allocation.md)
  — adopts the direct `std::allocator`/`std::storage<T>` boundary, typed
  provenance and slot lifetimes, recoverable allocation, alignment and
  zero-size rules, and the arena/pool composition boundary.
- [023: Bounded implicit return movement](decisions/023-implicit-return-movement.md)
  — moves one exact whole noncopyable local or by-value parameter at return
  while preserving copyable returns and explicit movement elsewhere.
- [024: Explicit source module interfaces](decisions/024-source-module-interfaces.md)
  — package-registered interfaces, private declarations, imports
  and explicit re-exports while preserving legacy includes and whole-program compilation.
- [025: Backend-independent source package registry](decisions/025-source-package-registry.md)
  — logical identities, shared SemVer, exact integrity locks and explicit
  acquisition/publication over the official Gitea storage backend.
- [026: Versioned engine embedding ABI](decisions/026-versioned-engine-embedding-abi.md)
  — fixes the generated C wrapper, descriptor, context, status, lifecycle,
  signature, symbol, and unload contract without exposing ordinary GTI or
  generated C++ layout as an engine ABI.
- [027: Explicit-by-default user-defined conversions](decisions/027-user-defined-conversions.md)
  — conversion operators called only by `Target(value)` unless declared
  `implicit`, one shared selection with constructors and no ranking, one
  step, and member-call receivers.
- [028: Protocol concepts and conformance blocks](decisions/028-protocol-concepts.md)
- [029: Prefix `?` through `std::tryable`](decisions/029-tryable-propagation.md)
  — concepts with associated types and operations, supplied for a type by a
  `for concept` block outside it, with exact selection, ADR 020 coherence and
  no remapping.
- [030: Confined typed statement macros](decisions/030-deferred-statement-helpers.md)
  — typed source-defined conditional APIs without eager argument evaluation,
  runtime closures or assertion-name compiler magic.
- [031: Native LLVM backend foundation](decisions/031-native-llvm-backend-foundation.md)
  — establishes an independent `LoweredProgram` consumer, target-scoped LLVM
  build ownership, explicit selection and fail-closed admission;
  records LLVM as the primary development backend, with production promotion
  pending conformance, and [C++ primary-backend deprecation](decisions/031-native-llvm-backend-foundation.md#backend-development-policy-2026-10-25).

- [032: Bundled compiled GTI libraries](decisions/032-compiled-library-bundles.md)
  — implemented container/envelope foundation and the separate-compilation design boundary.

- [033: Checked immediate arguments](decisions/033-checked-immediate-arguments.md)
- [034: Single-thread ref_cell](decisions/034-single-thread-ref-cell.md)
  — final-tier constant construction and explicit runtime formatting.

Decision records explain why a significant rule exists. They are not a second
description of the implementation.

## Plans

The [2026-10-28 implementation-status audit](plans/implementation-sequence.md#implementation-status-audit-2026-10-28)
reconciles the active plans against source and registered tests. Start with the
[remaining 1.0 view](plans/roadmap-to-1.0.md#reading-what-remains-before-10);
delivered profiles and release-acceptance obligations are distinct.

The active plans below describe incomplete work or maintain cross-cutting
delivery state. Completed delivery records are retained in the archive rather
than mixed into the active queue.

- [Dependency-ordered implementation sequence](plans/implementation-sequence.md)
- [Unreleased two-phase module-only campaign](plans/implementation-sequence.md#module-only-source-campaign-2026-10-29)
  — the sole prompt-sized work queue, prerequisites, status, and exit gates;
  distinguishes the current ready queue from dated campaign evidence, including the
  [general object-lifetime and source-defined storage brief](plans/implementation-sequence.md#s-alloc-06-general-object-lifetimes-and-source-defined-storage)
  and delivered
  [source-defined process allocation phase](plans/implementation-sequence.md#s-alloc-07-source-defined-process-allocation-over-native-byte-providers)
  and the planned
  [LLVM production backend campaign](plans/implementation-sequence.md#llvm-production-backend-campaign),
  with complete current-language coverage buckets, prerequisite gates,
  [reviewed shared implementation contracts](plans/implementation-sequence.md#shared-cross-milestone-contracts),
  the open [failure-transport evaluation](plans/implementation-sequence.md#c04-failure-transport-evaluation),
  [milestone ownership and campaign validation](plans/implementation-sequence.md#llvm-campaign-waves-and-validation),
  and [parallel assignment boundaries](plans/implementation-sequence.md#agent-assignment-and-evidence)
- [Test-suite redesign](plans/test-suite-redesign.md) — the `gti-test`
  runner, tiers and the daily slow tier; campaign closed 2026-11-18, with its
  end state and the frozen remainder in the plan's header
- [Systems-readiness roadmap](plans/roadmap-to-1.0.md) — capability outcomes
  and the soft, revisable path to a full-featured 1.0
- [Language restriction ledger](plans/language-alignment.md) — current
  restrictions classified by reason, readiness role, owner, and evidence
- [Concurrency and memory-model proposal](plans/concurrency-memory-model.md)
  — remaining implementation work under the policy accepted by ADR 008
- [Callable ownership and escape contract](plans/callable-ownership-and-escape.md)
  — delivered confined/owned callables, move capture and owning read/mut/once
  wrappers; remaining borrowed escape and inline consuming profiles
- [Place identity and ownership-state authority](plans/place-and-ownership-state.md)
  — implemented identity/state foundations and remaining aggregate, failure,
  and provenance work
- [Optimization architecture](plans/optimization.md)
- [Build and package system](plans/build-system.md)
- [Iterator and range completion](plans/iterators-and-ranges.md)
- [Native bindings import](plans/native-bindings-import.md) — the
  C-first `gti bindgen` plan: implemented bounded C17/LP64/LLP64 libclang
  import and manifest integration; remaining foreign storage and C++ import
- [LSP evolution](plans/lsp-evolution.md)
- [Diagnostic quality and explanations](plans/diagnostic-quality.md) — proposed
  causal evidence, recovery, safe repairs and measurable CLI/LSP quality campaign
- [Compile-time semantic reflection](plans/reflection.md) — three-phase
  campaign: metaobjects, `constexpr for`, attributes and enum/base/generic
  queries, structural construction and callable/source metadata are delivered;
  the reflected JSON client is promoted to `<std/json>`; typed instance-method
  invocation is delivered; static/operator/constructor
  invocation, runtime reflection and residual metadata profiles remain goals
- [Performance tooling](plans/performance-tooling.md)
- [Archived plan records](plans/archive/README.md) — completed delivery plans,
  migrations, and historical checkpoints retained without presenting them as
  active work

These plans retain execution roadmaps, work ledgers, and historical proposals;
new feature designs belong in the RFC repository. Link their RFCs when updating
implementation plans, without migrating or erasing historical records. Neither
plans nor accepted RFCs prove that behavior exists. Implemented behavior must be
documented in `docs/architecture/` or `docs/language/` as it lands.

## Historical Audits

- [Historical third-party audits](third-party-audit/README.md) — a preserved
  2026-08-22 evidence snapshot from before the current LLVM support-library
  boundary; intentionally non-canonical for current implementation status

## Maintenance

Repository implementation tasks use the maintained
[agent workflow](architecture/agent-workflow.md) for published checkpoints,
PR integration, local-main synchronization and recoverable cleanup.

When behavior changes, update the existing owning document, its tests, and any
affected plan status. Create an ADR only for rationale worth preserving and link
its RFC where relevant. Consolidate duplicate execution notes instead of adding
`v2`, `final`, or `implementation-notes` variants. Preserve proposal and decision
history, recording supersession through links rather than deleting old designs.
