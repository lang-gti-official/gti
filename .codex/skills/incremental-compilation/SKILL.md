---
name: incremental-compilation
description: Design, implement, or review incremental compilation in GTI. Use when edits or new demands should preserve unaffected compiler work, when dependency or cache identity changes, or when diagnosing stale reuse or excessive rebuilding in project builds or editor analysis.
---

# Incremental compilation

Identify the edit or demand, the work to reuse, the phase that owns it, and the
consumers that must see the change. Follow the normal entry point through dependency
discovery, reuse admission, and publication. Choose a reuse unit whose inputs and
outputs can be validated at that phase boundary.

Start with the relevant sections of
[Frontend](../../../docs/architecture/frontend.md),
[LSP](../../../docs/architecture/lsp.md), or [Build and
driver](../../../docs/architecture/build-and-driver.md). The compiler's
`FrontendCache`, HIR lowering and MIR verification reuse, LSP frontend snapshots,
and driver build and LLVM object caches offer distinct starting points. Inspect
their admission rules and lifetimes before extending them. Process-local memoization
and cross-process artifacts have different identity, restoration, and compatibility
requirements.

## Dependencies and identity

- Record the facts the reused work actually consumed. Check transitive effects and
  changes in lookup results when a declaration, import, overload, specialization, or
  input appears or disappears. Consider body facts, layout, configuration, target,
  native headers, and toolchain inputs where the phase reads them.
- Use stable identities for reusable entities and references across edits. Check
  declaration insertion and reordering, shifting source ranges, and newly demanded
  instances. Restore references and source locations against the current program
  when their representation requires it. Treat session-local IDs and pointers as
  session-local.
- Distinguish a changed input from a changed answer. For example, a private edit may
  leave the signature unchanged but alter a body used by inlining or constant
  evaluation. If a query recomputes to an equivalent answer, reuse downstream work
  only when that equivalence covers every fact the consumer observes. Match
  compatibility and fallback to the storage lifetime. For persistent reuse, check
  that a later process can restore the needed facts or artifacts, and recompute when
  evidence is missing, incompatible, or incomplete. Keep previously published
  results tied to the source snapshot they describe.
- Choose a reusable boundary that covers the valid inputs in scope. Exercise
  representative types, generic instances, and cross-unit consumers when they pass
  through that boundary. Identify any unproven cases and their sound fallback.

## Evidence

Compare warm edits against an isolated, fresh compilation of the same final inputs.
Keep versions, target and flags aligned. Reverse an edit or fix an error to expose
stale diagnostics and other state that survives a single transition. Check the
observable output at the changed boundary, such as diagnostics and source ranges,
resolved targets, verified MIR, editor publications, or linked execution. Include
edits that require downstream recomputation and edits that preserve independent
work. Exercise a separate invocation for persistent reuse and successive snapshots
for editor reuse.

Show the benefit at the phase being improved using work counters, reused units, or
controlled timings on representative edits. Record the changed work, unaffected work
retained and common misses. For a user-facing speed claim, measure the actual edit
cycle as well. Investigate high hit counts that leave expensive consumers
recomputing. Use [project transcripts](../../../tests/project/) such as
`incremental_target`, `incremental_overload_demand`, and
`incremental_diagnostic_reuse`, or the [LSP edit
fixtures](../../../tests/lsp/diagnostics/), as examples of evidence suited to
different consumers.
