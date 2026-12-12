# GTI Repository Guidance

**Canonical host (2026-10-29): [GitHub](https://github.com/lang-gti-official/gti).**
`origin` must use `https://github.com/lang-gti-official/gti.git` for source,
branches, PRs, issues and CI, and toolchain releases (compiler archives and the
Neovim plugin's downloads) move to GitHub Releases. Gitea
(`git.internal.howetotech.dev`) keeps only the standalone reference website and
the `gti add` package registry (`gti-lang` library packages such as libc); its
`gti-lang/gti` `main` is frozen and accepts no merges. GitHub
history carries rewritten commit identities (identical trees, new commit IDs),
so Gitea-era branches and task records move over by tree identity (`rehost`).
Every Gitea issue was migrated to GitHub with a new number. An issue or PR
number cited before 2026-10-29 is a Gitea number: translate it with
`docs/plans/archive/gitea-issue-map.md`.
When resuming an old worktree, read the current primary checkout's guidance and
workflow skill, and use its helper with `--repo <task-worktree>`.

GTI is an independent, experimental, statically typed systems language with
strong C++ syntax familiarity, explicit ownership, and deterministic cleanup.
Its goal is a fully usable systems language with excellent safety and sound
architecture. LLVM is the only developed backend and the shipped default on
every target. The C++ backend is frozen and separated from default builds,
tests, CI and releases; its code stays in the tree for a possible future
reintroduction. GTI is not a C++ wrapper, and no backend defines its
semantics.

## Backend Development Policy

- LLVM is the only developed backend and the default on every target. All
  backend capabilities, optimization and feature work target LLVM.
- The C++ backend is frozen and separated from default builds, tests, CI and
  releases. Its code stays in the tree, built only with
  `-DGTI_ENABLE_CPP_BACKEND=ON`; shared compiler changes carry no obligation
  to keep it compiling or passing. Its tests and CI were removed (owner
  decision 2026-11-16, [test-suite redesign](docs/plans/test-suite-redesign.md));
  no test may build or run it.
- The shipped backend gets the execution coverage: every runtime harness runs
  its fixtures on LLVM via `tests/backend_modes.py`, at `-O0` per commit and
  also at `-O3` in the daily slow tier (`GTI_TEST_LLVM_LEVELS`), and no
  fixture may lose its last execution mode. Assert language behaviour
  through diagnostics, semantic facts, MIR or LLVM execution, never generated
  C++ text. Do not weaken LLVM acceptance.
- Reintroducing the C++ backend is a future owner decision and a port, not a
  toggle. See [ADR 031](docs/decisions/031-native-llvm-backend-foundation.md#c-backend-separation-2026-11-10)
  for the separation and the earlier budget rationale.

## Language Direction

- Design general GTI facilities that let applications and libraries implement
  systems abstractions in ordinary source. Prefer source-defined public policy
  wherever its invariants can be expressed, while retaining compiler/runtime
  mechanisms for layout, object lifetime, checked ownership, target operations,
  or other facts that source cannot establish. Justify that split per operation;
  source-defined does not mean removing necessary compiler support.
- Keep C++ spelling and familiarity strong when they fit coherent GTI semantics.
  Neither C++ compatibility nor generated C++ behavior is the acceptance rule.
  Safe guarantees and explicit unsafe obligations belong to GTI itself.
- Earlier assumptions, bounded slices, private capabilities, and deferred work
  may have been appropriate for an earlier language. Reassess their rationale
  against current capabilities and the systems-language goal. Record an explicit
  revision when a decision changes; historical restrictions are not permanent
  requirements merely because they were once accepted.
- Describe remaining work as goals with named prerequisites, current evidence,
  and acceptance criteria. Missing support calls for implementing or scheduling
  the prerequisite, rather than treating it as a reason to abandon the outcome.
  Preserve honest implementation status and mandatory safety/verification rules;
  goal-oriented planning does not authorize unvalidated behavior or bypasses.

## Start Here

- Read [`docs/index.md`](docs/index.md) before substantial compiler,
  language-design, runtime, build, or LSP work.
- Treat source code and tests as the authority for the current implementation
  when documentation disagrees. Record and resolve the disagreement rather
  than guessing intent.
- Use repository skills under [`.codex/skills/`](.codex/skills/) for repeatable
  workflows. Skills describe how to work; they do not replace canonical docs.

## Feature Proposals And Planning

- When the owner asks to plan, design, or propose a new GTI feature, use
  [plan-feature](.codex/skills/plan-feature/SKILL.md) to create or update a draft
  in [lang-gti-official/rfcs](https://github.com/lang-gti-official/rfcs).
  This includes language, standard-library, compiler, and tooling features.
- The owner's standing authorization covers saving the proposal and publishing
  a draft proposal PR in that repository. Do not stop at a chat-only plan unless
  requested. Discussion-only, local-only, no-publication, or another explicitly
  requested destination overrides this default.
- Search existing RFCs and open proposal PRs first. Link relevant GTI plans,
  ADRs, source, and tests; preserve historical records rather than migrating or
  duplicating them. Follow the RFC repository's own instructions and checks.
- A planning request does not accept a design, authorize implementation, or
  authorize merging its proposal PR. Keep draft, accepted, implemented, and
  released status distinct. Report the proposal and PR links with open questions.
- Bug-fix plans, implementation checklists for accepted designs, and read-only
  reviews do not create new RFCs by default. Use the
  [planning contract](docs/architecture/agent-workflow.md#feature-proposals-and-planning)
  to select the right workflow; RFC documentation does not run compiler CI.

## Implementation Task Lifecycle

- At the start of each new task, rename your own chat's sidebar title to a
  short, specific description of the current work; update it when the task
  changes. Use the available chat-title control (for example,
  `set_thread_title`, targeting the current chat). On successful completion,
  rename it `Complete — <task>`. Pending validation, a handoff, a blocker or
  cancellation is not completion: use an accurate status instead. If this
  client has no title control, state that limitation in the task update and
  continue; never claim the sidebar was renamed or rename another agent's chat.
- Apply [agent-workflow](.codex/skills/agent-workflow/SKILL.md) to implementation
  tasks. The owner's standing authorization is to publish task checkpoints,
  open/update the task PR, merge validated in-scope work through that PR, sync
  primary local `main`, and safely clean up that task's integrated branch and
  worktree. An implementation is normally complete when local `main` contains
  the merged change and is ready for the user's local install script.
- Explicit requests such as "PR only", "leave local", "do not merge", or
  "review first" override automatic integration. Read-only reviews/discussions
  do not authorize implementation or publication. Installation remains opt-in.
- **Contributors validate their change; the merge queue validates
  integration.** Before a task is complete, run only the focused checks its
  changed invariant needs: the exact reproducer or new regression (for a fix,
  failing on the parent revision for the intended reason), the owning
  subsystem's tests, and the affected cross-phase and tooling consumers, plus
  `gti_test_ui` and the native smoke. Record exactly what ran with
  `verify`. Never run the complete suite locally to finish a feature or fix:
  the merge queue proves build and fast checks on the exact candidate that
  becomes `main`, and post-integration full validation then runs the complete
  suite on that main head on every required platform. Deferring it is complete
  work, not a gap;
  never describe focused evidence as full validation. Run broad local suites
  only to diagnose an integration failure assigned to your change (and then
  only its failing tests), when the owner asks, or in the degraded mode below.
- Classify by [risk](docs/architecture/agent-workflow.md#risk-based-batch-validation),
  which decides how broad the focused checks are, never by the word "ICE" or
  patch size. T1 confined fixes need a meaningful regression, owning and
  affected cross-phase checks plus compiler smoke; T2 semantic/shared compiler
  changes add relevant subsystem coverage; T3 system, ABI/runtime and
  optimizer-invariant changes add their platform, runtime and performance
  gates. Record the original failure where practical, with bounded execution
  for resource-exhaustion cases and an explicit reason when reproduction is
  unavailable. Code-generation fixes must check resulting execution, cleanup
  and rejection behavior where applicable, not just absence of the crash.
- **CI is the required integration gate.** The `main` ruleset requires pull
  requests, the merge queue and the `CI gate` check, with no bypass for any
  role. A PR's `CI gate` runs the fast checks (lint, the `tree-consistency` tests, and
  a macOS arm64 and Linux x64 build with `feedback-fast`, the runner/editor/
  project/example/unit baselines, and all eight source-test shards distributed
  across four additional jobs per platform using same-run native tools).
  The queue runs the same set on both platforms by default; `GTI_QUEUE_MACOS=false`
  explicitly disables its macOS row during a runner outage. The gate requires
  every scheduled shard and verifies source, run, producer attempt and complete
  disjoint coverage. Post-integration full validation then runs the per-commit
  inventory (every registered test except those labelled `slow`, runtime
  harnesses at `-O0`) on Linux in cost-balanced bundled-release shards, the `darwin`
  set on macOS (what differs on the platform: the AArch64 LLVM backend,
  Apple-only tests, threads/TLS/atomics, debug info, install/bundle/link,
  ABI/layout; `tests/ci_darwin_tests.json`) and installed-toolchain checks,
  produces the production archives, and proves each platform's shards covered
  its inventory. A run that is red only because required jobs never got a
  hosted runner is re-run once (`validation-retry.yml`) instead of reported. The compiler, LLVM-backend and thread sanitizers
  (`sanitizers.yml`) and the slow tier (`slow.yml`: the `slow`-labelled tests
  at `-O0` and `-O3`, plus an `-O3` re-run of the per-commit runtime harnesses)
  run daily on the nightly commit; neither gates `main` or nightly, and the
  release train cuts and promotes only commits that passed both. Explicitly allowlisted orchestration-only changes run lint and workflow
  regressions instead; compiler/runtime, build/packaging, validation selection,
  mixed and unknown changes retain full integration coverage. A source-only
  `stdlib/std/*.gti` candidate with allowed source tests/docs/metadata may reuse
  an ancestor's full-CI compiler with identical native inputs. Both platforms run
  owning/consumer tests, native smoke and installed checks, then the queue
  packages the updated stdlib while retaining original compiler provenance.
  Missing compatible artifacts or changed native/build/test-routing inputs
  fall back to full CI; this never means compile-only validation. See the CI
  classification contract in `docs/architecture/agent-workflow.md`.
  A failure in the queue belongs to the change that introduced it: its
  owner repairs it, and other agents never weaken unrelated expectations to
  accommodate it. Do not start a local suite to duplicate a queue run.
- When a test fails in post-integration full validation on a merge that is
  the only change since a green main, `auto-revert.yml` may revert it (once
  `GTI_AUTO_REVERT` is `true`): an `auto-revert`-labelled PR joins the queue
  and the original PR gets a comment naming the failing tests. Do not fight
  it with a second revert. A merged PR cannot be reopened: after the revert
  merges, open a fresh PR from the same branch that merges `main`, reverts
  the revert commit and fixes the failure; if the failure is not yours, close
  the revert PR with the evidence. See
  [automatic revert](docs/architecture/agent-workflow.md#automatic-revert-of-a-red-main).
- Degraded mode: if GitHub Actions is unavailable for more than four hours, a
  designated integrator may validate one combined candidate with `batch` on a
  remote runner and record that evidence on the PR. Agents never fall back to
  per-PR local full suites.
- `install_neovim_local.py` builds the commit published as `nightly` by
  default; `--local` selects the calling checkout. The preview channel is
  retired, so `--preview` fails with that explanation. Running the installer
  still requires an installation request.
- GitHub at `https://github.com/lang-gti-official/gti.git` (remote `origin`)
  is canonical for branches, PRs, issues and CI. The helper authenticates
  through the GitHub CLI (`gh auth login`) or `GH_TOKEN`, never a stored
  token. Gitea keeps only the reference website and the `gti add` package
  registry; nothing else is published there. Gitea-era task records move over with explicit
  `rehost <task> --pr <number>`, which requires the migrated PR head to carry
  the task's published tree; never reuse a historical PR number by assumption
  or rewrite a live verification record.
- Begin from current canonical `origin/main` in a clean task-specific branch
  and worktree. Publish the branch immediately; create a draft PR after the
  first meaningful checkpoint. Commit and push coherent checkpoints before
  pauses/handoffs and at completion. Do not leave meaningful task work only in
  an opaque local checkout or reuse another task's branch.
- Run every full build and every full or broad test suite through the shared
  build window, whether or not the helper runs it:
  `python3 scripts/build_window.py --kind build -- cmake --build <tree> ...` and
  `python3 scripts/build_window.py --kind suite -- ctest --test-dir <tree> -LE slow ...`.
  Local runs follow the CI test policy: the frozen C++ backend is not built
  (`GTI_ENABLE_CPP_BACKEND` is off) and no test builds or runs it; runtime
  harnesses run on LLVM at `-O0` unless `GTI_TEST_LLVM_LEVELS` (for example
  `O0,O3`) selects more. Assert language behaviour through diagnostics,
  semantic facts, MIR or LLVM execution, never generated C++. Shared compiler
  changes carry no obligation to keep the C++ backend compiling
  ([ADR 031](docs/decisions/031-native-llvm-backend-foundation.md#c-backend-separation-2026-11-10)).
  The window is one counted semaphore under the Git common directory, shared
  by every worktree and session on the machine, so concurrent agents stop
  stacking full suites on each other. Focused tests (`ctest -R '^name$'`, one
  harness fixture) and single-file compiles run directly. `verify` takes a
  local suite slot itself; `verify --focused` instead permits automation-only
  or source-only GTI stdlib owning checks directly after checking the diff.
  Source-only stdlib changes may include their GTI fixtures/examples, Python
  test harnesses, census metadata and documentation, but not compiler, native
  runtime or build-system changes. Run exact owning checks with an optimized
  compiler; full builds and broad suites still require the shared window.
  Compiler components
  use structured `batch enroll`, not this exception.
  `verify --remote-steps-file <plan.json>` instead uses
  the configured remote host's window. `build_window.py --status` shows local
  holders and `remote_runner.py status` shows remote holders.
  T1 batch admission uses exact focused checks directly; T2/T3 admission uses
  a suite reservation for its broader subsystem checks. Do not expand the
  shared window or steal reservations to get around a queue.
- Offload heavy validation with `python3 scripts/remote_runner.py run ...`.
  Select `--runner mini`, `--runner ubuntu-6`, or `--runner ubuntu-8` before the
  subcommand, or set `GTI_REMOTE_RUNNER` for remote lifecycle verification.
  Inspect `status --all` to spread work across idle, platform-appropriate hosts;
  tests in the `darwin` set need macOS evidence, and Linux proves the rest of
  the inventory once. The wrapper snapshots
  the selected worktree, uses that host's shared build window, retrieves logs/results,
  and removes remote source/build trees even after failures or cancellation.
  Use `--detach`, `status` and `fetch` for asynchronous work. Follow the
  [remote-runner contract](docs/architecture/agent-workflow.md#remote-buildtest-hosts);
  detached run IDs remember their original connection. Do not leave ad hoc
  clones or builds on any runner.
- Use `scripts/agent_workflow.py` for lifecycle operations. `finish` marks the
  PR ready and either labels it for a rollup (phase `rollup`), which the rollup
  bot combines with other green PRs into one queue entry, or, for Risk-system
  diffs and `--no-rollup`, registers GitHub merge-when-ready for the verified
  head. GitHub waits for required PR checks/reviews (`awaiting-ci`) and enters
  the merge queue (`queued`) automatically. `rollup`, `awaiting-ci` and `queued`
  are completion points with recorded focused validation; do not poll healthy
  CI or retry `finish` just to enter the queue. Failures/conflicts still need
  repair. Use helper checkpoints/reconciliation for later edits: they withdraw
  pending merge intent before publishing a new head, which needs fresh validation.
  `sync` advances local `main` once GitHub merges the PR.
  Reconcile only to resolve conflicts: an advancing `main` does not void
  focused evidence. No direct pushes to `main`, rewritten shared history, or
  administrative bypasses. The owner authorizes the helper's
  `protection --configure` to establish the `main` ruleset.
- Preserve unrelated primary-checkout edits and unique commits during sync.
  Confirm remote integration before archiving/removing a task worktree or
  deleting its branches. Preserve needed ignored files and any residual source
  first. Explicitly mark and publish abandoned/superseded work; never silently
  discard it. See [the lifecycle contract](docs/architecture/agent-workflow.md).

## Mac mini storage preference

For new worktrees, builds and runner scratch on the Mac mini, prefer
`~/Documents/External-projects/gti/` when the symlink resolves to a writable,
mounted external volume. Otherwise use internal-storage defaults. Never create
an ordinary internal directory to replace a missing external mount or symlink.

Use `agent_workflow.py start <task> --title '<outcome>'` without `--worktree`
for automatic selection: external `gti/worktrees/<task>`, otherwise
`<primary-parent>/gti-worktrees/<task>`. An explicit `--worktree` or adoption
keeps the caller's path. Build inside the selected worktree (`build-release/`)
so build products follow it. Prefer this helper when a client's worktree tool
cannot choose the external destination; do not move existing active worktrees.

Selection is made once. Resumed tasks and remote runs keep their recorded
absolute paths. If their volume disconnects, stop/report the failure and
reconnect it; do not silently restart elsewhere. The Mac mini runner selects
external `gti/gti-remote-runner` for new runs, falling back to its configured
root; explicit `--root`/`GTI_REMOTE_ROOT` overrides automatic selection. Both
roots retain the original shared build window and the same cleanup/retention
rules. Preserve source changes, verification evidence and installed toolchains
on either disk. macOS removable-volume access must be granted to the agent app.
See [storage selection](docs/architecture/agent-workflow.md#storage-selection).

## Execution Discipline

- Preserve analysis quality and every required validation gate. There is no
  arbitrary cap on design review, reasoning depth, or reconsidering a decision.
  Counterexamples, uncertain invariants, alternative designs, performance and
  maintainability concerns are valid reasons to investigate further, even when
  no external code has changed. At checkpoints, retain the question, findings
  and remaining proof obligations so review resumes from evidence.
- Bound routine tool/log output to at most 200 lines and 16 KiB per response,
  including the aggregate of nested tool results. Save build/test output and
  structured evidence under the normal local/remote retention contract; expose
  a summary and log path, then targeted excerpts. Use
  `python3 scripts/bounded_log.py <log>` for saved log tails (default 40 lines,
  8 KiB). Line limits alone do not bound giant JSON lines. A larger investigation
  needs a stated question and focused chunks, not a wholesale dump of logs,
  ignored files, session history, or repository trees. These are display limits,
  not permission to shorten execution or conceal failures/truncated evidence.
- Read activated skill instructions completely. Use the documentation index
  and heading/search queries to select relevant canonical-document sections;
  do not dump entire manuals by default. Preserve read/decision state across
  compaction within a turn, and revisit changed or unresolved material.
- Retain each live session handle or remote run ID. Resume/wait on that same
  operation; do not launch duplicate validation because output is quiet. Use
  interruptible product waits, with individual waits no longer than 60 seconds.
  For remote status polling, start at 30–60 seconds and back off to 2–5 minutes
  when unchanged, using bounded interruptible waits between polls. A normal
  queue is not a blocker. Investigate stalls from elapsed time, timeouts and
  liveness evidence, not silence alone; never steal another agent's slot.
- If only an external result remains, wait rather than filling time with
  repeated status/document reads or artificial review work. Independent,
  useful analysis may continue; waiting is not a prohibition on deeper review.
  Keep a compact acceptance/evidence ledger with source identities, commands,
  results, log paths, unresolved findings and pending handles. Resume that
  ledger after compaction instead of restarting completed audits.
- Reconcile near the final validation boundary. If main advances during a run,
  retain its exact-head evidence, inspect the upstream delta, then perform fresh
  proportionate validation on the reconciled head/base. Re-run every affected,
  failed or required broad/platform gate; never relabel old evidence as current
  or weaken safety, performance, optimized-compiler or PR requirements to save
  time. Explain materially increased cost or duration to the user with the
  reason, completed evidence and remaining work.

Detailed procedures live in the
[execution contract](docs/architecture/agent-workflow.md#bounded-output-analysis-and-waiting).

## Documentation Roles

- `docs/architecture/` describes implemented compiler and tooling
  architecture.
- `docs/language/` describes implemented/current language semantics and the
  working specification.
- `docs/decisions/` records significant architectural and language rationale.
- [GTI RFCs](https://github.com/lang-gti-official/rfcs) stores new feature
  proposals and their design decisions; it is not an implementation claim.
- `docs/plans/` retains implementation roadmaps, work ledgers, and historical
  proposals. Update existing execution plans and link their RFCs; new feature
  designs belong in the RFC repository. Plans are not evidence that a feature
  is implemented.

Prefer updating an existing canonical document over creating a new architecture
document. Before adding Markdown, decide whether the information belongs in an
existing architecture, language, decision, or plan document. Do not create
one-off implementation-note or redesign files when an existing category fits.

## Every Change

1. Run `git status --short` and preserve unrelated work.
2. Trace current behavior through the owning compiler layer; do not infer GTI
   semantics from C++ resemblance or emitted C++.
3. Keep phase authority directional: syntax in the lexer/parser/AST, resolved
   language meaning in semantics, concrete instances in HIR, body-local control
   flow and effects in MIR, and representation choices in backends.
4. Add tests as [Writing Tests](#writing-tests) says. Use a GTI compiler
   executable built with host optimization for every test that compiles or
   analyzes GTI (`Release`, `RelWithDebInfo`, or `MinSizeRel`); an
   unoptimized compiler is not valid verification evidence.
5. Update the canonical architecture or language document when implementation
   behavior changes. Update a plan when its status changes; do not describe
   planned behavior as current.
6. A new language feature is proven by its tests. A runnable program under
   `examples/` is welcome where it teaches the feature; `gti_test_examples`
   checks every single-file example to verified MIR with no other
   registration.
7. Keep generated, vendored, and unrelated user files out of task diffs.

## Writing Tests

- Put a test where its proof lives. Compiler acceptance, rejection,
  diagnostics, run-time behaviour, MIR, LLVM IR and formatting: one `.gti`
  file under `tests/ui/<area>/`. Editor behaviour: `tests/lsp/`. Driver,
  `gti.toml`, packaging and CLI: `tests/project/<name>/test.transcript`. C++
  library code with no source-level observable: `tests/unit/`. Nothing is
  registered anywhere. The format is in [`tests/ui/README.md`](tests/ui/README.md).
- Start each file with a `// ` line saying what it proves. One behaviour per
  file. Test language rules with user-defined types and the narrowest import.
- Prove at the cheapest level. The default is a compile check: with
  `//~ ERROR GTI-xxxx` on the offending line it must be rejected, without it
  accepted, both through verified MIR. Annotations are exhaustive both ways.
  Use `//@ run-pass`/`run-fail` only when the behaviour is observable only at
  run time. Use `//@ snapshot: mir|llvm-ir|diagnostics|format` only when that
  output is the point.
- Every fix adds one regression test, the reduced reproducer, that fails
  before the fix and passes after it.
- Run `build-release/gti-test <path-or-substring>` for the tests you touch;
  it takes seconds. `--bless` rewrites annotations, output and snapshots of
  the selected tests: read its diff before committing. It never runs in CI and
  never accepts an internal compiler error. `--tidy` checks layout and
  directives.
- Budgets are CPU time, enforced by the runner: check 2 s, build/run 5 s,
  project transcript 20 s. A test over half its limit goes to `tests/slow/`
  with `//@ slow`. `//@ opt: O3` and `//@ only:` need a `//@ reason:` line.
  Per-commit runs are `-O0`; the daily slow tier runs `tests/slow/` and `-O3`.
- The old harnesses are frozen, as a standing rule:
  `scripts/check_test_freeze.py` rejects a new `tests/**/*_test.py`,
  `*_tests.cpp` or `add_test(` outside `tests/{ui,slow,lsp,project,unit,runner}/`
  and `tests/gti_test.cmake`. When a change breaks a case in an old harness,
  fix that case or convert it to a new-style test and delete it there; never
  add to it. Add no CMake registration, `tests/ownership.toml` entry, census
  baseline or manifest for a new test.
- Deleting, adding or renaming a test file, script or fixture can break a
  meta-test that cross-references the tree. Before pushing, run the
  `tree-consistency` label from a configure-only tree (the CI gate runs it too):
  `cmake -S . -B build-consistency -G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_DIR="$(python3 scripts/llvm_pin.py --cmake-dir)"`
  then `ctest --test-dir build-consistency -j 8 --output-on-failure -L '^tree-consistency$'`.
- Never weaken an expectation to get green. A removed annotation, deleted
  test or downgraded mode in a PR that also changes the compiler needs a
  one-line reason in the PR body (`- expectations:` in its `Validation:`
  block).
- In the PR's `Validation:` block, a new-style test is covered by
  `gti_test_ui` (`gti_unit_tests` for `tests/unit/`). That entry is the
  runner's self-test, tidy, `tests/project` and `tests/lsp`; `tests/ui` runs
  in its shards `gti_test_ui_1` to `gti_test_ui_N`, which CI's gate runs with
  it on Linux (both platforms run every source shard through the
  four-job fanout before integration). Declared names the gate already ran are not re-run, and
  macOS re-runs only declared tests in the `darwin` set. Run them all with
  `ctest --test-dir build-release -R '^gti_test_ui'`.
  Do not run sanitizers, `-O3`, corpus walks or the complete suite to finish
  a task.

The conversion campaign is closed. The old-style entries that remain run in
full validation and stay deliberately: tooling, CI and release scripts,
installed-toolchain smokes (`cli_workflow`, `project_cli_workflow`,
`lsp_protocol`), genuine C++ unit tests, terminal, fake-server, binary-probe
and evidence-manifest tests, mutation tests that introduce controlled faults
to verify that the test suite detects them, and convertible entries that
need runner features not built. The
[plan's end state](docs/plans/test-suite-redesign.md#end-state-2026-11-18)
lists them.

## Release Channels And VERSION

The nightly, beta and stable channels serve different release stages.
Toolchain releases publish to GitHub Releases on `lang-gti-official/gti`.
Full integration in `.github/workflows/ci.yml` builds and validates the nightly
archives for `linux-x64` and `darwin-arm64` on GitHub-hosted runners;
`nightly.yml` publishes those existing artifacts without rebuilding. The release
train (`train.yml`, `beta.yml`, `backport.yml`, `rollback.yml`, logic in
`scripts/release_train.py`) retains versioned beta builds and byte-for-byte
stable promotion. `linux-arm64` waits
for a reviewed linux-aarch64 runtime compiler profile. The Neovim installer
downloads from GitHub Releases. The
frozen Gitea workflow (`.gitea/workflows/release.yml`) no longer runs. Do not
publish toolchain releases to Gitea. The `gti add` package registry stays
on Gitea and is unaffected. See "Published Toolchain Channels" in
`docs/architecture/build-and-driver.md`.

- **Preview is retired.** Nothing builds, admits or publishes it, and agents no
  longer submit tasks to it. The frozen `preview` branch and GitHub release stay
  only until the owner deletes them. `gtiup` manages nightly, beta and stable
  toolchains plus linked local builds (`gtiup link`); Neovim managed mode uses
  the selected matching compiler/LSP/parser without downloading its own tools.
  Installation remains opt-in.
- **Tip** is the fastest channel: full validation's `tip` job republishes one
  rolling `tip` prerelease from each run's production archives as soon as both
  platforms pass their installed-toolchain checks, before the complete suite
  finishes. It claims nothing about that suite and needs no agent action.
- **Nightly** republishes one rolling `nightly` prerelease, daily, from the
  selected `main` commit with successful release-producing integration CI and retained production
  artifacts. It verifies exact source/run/attempt, platform, configuration and
  checksums before publication; it does not compile or rerun the full suite.
  Full merge-queue CI normally supplies this evidence. Admitted source-only
  stdlib integration can also supply archives, with unchanged native payload and
  explicit compiler-origin identity; it is not a new full compiler build. A full CI dispatch on main
  supplies commissioning/recovery evidence after a merge exception or missing
  artifacts. PR-only or automation-only passes cannot qualify. Missing evidence
  stops publication rather than relabelling an older compiler. Nightly replaces
  its own assets and needs no `VERSION` change.
- **Beta** is `v<VERSION>-beta.<K>`, a GitHub prerelease. Every 48 hours the
  train cuts the published nightly's commit, once it has been on `main` for 24
  hours, into a `Release-Cut:` PR that the merge queue lands like any other
  change; `beta.yml` then builds that cut commit (no suite re-run: the
  cut's full-CI-verified parent is its evidence), opens the
  `beta/<major>.<minor>` line and publishes beta 1. Fixes reach a line only as
  `git cherry-pick -x` backports of `main` commits through `backport.yml`; a
  user-visible backport ends with a patch release cut.
- **Stable** is `v<VERSION>`, the channel someone pins to and the tag Lazy's
  `version = "*"` resolves (it ignores prerelease tags). The train promotes a
  beta that soaked 48 hours with no open `release-blocker` issue naming its
  version, behind the protected `stable` environment, by republishing the
  beta's archives byte for byte. Stable tags and releases are immutable.
  `rollback.yml` withdraws a beta or yanks a stable version through the
  `release-status` branch, which the installer reads; it never installs a
  yanked version or another version in its place.

Never push a `v*` tag or the `release-status` branch by hand, change a
`beta/*` line only through a backport PR, and never move or delete any of them.
See "GitHub release train" in `docs/architecture/build-and-driver.md`.

Pull requests never edit `VERSION` or `CHANGELOG.md`. A change a toolchain user
would observe (language surface, CLI or driver behavior, diagnostics they would
see, packaged contents, or a fix to any of those) adds one
[changelog fragment](changes/README.md), `changes/<name>.<kind>.md`, with kind
`breaking`, `feature` or `fix`. Invisible work (internal refactors, moving
authority between compiler phases, tests, documentation, plans) needs no
fragment, or an `internal` one, or the `Release-Impact: internal` trailers.
A release cut (`scripts/cut_release.py`) assembles pending fragments into one
CHANGELOG section and the next `VERSION`; only its `Release-Cut:` commit
changes `VERSION`, so concurrent pull requests never collide on a version.

## Outcome Priority

- Substantial compiler, language, runtime, or library work must name the
  user-facing program, API, or workflow it unlocks.
- Prefer the smallest coherent vertical slice through the applicable compiler,
  library, tooling, documentation, and test layers. Infrastructure-only work
  may also establish the general optimization architecture needed for efficient
  systems programs; a pre-existing benchmark regression is not a prerequisite.
- Treat 1.0 as a soft, revisable goal meaning a full-featured language ready
  for systems programming, not as a horizon used to defer essential
  capabilities. Preserve GTI's accepted safety and phase-authority rules while
  pursuing that goal.

## Runtime Performance Requirement

- Runtime performance is a first-class design and delivery requirement, not
  optional follow-up work after feature completion. Design language facilities,
  IR, failure paths, library representations and allocation policy for efficient
  successful execution from the outset.
- Architectural reasoning about unnecessary work, abstraction boundaries and
  missing general optimization support is sufficient to justify performance
  work. Do not require a benchmark, proxy speedup or user-reported regression
  before designing or implementing that support. Name the affected operation
  families, expected cost model and correctness obligations instead.
- Measurement validates results; it is not permission to begin. For changes
  affecting generated execution, validate representative optimized workloads
  and report runtime, allocation, code-size and relevant build/memory costs.
  Do not claim speedups without evidence or parity between different contracts.
- A material runtime regression fails performance acceptance unless the owner
  explicitly accepts the documented tradeoff. Passing correctness tests or
  opening a follow-up issue does not waive that requirement. Preserve safety,
  unsafe obligations, defined failure and phase authority; performance does not
  authorize unchecked safe APIs or nominal compiler exceptions.
- Follow [ADR 012](docs/decisions/012-outcome-first-systems-readiness.md#runtime-performance-requirement-2026-10-09).

## Precompiled Libraries And Build Speed

- Build speed and library reuse are requirements like runtime performance.
  A package ships its checked bodies, per-function facts and machine code so
  its users neither check nor compile them again, and an edit re-analyses
  only what it changed.
- Every language feature must work, and stay precompiled, when its code is in
  a package that another package calls. A new syntax node, body-derived fact
  or lowered LLVM construct is not done until the compiled body codec, the
  package code exporter and the checked package records handle it; when one
  does not, the build silently falls back to source.
  [implement-language-feature](.codex/skills/implement-language-feature/SKILL.md#keep-features-precompilable)
  names the three places.
- `build-release/gti-test --package` proves it: each single-file run case
  builds as a precompiled library and a client calling it. Pull-request CI runs
  new and modified cases this way; the daily slow tier runs them all and fails
  when a change makes clients compile more library code from source. A case
  that cannot pass yet carries `//@ package-fails: <reason>`; never weaken it
  silently.

## General Semantics Before Client Exceptions

- Separate the motivating library type or workload from the language rule that
  enables it. State the rule without naming a particular `std::*` type, and
  prove it with an unrelated user-defined type whenever the rule is intended to
  be general.
- A bounded first slice may deliberately support fewer shapes, but its boundary
  must be structural and recorded as such. Do not accumulate nominal compiler
  exceptions for individual views, ranges, callbacks, containers, or other
  public wrappers.
- For ownership, borrowing, and callable work, identify the shared semantic
  facts being extended: origin place or places, access mode, permitted escape
  boundary, loan endpoint, and transfer/drop behavior. Semantics owns those
  facts; HIR and MIR preserve or verify them; the backend must not rediscover
  them from representation.
- Before adding a new path, audit overlapping special cases. A generalization
  should remove or subsume them. If it cannot, explain why the new behavior is
  a distinct semantic family rather than another client-specific exception.
- Compiler-private capabilities remain appropriate only when ordinary GTI
  cannot express an invariant safely. Bind those capabilities by trusted
  declaration identity; never make a public standard-library spelling the
  source of language meaning.

## Memory Safety Proofs

Safe GTI must not compile into code that reads freed or changed memory. The
borrow checker accepts a borrow only when it can prove it safe.

- When a proof fails, reject. Do not add a case that treats an unknown owner,
  unknown contents, an unresolved call or an unmodeled store as safe. The MIR
  carrier flow records unknown facts as unknown (`std::nullopt`), never as
  empty, and a consumer must not skip a check because a fact is unknown. Some
  checks still accept unknown facts today. Treat each such case as a
  correctness bug.
- A trusted exception says some code needs no proof: a compiler-trusted
  operation, a type treated as unable to hold a borrow, a skipped instruction,
  or a summary that claims completeness. A new one, or a wider existing one,
  needs a written justification next to it and a regression test that checks
  the limits of the exception.
- Before merging a change that accepts previously rejected programs or changes
  what the checker treats as proven, add compiler regression tests for the
  intended acceptance and for nearby cases where an owner can be freed, moved
  or changed while a borrow is still live. Check that the compiler rejects
  each invalid case. Cover relevant paths through helpers, interfaces, lambdas,
  globals, moves and packages. Prefer generated variations when they provide
  broader coverage than a few hand-picked cases. Ask an independent reviewer
  to derive cases from the change and the language rules before reading the
  author's reasoning. Have them look for missing checks, invalid assumptions
  and gaps in the test coverage.
- A memory-safety bug found along the way is filed as an issue with the
  `bug` label and a reproducer, even when it is unrelated to the task.

## Constexpr Evolution

- Before extending `constexpr`, `static_assert`, compile-time branches, or any
  other constant context, read the `L-CONST-01` evaluator direction in
  [`docs/plans/implementation-sequence.md`](docs/plans/implementation-sequence.md#l-const-01-remaining-bounded-compile-time-programming).
  Treat the current semantic AST interpreter as implemented staging, not the
  desired place to duplicate each new runtime execution rule indefinitely.
- Distinguish semantic authority from the execution engine. Semantics still
  decides whether an operation is permitted in a constant context and consumes
  the resulting `ConstantValue`; this does not require program execution to
  remain implemented inside semantic analysis.
- Audit whether the requested slice can move the applicable function,
  constructor, control-flow, place, or aggregate behavior toward a verified
  body-local MIR constant-evaluation profile. Reuse MIR operations and typed
  identities rather than creating an unrelated CTFE bytecode or another type
  system.
- Preserve phase timing. `if constexpr`, static assertions, array extents, and
  value-generic arguments can shape semantic analysis before complete program
  HIR/MIR exists. Do not move evaluation after completed semantics without a
  staged or query-driven design that resolves that dependency.
- A bounded interim AST-evaluator addition must identify why MIR-backed
  migration is not coherent in the same slice, retain deterministic resource
  limits and source diagnostics, add compile-time/runtime differential evidence
  where runtime execution exists, and record the remaining migration work. Do
  not leave two permanent execution rules for the same operation.

## Repository Boundaries

- `include/gti/`, `src/compiler/`: frontend, semantics, HIR, MIR,
  optimization, and backend contracts.
- `include/gti/driver/`, `src/driver/`: reusable compilation, project,
  artifact, and native-toolchain orchestration.
- `src/cli/`, `src/lsp/`: protocol and presentation entry points.
- `stdlib/`, `runtime/`: source-defined library policy and narrow host/runtime
  facilities.
- `tests/`, `examples/`: regression coverage and executable language examples.

Nested `AGENTS.md` files may add directory-specific rules. None currently
override this root guidance.
