---
name: compiler-engineering-research
description: Investigate established compiler engineering techniques and compare their fit for GTI when a design question, recurring limitation, or performance problem warrants external evidence.
---

# Research Compiler Engineering For GTI

State the engineering question in GTI terms, including the user outcome or compiler
invariant, the relevant workload, and the constraints that could change the
recommendation. Start from [the documentation index](../../../docs/index.md), then
trace the current behavior in source and tests. Identify where current evidence and
documented intent diverge.

Search by problem and invariant as well as by technique name. Consult primary
sources that can establish the relevant claims, such as papers, language
specifications, compiler source and tests, maintained design documents, or
reproducible evaluations. Check the implementation or publication version where
behavior may have changed. Distinguish an implemented technique from a proposal and
a measured result from an expected result. Cite sources next to the claims they
support. If sources are unavailable, mark unverified assumptions and limit
conclusions to the available evidence.

Compare the current approach and credible alternatives against the same criteria.
Examine correctness obligations and failure modes, the assumed language semantics
and IR, successful-path compile-time and runtime costs where relevant, and how the
technique interacts with existing tooling and pipeline owners. For each plausible
option, explain which assumptions transfer to GTI, which need evidence, and which
require changes. Account for GTI's own semantics, explicit ownership, and LLVM
execution where they affect the comparison.

For example, when investigating incremental queries, compare how an existing
compiler or query framework tracks reads and decides a result is unchanged. Look at
rustc or Salsa for dependency tracking and Clang tooling for editor invalidation
when relevant. Ask how a newly visible overload, remapped spans or a changed
ownership summary would affect GTI consumers. Identify a case where the design could
return a stale answer and a workload where validation might cost more than
recomputation.

Recommend an approach proportional to the evidence and the outcome. Consider a
substantial redesign when the present architecture cannot support the intended
capability or its correctness or cost requirements. Explain the concrete limitation,
why the alternatives come up short, and what evidence would validate the redesign.
Where the evidence is incomplete, identify a focused experiment or source
investigation that would resolve the decision.

Use [architecture review](../compiler-architecture-review/SKILL.md) when the task
calls for a GTI structural review. Apply [plan-feature](../plan-feature/SKILL.md)
when the user asks for a GTI feature proposal. A research brief can recommend
changes and describe how to evaluate them. Research alone grants no authority to
implement, publish, or create an RFC. During authorized implementation, carry the
selected approach through its production consumers and verify the outcome.
