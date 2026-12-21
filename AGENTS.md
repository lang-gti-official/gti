# GTI Repository Guidance

## Engineering Mandate

Build GTI into a production-quality, high-performance systems language.
Turn the owner's request into a working outcome for a real program, API, or
workflow. Own the research, architecture, technical decisions, implementation,
and validation needed to reach it. Read the code, trace the failure or cost,
compare designs against GTI's invariants, and advance the strongest design the
evidence supports. Use independent judgment on reversible engineering choices.
Escalate genuine product decisions and authorization boundaries.

Design for the relevant families of operations and programs. A reproducer is
evidence of a problem and a regression test for it. Determine what adjacent
forms share the same rule, and carry the design through the supported shapes,
targets, and consumers that the outcome requires. Implement missing
prerequisites, including MIR operations and verification, and connect them to
the production pipeline. Use small coherent commits to make broad work
reviewable. Continue through those checkpoints until the requested outcome
works in practice. A prototype, restricted case, or merged prerequisite alone
does not complete a broader request. Reassess earlier restrictions when their rationale has expired,
record changes to accepted decisions, and preserve mandatory safety and gates.
Describe any unresolved work by outcome, missing prerequisite, and evidence
still needed.

GTI is an independent statically typed systems language with C++ syntax
familiarity, explicit ownership, and deterministic cleanup. Prefer general
facilities that let ordinary GTI implement public policy. Keep compiler and
runtime mechanisms where layout, object lifetime, checked ownership, target
operations, or trusted facts require them. State general rules without naming a
particular library client and prove them with unrelated user-defined types.
Bind genuinely private facilities by trusted declaration identity.

