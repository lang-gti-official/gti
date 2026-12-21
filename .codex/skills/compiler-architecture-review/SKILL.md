---
name: compiler-architecture-review
description: Review or design structural changes to the GTI compiler and tooling, including frontend ownership, semantic representation, HIR/MIR boundaries, optimization, backends, runtime capabilities, driver layering, source locations, caching, or compiler/LSP coupling. Use when proposing a refactor, moving responsibility between stages, introducing an IR or subsystem, or assessing architectural debt.
---

# Review GTI Compiler Architecture

Read the [documentation index](../../../docs/index.md), owning architecture documents
and applicable decisions. Trace concrete examples through source, tests and
production consumers before concluding where a responsibility belongs.

- Identify each fact's producer, authoritative representation, lifetime and
  consumers. Syntax belongs to lexer/parser/AST, resolved meaning to semantics,
  concrete instances to HIR, body-local control flow and effects to MIR, and
  target representation to the backend.
- Check verified MIR reaches LLVM emission for changed executable behavior.
  Trace ownership moves and borrows, normal and exceptional cleanup, effects,
  ABI, target layout and transformation invariants where affected.
- Examine compiler queries, caching, package serialization, invalidation,
  source provenance, diagnostics and tooling at affected boundaries. Check
  round trips and real consumer behavior where representation changes.
- Compare plausible designs against correctness, expressiveness, compile-time
  and runtime costs, upgrade implications and the resulting maintenance load.
  Make a recommendation with evidence. Identify prerequisites and incorporate
  them into the proposed outcome when required. Evaluate past restrictions
  against current capabilities and revisit accepted decisions explicitly.
- Separate confirmed defects from open design questions. Give concrete examples,
  consequences and checks that would falsify key assumptions.

For proposed capabilities, use [plan-feature](../plan-feature/SKILL.md).
For authorized implementation, apply [agent-workflow](../agent-workflow/SKILL.md).
