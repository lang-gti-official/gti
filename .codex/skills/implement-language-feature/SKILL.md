---
name: implement-language-feature
description: Implement or modify GTI source syntax or language semantics coherently across the compiler, standard library, runtime, diagnostics, tests, examples, specification, formatter, Tree-sitter parser, LSP, and editor tooling. Use for new keywords, declarations, expressions, types, operators, control flow, generics, ownership rules, conversions, lifecycle, target behavior, or changes to existing GTI meaning.
---

# Implement A GTI Language Feature

Use the [documentation index](../../../docs/index.md) and document headings to
locate applicable guidance, language rules and accepted decisions. Establish
the requested behavior with that guidance, source and tests.
Use [plan-feature](../plan-feature/SKILL.md) for design-only requests and
[agent-workflow](../agent-workflow/SKILL.md) for implementation.

Design a coherent GTI rule. Spell it familiarly where C++ spelling fits. Work
through valid and invalid programs, interactions with types, generics,
ownership, deterministic cleanup, effects and explicit unsafe obligations as
applicable. Put public policy in ordinary GTI where its invariants are
expressible. Keep layout, lifetime, checked ownership and target mechanisms
in compiler or runtime code where source cannot establish those facts. Bind
private capabilities by trusted declaration identity.

Follow the changed rule from parsing and semantic resolution through concrete
HIR and body-local [MIR](../../../docs/architecture/mir.md). For executable changes,
carry the complete affected behavior through MIR effects and verification into
production LLVM emission from verified MIR. Keep one execution authority
within each body. Fix missing lowering, representation, cleanup, verification
or emission prerequisites as part of the outcome. MIR fixtures alone cannot
establish native behavior. Check the actual compiler, installed tool or
library paths that consume the change. A static rejection or syntax/tooling
change may only need the affected compile-time layers.

For constant evaluation, distinguish eligibility from evaluation. Account for
constants that shape semantic analysis, and determine when typed body lowering
is possible. Reuse canonical unoptimized MIR where applicable. Preserve
target-correct checks, source provenance, typed constant identity and
deterministic resource bounds. Compare equivalent compile-time and native
results and test negative eligibility where the rule changes.

For package consumers, check compiled-body codec support, machine-code export
and packaged effect, lifetime or other facts relied on by callers. Use
`gti-test --package` for affected runnable cases and inspect `sourceBodies`
for unexpected recompilation. Follow the test runner's contract for any
existing tracked exception.

Update the applicable specification, diagnostics and tooling. Check formatter,
Tree-sitter and [LSP](../lsp-synchronization/SKILL.md) where they consume the
changed syntax or facts. Add tests under [Writing Tests](../../../AGENTS.md#writing-tests)
and [verify](../verify-change/SKILL.md) the resolved behavior, rejection and
native execution as applicable. Continue across required layers until the
requested outcome works through its real entry points.
