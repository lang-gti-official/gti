---
name: implement-language-feature
description: Implement or modify GTI source syntax or language semantics coherently across the compiler, standard library, runtime, diagnostics, tests, examples, specification, formatter, Tree-sitter parser, LSP, and editor tooling. Use for new keywords, declarations, expressions, types, operators, control flow, generics, ownership rules, conversions, lifecycle, target behavior, or changes to existing GTI meaning.
---

# Implement A GTI Language Feature

Treat the compiler frontend as the language authority and touch only the stages
the feature actually affects.

If the request is to plan or design a new language or standard-library feature,
use the [plan-feature skill](../plan-feature/SKILL.md) to publish a draft RFC and
draft proposal PR in `lang-gti-official/rfcs`, unless the user restricts
publication. Use the contracts below to inform the design, but do not implement
merely because a plan was requested. Existing accepted designs and explicit
implementation requests follow the implementation workflow below.

## Establish The Contract

1. Run `git status --short`; preserve unrelated work.
2. Read [`docs/index.md`](../../../docs/index.md), the relevant document under
   [`docs/language/`](../../../docs/language/index.md), and the owning
   architecture document.
3. Trace current behavior in source and tests. Do not infer GTI behavior from
   C++ resemblance or emitted C++.
4. State the syntax, static semantics, runtime behavior, ownership effects,
   failure mode, and deliberate omissions before coding.
5. Classify the slice as non-executable syntax/static-semantics/tooling,
   source-defined library code using existing executable semantics, or
   new/changed executable language behavior.
6. Identify the relevant RFC, current implementation plan, and accepted
   decisions. Link them and update status/rationale explicitly when required;
   do not treat a draft RFC as an accepted or implemented feature.
7. Name the user-facing program, standard-library operation, or workflow this
   slice enables. Prefer a bounded end-to-end capability over generalized
   restriction machinery that has no immediate client.
