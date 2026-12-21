---
name: verify-change
description: Plan, run, and report proportionate validation for a GTI working-tree, staged, commit, or branch change. Use when Codex needs to verify an implementation before handoff, commit, push, release, or PR review; select focused CTest and tooling gates; confirm tests, documentation, VERSION, and generated artifacts; or audit whether a change has sufficient evidence.
---

# Verify A GTI Change

Inspect status and the full scoped diff. Use the requested base when supplied.
Use the headings in [verification architecture](../../../docs/architecture/verification.md),
[Writing Tests](../../../AGENTS.md#writing-tests), and the
[risk and integration contract](../../../docs/architecture/agent-workflow.md#risk-based-batch-validation)
to find the sections that govern this change.

Run the check planner from the repository root and inspect its candidates.
It accepts `--base <ref>`, `--staged`, `--paths <path>...` or `--format json`.

```sh
python3 .codex/skills/verify-change/scripts/plan_checks.py
```

- Start with a representative user workload and follow the normal entry point
  through its downstream consumers. Check an ordinary neighboring case and
  relevant existing inputs for gaps in the result. Ask whether the change
  lets users complete the intended task with the expected results and effort.
- Check performance where the change can affect it. Compare interactive LSP
  response time and result completeness after typical edits, build and cache
  work avoided on repeat or incremental builds, and compiler time or memory
  on representative inputs as applicable. Exercise common fallback paths.
  Fix in-scope gaps during authorized implementation and report them during
  read-only audits or reviews. Use the observed impact to choose which
  focused checks belong in the change.
- Choose gates from the changed invariant and affected consumer graph.
  For a fix, establish the reproducer fails on the parent for the intended
  reason where practical. Prove the new behavior with the exact regression,
  owning subsystem and affected cross-phase checks, `gti_test_ui` and
  native smoke as required by the workflow. Include applicable package,
  installed-consumer, ABI, platform, runtime and performance checks.
- Use a current optimized host compiler for any check that analyzes GTI.
  Run local execution on LLVM at `-O0` under the per-commit policy. Keep
  full builds and broad suites under the [shared window](../../../docs/architecture/agent-workflow.md#build-window).
  Use the [remote wrapper](../../../docs/architecture/agent-workflow.md#remote-buildtest-hosts) when offloading.
  The merge queue and post-integration jobs own integration and full-suite
  coverage.
- Inspect the scoped diff and run `git diff --check`. When adding, deleting or
  renaming tests, scripts or fixtures, run the `tree-consistency` checks
  required by [AGENTS.md](../../../AGENTS.md). Preserve expectations and
  diagnose actual failures.
- Record exact commands, source identity, compiler/build mode, platform,
  exit status, counts, skips, logs and unresolved failures. Use the helper's
  `verify` path for the task's validation lane. Recheck affected evidence
  after changes to the task head. Report focused results as focused results.
