# 012: Prioritize User Outcomes And Treat 1.0 As A Systems-Readiness Goal

Status: Accepted

## Context

GTI has accumulated useful language, ownership, IR, backend, runtime, and
tooling foundations. Its dependency plans also became increasingly effective
at explaining why a feature was unsafe or incomplete. That work prevented the
transitional C++ backend from becoming the language definition.

The former planning model turned `1.0` into a hard scheduling
boundary. Important systems capabilities such as native records and callbacks,
public allocation, payload sums, error propagation, domain operators,
associative containers, and a bounded concurrency API were placed in a
`post-1.0` bucket even though their absence would make a claim of a
full-featured systems language unconvincing. Restriction machinery could be
advanced without demonstrating what new program a GTI user could write.

## Decision

GTI is an independent systems language with C++ syntax familiarity, explicit
ownership and deterministic cleanup. The language defines behavior. LLVM
implements it. The C++ backend is frozen under [ADR 031](031-native-llvm-backend-foundation.md).

Public library policy should be written in ordinary GTI over general facilities
wherever the language can express its invariants. Compiler/runtime support is
appropriate for representation queries, object-lifetime operations, checked
ownership and other mechanisms requiring that authority. Each boundary needs a
specific rationale; a current private capability is not proof that its entire
API or surrounding allocation policy must remain private forever.

Earlier assumptions may have changed as GTI grew. Reassess historical decisions,
bounded slices and deferred work against the current language and named systems
outcomes. Preserve their rationale and evidence, but explicitly revise or
supersede decisions that no longer fit. C++ familiarity, safety and phase
authority guide those revisions; former wrapper goals and implementation limits
are not permanent semantic constraints.

### Engineering ownership (2026-12-21)

This revision supersedes the smallest-slice delivery preference and the
readiness categories used in the archived plans. Establish what the user
needs to accomplish and choose the architecture and scope from that goal.
A request for a general capability includes the infrastructure necessary
to deliver it through its production consumers. If MIR cannot represent
the operation, extend the representation, verifier and lowering together.

Keep commits reviewable. Before calling the outcome complete, check realistic
applications, the applicable families of inputs and their interactions.
For example, a reuse experiment on single integer returns can establish a
mechanism. General reuse needs evidence across representative edits, including
changes to dependencies, and equivalent results from fresh compilation.
Explain any remaining limitations and distinguish a checkpoint from delivery.

Safety and architecture remain constraints on that work, not competing goals.
Exact semantic authority, explicit ownership, deterministic cleanup, defined
failure, phase boundaries, and rejection before backend entry remain accepted
rules. Infrastructure-only work is also justified by the optimization
architecture needed for efficient systems programs, without a pre-existing
benchmark regression. Proof machinery must serve a specified correctness or
execution-efficiency contract rather than be an outcome by itself.

`1.0` is a soft, revisable readiness goal rather than a feature cutoff, scope
freeze, or scheduling horizon. Work may move into or out of the path as real
programs expose missing capabilities. GTI should use the 1.0 label only when it
is a full-featured language ready for serious systems programming, not when an
arbitrary earlier feature list has been completed. ADR 011's Edition 1
compatibility policy is a separate release concern: it activates when 1.0 is
published and must not be used to defer a capability essential to systems
readiness.

The readiness claim is tested by representative programs, not feature counts.
Before 1.0, public GTI should be able to:

1. bind and safely wrap a real C library using layout-stable records, opaque
   handles, and callbacks;
2. implement and use an arena or pool allocator without leaking
   compiler-private names into application code;
3. implement a multithreaded work queue with owned tasks, sequentially
   consistent atomics, a mutex/guard, and deterministic join/failure behavior;
4. build a renderer or game-style update loop using mutable containers,
   iteration, domain arithmetic, files, time, and allocation;
5. model a compiler-style AST or protocol using payload enums and exhaustive
   matching; and
6. build a nontrivial fallible pipeline with ergonomic, cleanup-correct
   `expected` propagation.

These are acceptance workloads, not prescriptions for one monolithic demo or
permission to hard-code their public names in the compiler.

## Runtime Performance Requirement (2026-10-09)

Runtime performance is a first-class requirement of GTI's systems-language
goal, alongside correctness, safety and sound architecture. Feature design must
account for successful-path work, allocation and metadata policy, representation
size, dispatch, cleanup/failure costs and optimization across ordinary source
abstractions. Moving policy into source is not complete architectural success
if its execution cost is left unexamined.

This revises the earlier benchmark-first admission policy. A measured slowdown,
disposable proxy, minimum speedup or previously identified hot client is **not
required to begin** optimization architecture work. Structural reasoning about
redundant work, missing information, representation barriers or the needs of
general systems programs is sufficient justification. Name the operation
families, intended cost model, phase ownership, consumers and verification
obligations. General analyses, inlining and representation refactors may be
developed proactively; copying another compiler's subsystem without a design
rationale is not the goal. This policy does not automatically schedule every
proposed subsystem or expand a task beyond its authorized scope.

Measurement remains necessary to validate performance claims and acceptance of
changes affecting runtime execution. Use optimized, representative workloads,
equivalent semantic contracts, exact toolchain identities and repeatable
before/after comparisons where a baseline exists. Report runtime, allocations,
code size and relevant compilation/memory tradeoffs separately. For new
facilities without an old implementation, define an expected cost model and
representative controls; lack of a historical baseline is not an admission bar.
Foundational work may establish structural properties without claiming an
immediate speedup, but its production path and applicable regression controls
must be verified.

A material runtime regression fails performance acceptance unless the owner
explicitly accepts the documented tradeoff. A functional test pass, completed
source-policy migration or filed follow-up issue is not a waiver. Historical
acceptance records remain evidence of what shipped, not precedent for accepting
new regressions. Timing noise is not a regression; select and explain meaningful
workload-specific criteria rather than inventing a universal speedup threshold
or imposing wall-time gates on shared CI workers.

Preserve GTI's safe/unsafe responsibility boundary, deterministic observable
behavior and verified phase authority. Do not obtain performance by silently
weakening safe APIs, removing checks without proof or a valid unsafe contract,
or recognizing individual public library names in the compiler. Prefer a
representation appropriate to the API's invariant: an initialized-prefix
sequence need not inherit arbitrary-slot occupancy bookkeeping merely to reuse
an allocation abstraction. Any such migration must preserve failure cleanup,
resource lifetimes and the actual supported element contracts.

## Consequences

The former implementation sequence, roadmap, and classifications such as
`bounded-first` are historical evidence. They neither limit a current request
nor determine its order of work. Reassess restrictions against present
capabilities, safety proofs, and workload evidence. Record deliberate changes
to accepted contracts in the owning decision. This revision changes no
language semantics or release guarantees.

## Alternatives

- **Keep the fixed pre/post-1.0 split.** Rejected because it made the version
  boundary more authoritative than the systems programs the language is meant
  to support.
- **Drop the safety roadmap and chase surface parity.** Rejected because
  backend-dependent or unproved features would repeat the C++ problems GTI is
  intended to improve.
- **Wait for complete general machinery before shipping any client.** Rejected
  because working clients expose design problems early and help validate
  the general solution.
- **Call a small stable subset 1.0 and add systems capabilities later.**
  Rejected for GTI: its stated 1.0 goal is a full-featured systems language,
  not merely a stable teaching subset.
