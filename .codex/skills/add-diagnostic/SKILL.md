---
name: add-diagnostic
description: Add, revise, or review a GTI compiler, source-loader, parser, semantic, driver, backend, or LSP-published diagnostic. Use when introducing a diagnostic code, improving wording or source spans, adding related information, hints, recovery behavior, or a mechanically safe fix-it/code action.
---

# Add A GTI Diagnostic

Use the relevant [diagnostic architecture](../../../docs/architecture/diagnostics.md)
sections and the contract for the rule. Locate the earliest phase with enough information to
diagnose it. Use the existing structured diagnostic pipeline and the owning
phase's registry. Reserve `GTI-B0001` for internal MIR/backend integrity.

- Emit a stable code, correct severity and phase, and an actionable primary
  span in half-open source byte offsets. Add related spans and hints where
  useful. Offer a fix-it only when its edit is correct for all triggers.
- Preserve parser and semantic recovery where surrounding source remains
  meaningful. Keep invalid input from reaching code generation.
- Use [Writing Tests](../../../AGENTS.md#writing-tests) for the smallest
  source regression. Assert rendered spans, related information or hints in
  a diagnostics snapshot when those details are under test.
- When publication or edits change, check current generations, UTF-16
  conversion and matching source. Derive code actions from `Diagnostic::fixes`.
  Use [lsp-synchronization](../lsp-synchronization/SKILL.md) for protocol changes.