Read [docs/index.md](docs/index.md) before substantial compiler, language,
runtime, build, or LSP work. Inspect the owning implementation and tests, and
resolve discrepancies with documentation explicitly. Update the existing
canonical language or architecture document when implemented behavior changes.
Use ADRs for durable design rationale and [GTI RFCs](https://github.com/lang-gti-official/rfcs)
for proposals. The archive records historical context.

## Compiler Invariants

Keep authority directional. The lexer, parser, and AST own syntax. Semantics
owns resolved meaning, HIR owns concrete instances, MIR owns body-local
execution and effects, and backends own representation. Executable features
extend verified MIR through production lowering. Keep ownership origins,
access, escape boundaries, loan endpoints, transfer, and drop explicit through
the relevant phases. LLVM is the shipped default and the only developed
backend. Keep the frozen C++ backend out of default builds, CI, and releases.
No test may build or run it. Shared changes carry no compatibility obligation to it.
[Architecture overview](docs/architecture/overview.md)

Safe GTI accepts a borrow only with a proof. Unknown owners, contents, calls,
and stores stay unknown. Reject when a required proof fails. Justify any new
or widened trusted exception next to its implementation and test its limits.
A change to borrow acceptance or proof rules needs positive tests and nearby
negative tests for owners that can be freed, moved, or changed while a borrow
is live. Cover applicable calls, interfaces, lambdas, globals, moves, and
packages. Ask an independent reviewer to derive cases from the language rules
and implementation before reading the author's reasoning. File discovered
memory-safety bugs with the `bug` label and a reproducer.

For constant contexts, semantics owns admissibility and consumes the
`ConstantValue`. Move execution toward verified body-local MIR, preserving
early evaluation for semantic decisions through staging or queries. Reuse
typed identities and operations, preserve deterministic limits and source
diagnostics, and compare compile-time and runtime results where both exist.
Explain any interim AST-evaluator work and identify what MIR support it needs.

Runtime cost, build speed, and precompiled reuse are delivery requirements.
Architectural evidence of unnecessary work is sufficient to start optimization.
Name the operation families, cost model, and correctness obligations. Validate
changes to generated execution with representative optimized workloads and
equivalent contracts. Report relevant runtime, allocation, code-size, build,
and memory costs. Material runtime regression requires the owner's explicit
acceptance. Verify that features remain precompiled across package boundaries,
including checked bodies, per-function facts, and machine code. Use
`build-release/gti-test --package` on applicable cases and check for source
fallback. [Outcome and performance ADR](docs/decisions/012-outcome-first-systems-readiness.md)

## Proposals and Implementation

Use [plan-feature](.codex/skills/plan-feature/SKILL.md) when asked to design or
propose a new feature. Search existing RFCs and open proposals, then save and
publish a draft PR in the RFC repository under the owner's standing
authorization. Respect a requested discussion-only, local-only, or alternate
destination. Proposal work grants neither acceptance nor implementation
authority. Bug-fix plans, accepted-design checklists, and read-only reviews
normally need no RFC.

For implementation, apply [agent-workflow](.codex/skills/agent-workflow/SKILL.md)
and the relevant repository skills. Run `git status --short`, preserve unrelated
edits and unique commits, and keep generated files out of the diff. Rename
your own sidebar chat to the task at the start and to `Complete — <task>`
when it reaches its authorized completion point. Use an accurate status for
blocked or handed-off work and disclose unavailable title controls.

GitHub is canonical. `origin` uses
`https://github.com/lang-gti-official/gti.git` for source, issues, PRs, CI, and
toolchain releases. Gitea retains the reference site and `gti add` registry.
For Gitea-era tasks, read current guidance in the primary checkout and use the
helper with `--repo <task-worktree>` and explicit `rehost` by tree identity.
Translate historical issue numbers with the [migration map](docs/plans/archive/gitea-issue-map.md).
The helper uses `gh` authentication or `GH_TOKEN`.

Start a clean task worktree from canonical `origin/main`. Publish its branch
immediately and open a draft PR after the first meaningful checkpoint. Commit
and push coherent work before pauses and handoffs. The owner authorizes
checkpoints, PR updates, validated integration through the PR, primary-main
sync, and cleanup of integrated branches and worktrees. Follow explicit
limits such as “PR only,” “leave local,” or “review first.” Read-only reviews
grant no implementation or publication authority. Installation is opt-in.

Use `scripts/agent_workflow.py` for lifecycle operations. Record evidence with
`verify`, then use `finish` to hand a validated head to rollup or GitHub
merge-when-ready. Healthy `rollup`, `awaiting-ci`, and `queued` are authorized
handoff points. Repair assigned failures and conflicts. Reconcile conflicts
and refresh affected evidence without reusing an obsolete head's result.
Use `sync` after the merge and confirm integration before cleanup. Preserve
residual source and needed ignored files. Publish and mark superseded work.
Never push directly to `main`, rewrite shared history, or bypass protection.
[Lifecycle and integration contract](docs/architecture/agent-workflow.md)

## Validation and Execution

Select checks by risk and changed invariant. Use the exact regression or
reproducer, owning subsystem and affected consumers, `gti_test_ui`, and native
smoke. Shared semantics adds relevant subsystem coverage. System, ABI,
runtime, and optimizer changes add their relevant platform, runtime, and
performance gates. Use an optimized host compiler for any test that compiles
or analyzes GTI. Check execution, cleanup, and rejection when codegen changes.
Bound resource-exhaustion reproduction and record any concrete reason the
parent failure could not be reproduced.

GitHub's `CI gate` and merge queue validate integration, followed by full
validation on the merged head. Reproduce only the failing tests for an assigned
integration failure. Run a complete local suite only at the owner's request.
A designated integrator may use the documented degraded-mode remote batch.
Preserve LLVM
runtime execution at `-O0` per commit and additional `-O3` in the daily tier.
The required gate, risk classes, platform coverage, and narrowly allowlisted
validation paths are in the [integration contract](docs/architecture/agent-workflow.md#integration-and-validation).

Run full builds and broad suites through `scripts/build_window.py` with
`--kind build` or `--kind suite`. Direct focused checks and helper reservations
follow the [build-window contract](docs/architecture/agent-workflow.md#build-window).
Use `scripts/remote_runner.py` for heavy checks, select available runners by
platform, and use its managed snapshots and cleanup. Retain live handles and
exact source identities, commands, logs, and proof obligations. Keep routine
output within 200 lines and 16 KiB. Wait on the same operation in interruptible
intervals of at most 60 seconds, back off status checks, and diagnose stalls
from liveness evidence. [Execution contract](docs/architecture/agent-workflow.md#bounded-output-analysis-and-waiting)

### Mac mini storage preference

Use `agent_workflow.py start <task> --title '<outcome>'` without `--worktree`
for automatic selection. Prefer the mounted, writable external
`~/Documents/External-projects/gti/` for new worktrees and runner scratch,
with internal fallback. Build inside the selected worktree. Preserve recorded
locations on resume and report disconnected volumes.
[Storage contract](docs/architecture/agent-workflow.md#storage-selection)

## Writing Tests

Put each proof at its cheapest observable level. Use `tests/ui/<area>/` for
GTI behavior and diagnostics, `tests/lsp/` for editor behavior,
`tests/project/<name>/test.transcript` for CLI and project behavior, and
`tests/unit/` for C++ library behavior without a source-level observable.
Start each source fixture with a `// ` line describing its proof, use one
behavior per file, and prefer the narrowest import. Default to verified-MIR
compile checks with exhaustive `//~ ERROR GTI-xxxx` annotations for rejection.
Use runtime tests or snapshots when their output is the proof. Assert LLVM
execution, MIR, semantic facts, or diagnostics in place of generated C++ text.

Each fix adds a reduced regression that fails for the intended reason on the
parent and passes after the fix. Run `build-release/gti-test <path-or-substring>`
on changed fixtures. Read any `--bless` diff. Keep the frozen harnesses frozen.
New-style tests need no CMake, ownership, or inventory registration. Run
`tree-consistency` from a configure-only tree before pushing when adding,
removing, or renaming test files, fixtures, or scripts. Preserve expectations
and document any justified compiler-PR removal or downgrade in its
`Validation:` block. Follow runner directives, budgets, and the package check
in the [test guide](tests/ui/README.md).

## Releases

Use [finish-release](.codex/skills/finish-release/SKILL.md) for release impact.
User-visible changes add a [changelog fragment](changes/README.md). Release
cuts own `VERSION` and `CHANGELOG.md`. Use the release workflows for tags,
backports, and status updates. Preview is retired. The Neovim local installer
defaults to the published nightly and `--local` selects the calling checkout.
[Toolchain release architecture](docs/architecture/build-and-driver.md)
