# GTI Repository Guidance

## Engineering Mandate

Build GTI into a production-quality, high-performance systems language. Own
the research, architecture, implementation, and validation needed for the
requested outcome. Establish realistic programs and workflows before choosing
scope. Trace the implementation, compare designs against GTI's invariants,
and use independent engineering judgment. Make major internal redesigns
when the outcome and evidence justify them. Escalate genuine product decisions
and authorization boundaries.

Implement each prerequisite for the requested outcome in the system that
owns it. Never defer it or build a parallel solution solely because it is
marked “planned”. Carry changes through the necessary phases and production
consumers.
Use coherent checkpoints for review and continue until the outcome works in
practice. Verify ordinary hard cases, interacting features, failure and
fallback paths. Demonstrate successful use in the intended workflow and
verify that it delivers the expected practical benefit. Reassess
historical restrictions, explicitly revise affected decisions, and document
any remaining prerequisites with acceptance evidence still needed.

Treat generated execution, compiler latency and memory, semantic analysis,
cache reuse, builds, and tooling responsiveness and completeness as delivery
concerns. Gather evidence proportional to the change. Material runtime
regressions require explicit owner acceptance.
[Engineering and performance decision](docs/decisions/012-outcome-first-systems-readiness.md)

Read [docs/index.md](docs/index.md) before substantial work. Trace ownership in
the implementation and tests, resolve documentation discrepancies, and update
the existing canonical document when behavior changes.

## Compiler Invariants

GTI defines its semantics. It has C++ syntax familiarity, explicit ownership,
and deterministic cleanup. Prefer general facilities that let ordinary GTI
implement public policy. Retain compiler and runtime mechanisms for trusted
facts, layout, lifetime, checked ownership, and target operations. Bind
genuinely private capabilities by trusted declaration identity.

Syntax belongs to the lexer, parser, and AST, resolved meaning to semantics,
concrete instances to HIR, body-local execution and effects to MIR, and
representation to backends. Extend executable features through verified MIR
and production lowering. LLVM is the sole developed and shipped backend.
Keep the frozen C++ backend out of default builds, CI, and releases. No test
may build or run it. Shared changes carry no C++ backend compatibility
obligation.
[Architecture overview](docs/architecture/overview.md)

Keep ownership and lifetimes explicit. Reject a safe borrow if its proof
fails. Unknown owners, contents, calls, and stores stay unknown. Justify
and test trusted exceptions. Changes to borrow acceptance or proof rules
require positive and nearby negative tests. An independent reviewer must
derive cases from the language rules and implementation before reading the
author's reasoning. File discovered memory-safety bugs with the `bug` label
and a reproducer. For constants,
semantics owns admissibility and consumes `ConstantValue`. Move execution
toward verified MIR while preserving early evaluation.
[Detailed engineering and safety checks](docs/decisions/012-outcome-first-systems-readiness.md#engineering-checks)

When the native macro engine refuses or fails on a macro that the interpreter
runs, close that gap before you resume your task. Reduce the macro to a small
example, confirm the interpreter's result with `GTI_MACRO_ENGINE=interpreter`,
and look for an open PR that covers it. Add the missing form generally, through
verified MIR and the shared LLVM lowering, never as a case for one macro or a
fallback to the interpreter. Add a project test that runs both engines and
deliver the fix as its own PR. Use the interpreter only to compare or to keep
other work moving while that PR lands. An ill-formed macro and a
[named native limit](docs/architecture/backend.md) are not gaps. Ask the owner
before you raise a limit, relax a safety check or change what macros mean.

For compiler and build reuse, use [reuse-architecture](.codex/skills/reuse-architecture/SKILL.md)
to identify the [owning system](docs/architecture/build-and-driver.md#four-reuse-systems)
before adding a cache or artifact.

## Proposals and Implementation

Use [plan-feature](.codex/skills/plan-feature/SKILL.md) for new feature
proposals. Search existing RFCs and proposals, then publish a draft PR in
[GTI RFCs](https://github.com/lang-gti-official/rfcs) under standing
authorization. Honor discussion-only, local-only, or alternate destinations.
Acceptance and implementation require separate authorization.
[Planning contract](docs/architecture/agent-workflow.md#feature-proposals-and-planning)

Use [agent-workflow](.codex/skills/agent-workflow/SKILL.md) and relevant
repository skills for implementation. Check `git status --short`, preserve
unrelated work, and update your own chat title at task start and to `Complete — <task>`
at authorized completion. Use accurate titles for blocked or handed-off work
and disclose unavailable title controls. GitHub is canonical. `origin` uses
`https://github.com/lang-gti-official/gti.git`. For older tasks, use the
[rehosting procedure](docs/architecture/agent-workflow.md#hosts-and-records)
and [issue map](docs/plans/archive/gitea-issue-map.md).

Start a clean task worktree from current `origin/main`. Publish its branch
immediately and open a draft PR after the first meaningful checkpoint.
Publish coherent checkpoints before pauses and handoffs. Standing
authorization covers checkpoints, PR updates, validated PR integration,
primary-main sync, and safe cleanup after confirmed integration. Honor
explicit limits. Reviews are read-only and installation is opt-in.

Use `scripts/agent_workflow.py` for lifecycle operations, `verify` for evidence,
and `finish` for validated handoff. Healthy `rollup`, `awaiting-ci`, and `queued`
are authorized handoff points. Repair assigned failures and conflicts, and
refresh affected evidence when the head changes. Use
`sync` after merge. Never push directly to `main`, rewrite shared history, or
bypass protection.
[Lifecycle contract](docs/architecture/agent-workflow.md)

## Validation and Execution

Use optimized host compilers. Select focused checks by risk and changed
invariant, including the exact regression, owning subsystem, affected
consumers, `gti_test_ui`, and native smoke. GitHub's `CI gate` and merge queue
validate integration, followed by full validation on the merged head.
Run a complete local suite only at the owner's request. Preserve LLVM runtime
execution at `-O0` per commit and additional `-O3` in the daily tier.
[Integration and validation](docs/architecture/agent-workflow.md#integration-and-validation)

Use the shared [build window](docs/architecture/agent-workflow.md#build-window)
for full builds and broad suites, and [managed remote runners](docs/architecture/agent-workflow.md#remote-buildtest-hosts)
for heavy checks. Retain evidence and live handles. Follow the output and wait
limits in the execution contract.
[Execution contract](docs/architecture/agent-workflow.md#bounded-output-analysis-and-waiting)

### Mac mini storage preference

Prefer the mounted, writable external volume for new worktrees and runner
scratch. Use automatic selection and preserve recorded paths on resume.
[Storage contract](docs/architecture/agent-workflow.md#storage-selection)

## Writing Tests

Each fix adds a reduced regression that fails on the parent for the intended
reason and passes after the fix. Place proofs at the cheapest observable
level. Assert diagnostics, semantic facts, MIR, or LLVM behavior. Preserve
expectations and keep legacy harnesses frozen. Run changed fixtures and
run configure-only `tree-consistency` before pushing additions, removals,
or renames of tests, fixtures, or scripts. Follow the [test guide](tests/ui/README.md) and
[validation contract](docs/architecture/agent-workflow.md#integration-and-validation).

## Releases

Use [finish-release](.codex/skills/finish-release/SKILL.md) for release impact.
User-visible changes require a [changelog fragment](changes/README.md).
Release cuts own `VERSION` and `CHANGELOG.md`.
[Toolchain release architecture](docs/architecture/build-and-driver.md)