8. Define the expected successful-path cost, required runtime state/allocation
   and how general optimization can see through the new abstraction. Runtime
   performance is part of feature acceptance, not a later optional campaign.
   Apply [ADR 012's performance requirement](../../../docs/decisions/012-outcome-first-systems-readiness.md#runtime-performance-requirement-2026-10-09):
   implement necessary architecture without requiring a prior benchmarked
   regression, then validate costs and claims with representative evidence.
9. Plan for libraries and fast builds as well: the feature must work, and
   stay precompiled, when its code is in a package another package calls
   ([Keep Features Precompilable](#keep-features-precompilable)).

## Apply The Generality Gate

Keep the motivating client separate from the language capability. Before
coding, state the proposed rule without naming a particular `std::*` type and
answer these questions:

1. Can an unrelated user-defined type exercise the same rule?
2. Which general semantic facts represent it, rather than a public type or
   function spelling?
3. Does semantic analysis establish those facts before HIR/MIR, with HIR
   preserving them and MIR verifying the executable ownership/effect contract?
4. Which overlapping special cases become removable or subsumed? If none do,
   why is this a distinct semantic family rather than a parallel exception?

A bounded first slice is valid when its restriction is structural and its
remaining boundary is explicit. It must not introduce separate compiler rules
for individual views, zipped or paired ranges, callbacks, containers, or other
public wrappers. In borrowing and callable work, name the represented origin
place or places, access mode, permitted escape boundary, loan endpoints, and
transfer/drop behavior. Extend the shared place/loan/callable model or remain
within its existing structural boundary; do not infer permission from the C++
representation of one client.

## Trace Applicable Layers

Use this as an impact checklist, not a requirement to modify every stage:

```text
source spelling
  -> token/lexer
  -> parser + AST + recovery
  -> semantic analysis + SemanticModel/SemanticDatabase
  -> concrete HIR
  -> body-local MIR + verification/effects
  -> optimizer/backend representation
  -> runtime or source-defined stdlib boundary
  -> diagnostics and fix-its
  -> formatter, Tree-sitter, LSP, Neovim syntax
  -> tests, examples, language and architecture docs
```

Search the closest existing construct and follow its visitors/records. Add an
AST node to every relevant visitor and lowering path. Put lookup, type,
conversion, overload, ownership, access, lifecycle, and dispatch decisions in
semantics. A concrete generic instance takes its meaning from semantics; do not
add a second type system in HIR/MIR/backend/tooling. What a caller needs to
know about a body must come from the checked package records, not from
analysing that body's source again in every consumer.

Preserve source-unit identity, precise byte spans, resolved declaration/call
identities, target facts, and ownership/drop information downstream. Reject
invalid GTI before backend entry.

## Enforce The Executable Authority Gate

Apply [the backend development policy](../../../docs/decisions/031-native-llvm-backend-foundation.md#backend-development-policy-2026-10-25):
LLVM is the primary backend for new executable feature work. C++ is deprecated
as primary and bug-fix-only through v1.0, not a required parallel implementation.
Record backend support explicitly; lack of a C++ comparator needs independent
GTI/native evidence, not C++ catch-up or weaker LLVM acceptance. The current
shipped default does not override this development policy.

Do not implement new or changed executable language behavior through an
emission path that reads only AST, semantic, or HIR facts.
Treat verified MIR that the selected executable backend ignores as incomplete, not as
backend-independent execution.

For an executable slice, either:

1. lower the complete selected operation/body family through semantic analysis,
   concrete HIR, body-local MIR, effects and verification, then emit that family
   from the sealed, verified `LoweredProgram` MIR; or
2. stop and record the missing representation or migration prerequisite under
   `M-EXEC-01`, `M-FAIL-01`, `M-BACK-01`, or `M-BACK-02` in
   [`docs/plans/implementation-sequence.md`](../../../docs/plans/implementation-sequence.md).

Keep one executable authority inside a body. Do not mix a MIR schedule with
AST/HIR recursive emission, reconstruct missing semantics in any backend,
or call a feature complete because MIR snapshots exist while the
runtime path bypasses them. Add verifier mutations and the owning native
optimization-level matrix for the selected MIR-emitted family; retain
C++20/C++23 comparisons for supported shapes and C++ bug fixes where applicable,
without extending that backend for a new feature.

While the immediate backend-authority recovery campaign in the implementation
sequence is active, pause unrelated executable language expansion. Treat the
declared recovery phase—not an individual IR row or prompt-sized checkpoint—as
the outcome boundary. Co-deliver the applicable M-EXEC, M-FAIL/Q-FAIL, and
M-BACK work for the largest coherent body-family closure, using reviewable
commits without stopping before its production consumer.

Changes to the compatibility emitter are allowed only to repair, preserve, or
remove already implemented behavior while migration remains incomplete. Label
that scope explicitly. Such a change must not add source behavior, relax a
semantic restriction, create a second execution rule, or count as completion
of a new executable feature. Pure parser recovery, diagnostics, formatting,
Tree-sitter, LSP, metadata, and source-defined library changes that use existing
language semantics do not require a new MIR operation merely because they are
part of a language-feature task. A static change that only rejects programs is
also outside this gate; a relaxation that makes new runtime behavior reachable
is not.

## Evolve Constexpr Toward MIR Execution

When a change extends constant expressions, constexpr functions or
constructors, static assertions, compile-time branches, or a type-forming
constant context, read the `L-CONST-01` evaluator direction in
[`docs/plans/implementation-sequence.md`](../../../docs/plans/implementation-sequence.md#l-const-01-remaining-bounded-compile-time-programming)
before coding.

The current `ConstexprInterpreter` executes AST inside semantic analysis because
some constants are needed before complete HIR/MIR exists. Treat that as an
implemented staging constraint, not permission to grow an indefinitely
parallel implementation of GTI. For the proposed slice:

1. Separate the semantic decision that an operation is const-eligible from the
   mechanism that executes it.
2. Identify whether the result shapes semantic analysis (`if constexpr`,
   `static_assert`, an array extent, or a value-generic argument) and therefore
   requires staged or lazy body lowering.
3. Compare the new AST-interpreter work with a coherent move toward a verified,
   body-local MIR constant-evaluation profile. Prefer reuse of MIR operations,
   places, CFG, selected calls/constructors, typed identities, and source
   provenance over a separate CTFE instruction set.
4. Define const eligibility structurally over typed operations and effects;
   never recognize a public library name. Interpret canonical unoptimized IR so
   optimizer success cannot determine whether a program is valid.
5. Preserve target-correct checked operations, deterministic step/call-depth
   limits, source-located failures, generic substitutions, and exact
   `ConstantValue` identity.
6. Add differential evidence that the same supported body has equal compile-
   time and runtime meaning, plus negative eligibility and resource-limit
   coverage.

A bounded AST-evaluator extension is acceptable only when the same slice cannot
coherently provide the required early typed MIR. State that prerequisite,
isolate execution behind the constant-evaluation service boundary where
possible, and record how the duplicate path will be removed or subsumed. Do not
introduce an unrelated bytecode interpreter, push semantic branch selection to
the backend, or claim that complete post-semantics MIR can satisfy constants
that are prerequisites of lowering.

## Keep Features Precompilable

A package (`.gtilib`) ships its checked bodies, per-function facts and machine
code so that its users neither check nor compile them again, and an edit
re-analyses only what it changed. Build speed and library reuse are feature
requirements like runtime cost. Nothing fails loudly when a new construct
breaks them: the package silently falls back to source, or drops the
function and every caller from its precompiled code. So a construct is not
done until:

1. The compiled body codec (`src/compiler/compiled_template_body.cpp`,
   `compiled_template_nodes.def`) stores and restores it. Its statement and
   expression kind switches have no `default`, so a new AST kind fails the
   build until you encode it or name why a compiled body never holds it.
2. The package code exporter (`src/compiler/llvm/package_code.cpp`) admits
   what it lowers to. Its intrinsics, instructions, metadata and calling
   conventions are an allowlist: anything unknown keeps the function, and
   every caller of it, out of the package's machine code.
3. Every fact derived from a body that a caller relies on (failure, storage
   effects, retained borrows, text provenance, callable contracts) has a row
   in the checked package records (`CheckedPackageFunction` in
   `include/gti/source_graph.h`, the package entry effects and retentions), or
   a stated reason it cannot vary. Without one the body is either kept on
   source for every consumer or, worse, a consumer relies on a fact the
   package never promised.

Prove it with `build-release/gti-test --package <your run tests>`: each runs
as a precompiled library holding everything but `main` and a client calling
it, and must pass. Its JSON report's `sourceBodies` (and `gti build
--verbose`'s "compiled N non-generic package bodies from source" in the
client) counts library bodies the client compiled itself; a feature should
not add to it. A case that cannot pass yet carries `//@ package-fails:
<reason>` with the issue that tracks it; never weaken one silently.
Pull-request CI runs new and modified run cases this way, and the daily slow
tier runs every case and fails when a change makes clients compile more
library code from source.

## Library And Runtime Choice

Apply the independent systems-language direction in `AGENTS.md`. Reassess
historical restrictions and private mechanisms against current capabilities;
record revisions rather than treating an earlier bounded slice as a permanent
language limit. Describe missing support as a goal with prerequisites and evidence.

Prefer ordinary GTI in `stdlib/` for public policy. Add a compiler-private
capability only for an invariant ordinary GTI cannot express safely, and bind
it by trusted declaration identity. Use the bounded native/runtime boundary
only for host operations. Never recognize a public standard-library wrapper by
name in the compiler.

Distinguish source policy, host byte/services acquisition, and compiler-owned
layout/lifecycle/ownership facts. Existing C++ helpers are implementation choices,
not evidence that an operation must stay private. Expose general public facilities
where coherent while retaining necessary compiler support and explicit unsafe
obligations; do not claim a source-defined replacement before it is implemented.

## Test And Finish

1. Add accepted and rejected `tests/ui/` cases ([Writing Tests](../../../AGENTS.md#writing-tests)),
   including recovery and concrete generic/ownership composition where
   applicable, with user-defined types rather than library ones. Run the run
   cases with `--package` too
   ([Keep Features Precompilable](#keep-features-precompilable)).
2. Inspect HIR/MIR and the affected backend output when their representation
   changes; test runtime edges independently. Do not assume emitted C++ is
   available or authoritative for every new language feature.
3. Synchronize formatter, Tree-sitter, semantic tokens, completion and hover
   only when the change crosses those surfaces; an `examples/` program is
   optional. Use
   the `lsp-synchronization` skill for semantic editor changes.
4. Update `docs/language/` for meaning, `docs/architecture/` for implemented
   boundaries, and existing `docs/plans/` for remaining implementation work,
   linked to its RFC. New feature designs belong in the RFC repository, not a
   new local proposal. Prefer updating an existing canonical document.
5. Run `build-release/gti-test` on the tests you touched, then the affected
   consumers that
   [`docs/architecture/verification.md`](../../../docs/architecture/verification.md)
   records.
6. Run `git diff --check`; inspect the full diff for accidental semantic or
   documentation drift. For an executable change, confirm that the diff adds no
   new AST/HIR-only `CppEmitter` behavior and cite the MIR-emitted family that
   owns production execution. Add a changelog fragment for user-visible changes;
   only the release train edits `VERSION` and `CHANGELOG.md`.
7. Use the `agent-workflow` and `finish-release` skills to integrate validated
   work through its PR, sync local main and apply version policy. Respect
   required PR checks; post-merge release publication does not block
   completion. Explicit PR-only or local-only user instructions override
   integration.

Do not use `1.0` as a reason to postpone a capability needed by the systems-
readiness workloads in ADR 012. The target is soft and revisable; accepted
safety, ownership, semantic-authority, and backend-independence rules still
apply to every slice.
