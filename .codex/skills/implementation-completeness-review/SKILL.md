---
name: implementation-completeness-review
description: Judge whether GTI work delivers the requested language, compiler, library, or tooling capability for real users. Use for product acceptance, ship-readiness, or reviews of scope reductions, missing production consumers, or gaps that passing tests could leave uncovered.
---

# Review GTI Implementation Completeness

Recover the intended outcome from the user’s request and any accepted design or
explicit limits. Derive acceptance cases independently before reading the author’s
conclusions. Separate the promised outcome from the subset shown by the diff. Use
[the documentation index](../../../docs/index.md) and [ADR
012](../../../docs/decisions/012-outcome-first-systems-readiness.md) to ground the
review in GTI's systems-language direction.

Pick representative programs or workflows that would benefit from the capability.
Trace them from the normal public entry point through the relevant production paths
to observable behavior. Follow declared support through language rules, LLVM
execution, libraries, or tooling as applicable. Check composition with adjacent
features and what fails when required facts or inputs are absent. For general
facilities, look for evidence from ordinary user-defined types or independent
consumers beyond the motivating example. For infrastructure, identify the real
production path or systems operation that depends on the invariant and what it
gains.

Challenge a narrow subset by naming the workflow it excludes and the reason for the
limit. Distinguish accepted scope, intentional semantic restrictions, a missing
prerequisite, and accidental implementation limits. Assess whether the general
facility can already serve the intended consumers. An explicitly requested prototype
can succeed on its own terms. An author-selected checkpoint cannot narrow a broader
request. Treat green tests as evidence for the behaviors they exercise. Inspect
whether fixtures, configurations, or isolated helpers leave an advertised behavior
unreachable.

For example, an editor completion test on a complete file can pass while the actual
typing sequence produces no useful suggestion. Replay the partial input through the
normal protocol and check whether the result is timely, relevant and current. A
missing MIR operation that blocks normal execution is an unmet prerequisite for an
executable feature.

Lead with material findings and their user impact, with source and test references.
For each gap, state the missing behavior, the evidence or uncertainty, and what
would establish acceptance. When asked for a verdict, approve demonstrated delivery
or reject for a material unmet requirement. Distinguish a demonstrated defect from
missing evidence and name the smallest decisive check for any unresolved claim. Keep
suggestions for unrelated improvements outside the verdict.

Use [architecture review](../compiler-architecture-review/SKILL.md) for layer
ownership and structural design and [verify-change](../verify-change/SKILL.md) for
selecting and recording validation. This review creates no new integration gate or
implementation authorization.
