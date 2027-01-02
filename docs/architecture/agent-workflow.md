# Agent Implementation Workflow

Status: Repository automation and the owner's implementation-task contract.

Canonical `origin` is `https://github.com/lang-gti-official/gti.git`. GitHub
owns branches, PRs, issues, CI and toolchain releases; Gitea keeps only the
reference website and the `gti add` package registry, and its `gti-lang/gti`
`main` is frozen. Gitea-era instructions in
historical notes or pre-cutover worktrees do not select the current host. For a
preserved worktree, consult the primary checkout's current `AGENTS.md` and
skill, and invoke its helper with `--repo <task-worktree>`. Preserve live runs
and follow the explicit [record-rehosting contract](#hosts-and-records); never
overwrite their identity.

Define completion by the requested engineering outcome. Reviewable changes
may land independently. Continue through prerequisites and their production
consumers when the request spans several changes. The helper tracks the PR
handoff separately. A verified PR can enter a rollup, register for GitHub
merge-when-ready or join the merge queue. After integration, `sync` advances
the primary checkout and `cleanup` removes the integrated task's branches
and worktree. This makes the user's local installer
consume integrated work. Review-only, PR-only, local-only and installation
instructions override the appropriate default.
`AGENTS.md` provides standing authorization; the `agent-workflow` skill supplies
agent procedure and `finish-release` supplies version/publication policy.

## Feature proposals and planning

New feature designs live in
[lang-gti-official/rfcs](https://github.com/lang-gti-official/rfcs), separate from
compiler implementation and release CI. A request to plan, design, or propose a
new GTI capability uses the [plan-feature skill](../../.codex/skills/plan-feature/SKILL.md).
The owner's standing instruction authorizes creating or updating a draft RFC
and publishing a draft proposal PR there. This applies to language, standard
library, compiler architecture, and tooling features. Do not leave the requested
proposal only in the conversation or add a competing design under `docs/plans/`.
Explicit discussion-only, local-only, no-publication, or destination instructions
take precedence.

Select the workflow by intent, not the word "plan" alone:

| Request | Default outcome |
| --- | --- |
| Plan a new macros feature | Draft RFC and draft proposal PR in `rfcs` |
| Revise an existing feature proposal | Update that RFC through its proposal PR or a new update PR |
| Plan implementation of an accepted RFC | Task-specific approach and acceptance evidence linked to the RFC |
| Plan a bug fix or review an existing design | Normal task planning or a read-only review; no automatic new RFC |
| Brainstorm here, keep it local, or do not publish | Follow that restriction; no proposal publication |

Search the RFC index and open proposal PRs before drafting. Read that
repository's `AGENTS.md`, `CONTRIBUTING.md`, and template, then use its generator,
metadata, numbering, and index checks. Verify statements about current GTI
against source and tests. Link relevant specifications, ADRs, historical plans,
and issues; keep proposed semantics, unresolved questions, and implementation
evidence distinct. Designs retain GTI's ownership/safety, phase-authority,
LLVM-first, and performance requirements.

Publish the draft in the RFC repository, record the proposal PR backlink, and
report its links, status, and unresolved decisions. Its document checks are
independent of GTI's compiler build, merge queue, and release pipelines; do not
register a compiler task merely to publish an RFC. A planning request alone
does not authorize merging the proposal, accepting its design, or implementing
it. Even a merged draft is only stored documentation. Acceptance requires an
explicit owner/delegated-maintainer decision recorded under the RFC repository's
rules, and implementation/release claims require their own evidence.

The [plan archive](../plans/archive/README.md) preserves historical evidence.
Derive the approach from the goal and the current code. Keep task scope and
validation evidence with the task or PR. Document shipped behavior in
`docs/language/` and `docs/architecture/`, and durable rationale in
`docs/decisions/`, linking the RFC where relevant. An explicit implementation request still follows the normal
implementation lifecycle; this routing does not impose a new RFC gate on every
bug fix or already authorized change.

## Bounded output, analysis and waiting

Execution efficiency protects time and context without weakening design review,
defined safety, performance acceptance, or necessary validation. No fixed limit
on reasoning depth or the number of reviews applies. A new counterexample,
unproven invariant, alternative representation, or performance/maintainability
concern can justify revisiting a decision without an external code change.
At meaningful checkpoints retain the question, findings and remaining proof
obligations, so reconsideration builds on earlier work rather than loses it.

### Output and evidence

Routine tool/log responses must fit within 200 lines and 16 KiB, including
aggregated nested calls. Keep raw command output and structured reports under
the normal local/remote evidence contract; expose exit status, pass/fail/skip
counts, source identity and paths first. Fetching remote results still obeys
the separate bundle-retention/truncation limits below. Display limits never
justify altering tests, cutting off a command, hiding failures, or describing
truncated evidence as complete.

For saved logs use the read-only, byte-and-line-bounded tail viewer:

```sh
python3 scripts/bounded_log.py /absolute/path/build.log
python3 scripts/bounded_log.py /absolute/path/test.log --lines 100 --max-bytes 16384
```

Its defaults are 40 output lines and 8 KiB; hard ceilings are 200 lines and
16 KiB, including its header. It reads only a bounded tail, also handling huge
single-line JSON and invalid UTF-8 without flooding context. It does not modify
the file. Success means the excerpt was read, not that the recorded test passed.
Regression coverage is `bounded_log` / `python3 tests/bounded_log_test.py`.

Locate failures with scoped searches and inspect the relevant span/excerpt.
If larger inspection is necessary, state the question and use focused chunks
or structured projections; never dump whole session histories, ignored-file
inventories or directory trees by default. Activated skill instructions must
be read completely, using chunks if needed. For canonical manuals, use the
documentation index and headings to select the sections that own this task.
Do not re-read unchanged material solely because a process is quiet.

### Live operations and checkpoints

Keep a compact ledger in existing task/PR notes or temporary state, containing
acceptance obligations, resolved decisions/open questions, exact source/base
and compiler/build/platform identities, commands/results/log paths, and live
session or remote run IDs. This is operational state, not another canonical
architecture document. On compaction/resumption recover that state and pending
operations before launching anything again; re-read instructions when required
or changed, and revisit unresolved work.

Resume/wait on the same process or run. Prefer product session/thread waits or
managed detached remote runs; use interruptible waits no longer than 60 seconds
at a time. Begin remote status checks at 30–60 seconds and back off to 2–5
minutes if unchanged, using bounded interruptible waits between checks. Poll
one authoritative status source, not repeated SSH tails, process lists, Git
state and document reads together. Keep user updates concise; report meaningful
progress, failures, required decisions, or a materially changed schedule.

Quiet output or a normal build-window queue is not proof of a hang or a blocker.
Use the command's timeout, elapsed time and liveness/progress evidence before
investigating a stall. Never reclaim a live peer's slot or duplicate an active
validation run. Independent useful analysis may proceed while tests run; when
only an external result remains, wait rather than manufacture additional review.
These rules do not discourage deep review, counterexample searches or fixing
newly discovered obligations.

Reconcile near the final validation boundary. If main advances during a run,
retain its exact-head evidence and inspect the upstream delta after completion.
Then select fresh validation for the reconciled clean published head/base.
Every affected, previously failed and required broad/platform gate still runs;
uncertain interaction risk calls for broader checks, not optimistic omission.
Do not relabel earlier results or override the helper's identity checks. When
cost or duration grows materially, explain the cause, evidence obtained and
remaining work to the user; efficiency does not authorize reduced correctness.

## Sidebar task titles

Each agent keeps its own chat's sidebar title aligned with its current task.
At task start, use a short, specific description such as `Fix LSP test-target
diagnostics`; replace it when beginning a different task. Use the client's
chat-title control (for example, `set_thread_title` targeting the current chat)
when available. If unsupported, report that limitation in the task update and
continue; a missing UI control is not an implementation blocker. Do not claim
an unsuccessful rename succeeded or rename another agent's chat for this rule.

On successful delivery, use `Complete — <task>`. Normal implementation delivery
includes required validation, PR integration and local-main synchronization;
explicit PR-only/local-only requests retain their requested boundary. Until
then, use an honest status when useful, such as `Validating — <task>`,
`Handed off — <task>`, `Blocked — <task>` or `Cancelled — <task>`, rather than
`Complete`. Update titles at task/status transitions, not on every poll.
Sidebar labels aid navigation; PRs, commits and retained evidence remain the
authoritative work inventory and verification record.

## Task identity and operations

`scripts/agent_workflow.py` uses Python's standard library and Git. One task
owns a unique branch, a separate worktree and one PR. The branch carries the
agent client's prefix: `claude/` from Claude Code, which marks its shells with
`CLAUDECODE=1`, and `codex/` from every other client. `start` names the branch
`<prefix><task>-<8 hex>` unless `--branch` gives one, and every command accepts
either prefix, so either client can resume a task. Two automation-owned names
keep `codex/`: the auto-revert bot's `codex/revert-<pr>-<sha10>` and degraded-mode
batch branches `codex/<batch>`. The worktree
must lie outside the primary checkout: `start` refuses nested paths, including
Claude Code's managed `.claude/worktrees/`, so such clients let `start` create
the task worktree elsewhere. GitHub PRs and published commits are authoritative
inventory; token-free JSON records under the common Git directory's
`gti-agent-workflow/` retain operation state and recovery pointers. They are
shared across worktrees, never committed, and contain no credentials. HTTP
redirects are refused. Canonical fetch and push URLs are both checked before
credentials or code are sent.

Metadata operations hold a short atomic directory lock
(`gti-agent-workflow/lock`, with PID/time in `owner.json`); a waiter polls for
up to thirty seconds and then reports the owner. An interrupted lock must be
inspected before its exact directory is removed; the helper never removes a
live lock. `verify` holds the lock only while it records the attempt and the
result. Its checks run inside a `suite` slot of the shared build window below,
so a peer's `start`, `status`, `checkpoint` or `cleanup` never waits on a
validation run. The merge queue serializes integration across machines, so no
local race with other tasks needs closing. Nothing locks ordinary editing.

| Command | Result |
| --- | --- |
| `start <task> --title <text> [--worktree <path>] [--branch claude/<name> \| codex/<name>] [--adopt]` | Fetch main, create or register a clean worktree, publish its branch; rediscover a PR after the first meaningful commit. |
| `checkpoint <task> [--message <text> --paths <files...>]` | Commit explicitly scoped paths or publish an existing clean commit; create a draft PR on the first meaningful checkpoint. |
| `reconcile <task>` | Merge current main into the task branch to resolve a conflict, preserve conflicts for resolution, invalidate old validation and publish. |
| `verify <task> --checks-file <json>` | Record the attempt, release the lock, execute nonempty argv arrays without a shell inside a build-window `suite` slot, then record passing focused checks against the published clean head. An advancing main does not void them. |
| `verify <task> --focused --checks-file <json>` | For a checked automation-only or source-only GTI stdlib diff, run owning checks directly and record scope `automation` or `source-stdlib`; refuse compiler/native/build changes and remote use. Actual broad workloads still use the window. |
| `finish <task> --body-file <text> [--pr-only] [--no-rollup]` | Publish the final PR description, mark ready, verify identities and the `main` ruleset. A rollup-eligible PR is labelled `rollup=maybe` (`rollup=always` when automation-only) and waits for the rollup bot (phase `rollup`); a Risk-system or `--no-rollup` PR is labelled `rollup=never` and registers native GitHub merge-when-ready with an expected-head guard. Required PR checks/reviews may still be pending (phase `awaiting-ci`); GitHub enters the queue automatically once they pass (phase `queued`). Both states are completed contributor handoffs. Once merged, it synchronizes local main. PR-only stops ready for review. |
| `sync <task>` | Confirm merged-head/merge-commit reachability, or the rollup bot's proof for a member it closed, and fast-forward primary main, preserving unrelated local edits. Never push to a backup. |
| `rehost <task> --pr <number>` | Explicitly bind a schema-2 GitHub or schema-3 Gitea task to its migrated GitHub PR when the PR head carries the task's published tree; move a clean worktree onto the identical rewritten commit and preserve the original record. Refuse live verification. |
| `cleanup <task>` | After confirmed merge/sync, remove a plain clean worktree with no ignored files and delete only unchanged integrated branches. |
| `abandon <task> --reason <text>` | Publish the final checkpoint and close its PR with a reason, preserving branch and worktree. A task with no PR whose branch holds no commits beyond `origin/main` has nothing to preserve. Its clean worktree and branches are removed and the reason is recorded. |
| `status [task]` | Read task records and current remote PR state. |
| `protection [--configure]` | Audit, or establish the owner-approved `main` ruleset: pull requests, the merge queue (six entries built concurrently, up to five all-green entries merged per build, a two-hour check timeout) and the `CI gate` check required; no force pushes, deletion or bypass actors. |

Checkpoint paths are literal files, including exact identities for deleted
files: Git pathspec magic, deleted-directory prefixes, directory/root staging,
and pre-existing staged work cannot silently include another task's changes.
New task starts reject any already-published branch/PR identity. First publication
uses a compare-and-create lease, so a concurrently created branch is preserved.

`--repo <checkout>` precedes the command when invoked elsewhere. Credentials
come from `GH_TOKEN`/`GITHUB_TOKEN` or the authenticated GitHub CLI
(`gh auth token`), read per run and never stored. A worktree never needs its
own credential file. Both fetch and all push URLs of `origin` must be exactly
`https://github.com/lang-gti-official/gti.git` before credentials or
publication are used. Authenticated API requests never follow redirects.

## Hosts and records

Policy revision (2026-10-29): canonical source, PRs, issues and CI moved to
GitHub `lang-gti-official/gti`, and toolchain releases follow. Gitea keeps only
the reference website and the `gti add` package registry; the Gitea `gti-lang/gti` `main` is frozen with an empty merge allowlist.
Publishing to GitHub rewrote commit identities only (author, committer and
tagger), so every tree is identical while every commit ID differs; the owner
retains the old-to-new map outside the repository.

New helper records use schema 4 and `host: github`. Gitea-era schema-3 records
show `legacy-gitea`, and older records `legacy-<host>`, without contacting an
API using their old numbers. Schema-2 GitHub records also refer to the earlier
repository history and PR numbers, even when their URL names this repository.
To move either a schema-2 GitHub or schema-3 Gitea task, publish its branch to
GitHub with the same identity rewrite, open its PR, and run
`rehost <task> --pr <number>` once its live validation has finished. The helper
requires the PR head to carry exactly the task's published tree, saves the
unmodified original record under task evidence, moves a clean worktree whose
head is the published head onto the identical rewritten commit, and records
both identities. Focused evidence bound to old commit IDs is dropped and must be
recorded again with `verify`. A running `verifying` record refuses rehosting,
and `start --adopt` cannot silently replace either kind of migrated PR.

## Storage selection

`AGENTS.md` owns the [Mac mini policy](../../AGENTS.md#mac-mini-storage-preference).
`scripts/agent_storage.py` implements it without creating directories during
availability probes. On Darwin hosts whose normalized hostname contains
`macmini` (including `Lukes-Mac-mini.local`), it resolves the existing
`~/Documents/External-projects` path strictly. The target must be a writable
folder under a mounted `/Volumes/<volume>` on a different device from home.
Missing/dangling links, internal folders, unmounted volumes, and unwritable
folders use the internal default. Other hosts are unchanged.

`start` accepts an omitted `--worktree`; new tasks choose external
`gti/worktrees/<task>` or `<primary-parent>/gti-worktrees/<task>`. Explicit
locations and existing task records are preserved. Build directories remain
relative to that checkout. A client unable to create a managed worktree at
this location should use `start` rather than silently selecting internal disk.

The mini runner profile enables `prefer_external_storage`. New runs resolve
storage **on the remote execution host**, before recording the connection,
and pin the resulting absolute root in their run record. `--root` or
`GTI_REMOTE_ROOT` disables preference for that request; other profiles retain
their configured roots. The selected `window_root` remains the configured
fallback root, so old/internal and new/external runs share the same semaphore.
Status without a run ID reports both roots; status/fetch/cancel/clean with an
ID always use that run's recorded connection. External roots cannot be
recreated beneath an absent mount. Local upload snapshots also prefer external
`gti/scratch`, with normal temporary-directory cleanup. No existing worktree,
installed toolchain, or active run is migrated. Result retention, ownership
markers, symlink rejection inside managed roots, and cleanup rules are unchanged.

## Build window

`scripts/build_window.py` is the shared, counted semaphore for heavy local
work. Three concurrent full CTest runs on one machine have stretched a
one-minute test to seventeen minutes and made timing-sensitive LSP tests
flake, so every worktree and session of a repository shares one window:

```sh
python3 scripts/build_window.py --kind suite -- ctest --test-dir build-release -j 12 --test-load 12 -LE slow
python3 scripts/build_window.py --kind build -- cmake --build build-release -j 8
python3 scripts/build_window.py --status
```

A suite may use every core of this 12-core host, but `--test-load 12` stops
CTest from starting another test while the load average is at or above twelve.
An idle host therefore runs the suite at full width, and the suite backs off
while the window's builds or other sessions' work load the machine. CTest
charges a multi-worker case suite its reserved processors against `-j`; at
`-j 6` those reservations, not test durations, bounded the full suite's wall
time.

A `suite` slot wraps a whole or broad CTest run or a standalone harness
matrix; a `build` slot wraps a whole `cmake --build`. Focused checks (`ctest
-R '^name$'`, one harness fixture, a single-file `gti` compile) run directly.
The defaults are one concurrent `suite` slot and two concurrent `build` slots.

| Setting | Flag | Environment | Default |
| --- | --- | --- | --- |
| suite slots | `--suite-slots N` | `GTI_BUILD_WINDOW_SUITE_SLOTS` | 1 |
| build slots | `--build-slots N` | `GTI_BUILD_WINDOW_BUILD_SLOTS` | 2 |
| poll interval | `--poll-seconds S` | `GTI_BUILD_WINDOW_POLL_SECONDS` | 5 (at most 60) |
| wait limit | `--timeout-seconds S` | `GTI_BUILD_WINDOW_TIMEOUT_SECONDS` | wait indefinitely |
| storage | `--dir <path>` | `GTI_BUILD_WINDOW_DIR` | `<git common dir>/gti-build-window` |

Flags take precedence over the environment. The storage directory lives under
the Git common directory (`--repo <checkout>` selects which one), so it is
shared by every worktree, never committed, and holds no credentials. Each
slot kind has its own subdirectory, `suite/` or `build/`, and each holder owns
one JSON file there named `<pid>-<token>.json` recording `pid`, `time`, `kind`,
`command` (argv), `cwd` and, for helper validation, the `worktree` and
`checks`. The count-and-claim step is serialized by a short `lock` directory
with its own `owner.json`; it is normally held for milliseconds and reclaimed
when its owner has exited. A live owner is never reclaimed because of age;
an absent/unreadable owner gets a one-minute initialization grace period before
reclamation, so peers cannot steal the gap between `mkdir` and owner publication.

Acquisition polls with a bounded sleep. While waiting it prints, on standard
error, which processes hold the slots, with their pids, start times and
commands, and repeats that line when the holders change or once a minute. A
slot whose recorded pid no longer exists is reclaimed automatically before
the count is taken. The wrapper forwards interrupt and terminate signals to
the wrapped command, waits for it, releases the slot and exits with the
command's status (128 plus the signal number when the command was killed), so
Ctrl-C never leaks a slot. The window is advisory coordination between
cooperating agents, not a security boundary. Owner liveness uses
`os.kill(pid, 0)` on POSIX. Windows cannot test liveness without extra
dependencies, so there a slot is never reclaimed automatically; `--status`
reports the recorded owner and the file to delete by hand.

Local `verify --checks-file` acquires a `suite` slot around its checks and records them in the
slot file, so helper validation and ad hoc suite runs queue behind each
other. Builds that the checks need should be run beforehand through a `build`
slot. The environment variables above apply to the helper too.

<a id="mac-mini-remote-runs"></a>

## Remote build/test hosts

`scripts/remote_runner.py` is repository automation, not a second compiler or
driver. It sends a disposable source snapshot to a trusted SSH account, runs
exact build/test argument vectors, and brings evidence back. It requires
Python 3.9+, Git and SSH locally; each host additionally needs CMake, Ninja and
the repository's native build dependencies. Ubuntu profiles use the local
`tailscale ssh` client, which validates the server's advertised node host key
through the Tailscale coordination server ([Tailscale CLI](https://tailscale.com/docs/reference/tailscale-cli)).
Tailscale authentication/policy must already permit `root` access. The Mini
uses its Tailscale address with ordinary SSH and its existing keys/host
verification. Neither transport disables host-key checks or changes SSH
configuration.

Three named presets are available; saved connection overrides live only under
the Git common directory:

| Runner | Connection | OS / declared capacity | Default build / test workers |
| --- | --- | --- | --- |
| `mini` | `lukeh@100.103.38.120` | macOS; observed host CPU count | half CPUs / all CPUs |
| `ubuntu-6` | `root@100.77.66.96` | Ubuntu; 6 vCPUs, 13 GB RAM | 3 / 6 |
| `ubuntu-8` | `root@100.81.111.76` | Ubuntu; 8 vCPUs, 13 GB RAM | 3 / 6 |

Selection is explicit, not automatic failover or test sharding: inspect
`status --all`, then choose an idle appropriate host. Tests in the `darwin`
set need macOS evidence; Linux proves the rest once. `run --platform Darwin` or `--platform Linux`
rejects a mismatched selection before uploading; the worker also verifies the
required platform before executing steps. Configure validates the actual OS.

From any task worktree, configure once (settings are shared in the Git common
directory, not committed):

```sh
python3 scripts/remote_runner.py --runner mini --host lukeh@100.103.38.120 configure
python3 scripts/remote_runner.py --runner ubuntu-6 configure
python3 scripts/remote_runner.py --runner ubuntu-8 configure
python3 scripts/remote_runner.py hosts
python3 scripts/remote_runner.py status --all
python3 scripts/remote_runner.py run --target gti_unit_tests --ctest-regex '^gti_unit_tests_[0-9]+$'
```

For a compiler feature, build the compiler and applicable test targets in the
**same run**; binaries do not persist for a later run. For example:

```sh
python3 scripts/remote_runner.py --runner ubuntu-6 run --target gti --target gti_optimizer_tests --ctest-regex '^optimizer_foundation$'
python3 scripts/remote_runner.py --runner ubuntu-8 run --full-suite --detach
python3 scripts/remote_runner.py run --full-suite --detach
python3 scripts/remote_runner.py status
python3 scripts/remote_runner.py status run-<32-hex-digits>
python3 scripts/remote_runner.py fetch run-<32-hex-digits>
python3 scripts/remote_runner.py cancel run-<32-hex-digits>
```

Omit `--target` to build all targets. `--ctest-regex` and `--full-suite` are
exclusive; zero matching tests is an error. Default CMake configuration is
`Release`; `--build-type` also accepts `RelWithDebInfo` and `MinSizeRel`.
The configured cache is checked before building. Extra options use
`--cmake-arg=-DNAME=value`. On macOS the wrapper prepends Homebrew's bin
directory and supplies the Homebrew LLVM directory when present. Otherwise it
discovers LLVM through `llvm-config --cmakedir`. The Mini retains normal CMake
compiler selection. The Ubuntu profiles select `/usr/bin/gcc-14` and
`/usr/bin/g++-14`: Ubuntu 26's newer default GCC 15 and Clang 21 currently expose
warning-as-error failures in the compiler sources. No warning is suppressed.
`--cc`/`--cxx` override the profile defaults and can be saved by `configure`;
remote `CC`/`CXX` take precedence over those defaults, and explicit
`--cmake-arg=-DCMAKE_CXX_COMPILER=...` arguments are applied last. Custom steps
retain their exact toolchain arguments. Remote
Python is `/opt/homebrew/bin/python3` on the Mini and `/usr/bin/python3` on
Ubuntu (`--python` overrides it).
Global options precede the subcommand. `--repo` selects another worktree;
`--runner` takes precedence over `GTI_REMOTE_RUNNER` and the saved default.
`--host`/`--root`, or `GTI_REMOTE_HOST`/`GTI_REMOTE_ROOT`, override the selected
profile; `--transport ssh|tailscale` selects the client. Existing single-host
settings migrate on the next configure, preserving their endpoint, paths and
default. `configure` saves only that named host without changing the default;
`configure --default` changes it explicitly. Metadata updates are serialized so
concurrent configuration cannot lose a peer's profile. Custom names can be
registered with `--runner NAME --host USER@HOST` and the applicable paths/client.
Saved settings also retain the original flat connection fields for the selected
default, allowing older task worktrees to keep using the Mini during an update.
Saved host overrides take precedence over preset changes. The explicit Mini
configure command above updates an existing LAN-address configuration too.
Detached runs retain their recorded endpoint; configuring a new default does
not rewrite their connection records.

### Opt-in Google Spot pilot

`--runner gcp-spot` is a development-runner pilot, not a compiler backend,
CI gate or default. `scripts/gcp_spot_runner.py` wraps the same snapshot,
executor and result path. Local hosts and their selection are unchanged.
The checked-in example is disabled and expired. Offline planning never invokes
Google or creates resources:

```sh
python3 scripts/gcp_spot_runner.py --policy scripts/gcp_spot_policy.example.json plan
```

**Owner setup:** use a dedicated Google project. Verify in the billing console
that the account is still an **unupgraded Free Trial**, and check credit expiry
and currency. Remaining credits alone are not proof. The BillingAccount API
does not supply a reliable trial-status field; a short-lived owner
acknowledgement is deliberate, not an automatic proof. The helper never upgrades
billing, changes quotas, creates IAM/networking or falls back to on-demand VMs.
Trial quotas may prevent the chosen profile; do not automatically upgrade.

Prepare a versioned Ubuntu x64 image with Python, Git, CMake, Ninja, GCC/G++ 14,
the required LLVM/native dependencies, OpenSSH and Google guest/OS Login agents.
It must publish its public SSH host keys in the `hostkeys/` guest attributes.
The controller needs the Google Cloud CLI already authenticated; the helper
does not run login or download service-account keys.
Put no provisioning credentials in the image. Configure a private subnet with Private
Google Access and SSH ingress restricted to IAP. Grant the controller reviewed,
project-scoped VM/disk lifecycle, subnet/image read, guest-attribute read, OS
Login and IAP tunnel permissions, plus read access to the linked billing
account/project. Workers have **no service account and no public IP**. No NAT,
always-on controller VM or shared cache disk is provisioned. Image, storage and
network setup can have costs of their own.

Copy `scripts/gcp_spot_policy.example.json` outside the repository to
`~/.config/gti/spot-runner.json` (or select `--spot-policy PATH`). Set the actual
project, billing account, account email, controller hostname, zone, versioned
image and subnet. Review conservative all-in pricing in the billing currency,
including compute, boot/image storage, networking and request/setup overhead.
`hourly_ceiling_micros` and `per_run_extra_micros` are **owner-entered ceilings,
not fetched price quotes**. Example numbers are not advertised Google prices.
One currency unit is 1,000,000 micros. Pricing and trial acknowledgements must
cover the lease and expire within seven days. Only the named controller host
may provision; copied checkouts/policies do not create another allowed pool.

Phase one admits one concurrent VM, E2 standard 4/8 vCPUs, at most 100 GiB boot
storage, a 90-minute VM lifetime and a 60-minute job timeout. The job leaves at
least 15 minutes of lifecycle headroom. Daily allowance is at most 5 currency
units and lifetime trial allowance at most 20; lower values are valid. Every
attempt reserves the entire VM lifetime rounded up, plus overhead. Successful
deletion does not refund the allowance. UTC days reset the daily subtotal,
never the accumulated trial allowance.
An independent pilot cap permits at most two attempts per UTC day and eight
attempts in total (at most 12 VM-hours), even if price estimates are wrong.
These counters also never refund or reset automatically. After enablement:

```sh
python3 scripts/remote_runner.py --runner gcp-spot run --target gti --target gti-test --target gti_lsp --ctest-regex '^gti_test_ui'
python3 scripts/remote_runner.py --runner gcp-spot status
python3 scripts/remote_runner.py --runner gcp-spot clean
```

Only foreground runs with explicit targets/steps are admitted; there is no full
suite, detached mode, cloud-first selection or retry loop. The journal under
`~/.local/state/gti-spot-runner/` is shared across clones/worktrees, locked across
processes and written before creation. It is pinned to one project/account and
currency. Do not delete it to reclaim space or reset limits. Missing/corrupt
history, unresolved creation or failed cleanup blocks admission. This is a
cooperating-tool allowance, not a security boundary against an operator with
Google credentials or permission to edit the journal. Entire-state deletion or
restoration from an old backup can reset its history; it is persistent state,
not a disposable cache. Missing history is detected while its pool marker remains.

Creation requests a provider-enforced maximum runtime, Spot termination action DELETE,
no automatic restart and an auto-deleted boot disk. Returned resource facts are
verified. The runtime cap is independent of the controller's wall clock; the
journal's UTC expiry is a conservative reaping deadline, not a reason to restart
or renew a VM. IAP SSH uses provider-fetched guest host keys, never disabled host-key
checking, and explicitly disables agent/port forwarding. Normal completion, errors, cancellation and SIGTERM attempt VM/disk
cleanup and verify absence before releasing the slot. A lost insert response
is quarantined even when a list currently shows no VM: absence cannot prove an
in-flight creation will not finish. An operator must reconcile that ambiguity;
never erase the record. `clean` reaps expired confirmed leases, or a selected
run ID explicitly. Cleanup verifies resource ownership, not merely a prefix.

**Commissioning remains required:** tests create no paid resources. The owner
must exercise success, cancellation, preemption and lost-controller scenarios,
verify actual deletion/billing and retain receipts. Provider expiry survives
client failure, but `clean` is not an independently scheduled cloud janitor.
Normal results are fetched before deletion; preemption, SIGKILL or controller
loss can lose results. Durable off-worker results, an independent orphan
reaper, live pricing/cost reconciliation and a multi-host provisioning broker
are prerequisites before three workers, retries, detached runs or cloud-first
selection. Ordinary budget alerts are delayed, not a Compute Engine hard cap.

Google references: [trial rules](https://docs.cloud.google.com/free/docs/free-cloud-features),
[Spot lifecycle](https://docs.cloud.google.com/compute/docs/instances/spot),
[VM expiry](https://docs.cloud.google.com/compute/docs/instances/limit-vm-runtime),
[budget limits](https://docs.cloud.google.com/billing/docs/how-to/budgets),
[IAP/host-key security](https://docs.cloud.google.com/solutions/connecting-securely).

All runs use one window **per host**, not their isolated Git directories. The
Mini's is `/private/tmp/gti-remote-runner/window`; Ubuntu uses
`/tmp/gti-remote-runner/window`. The authoritative `build_window.Window` uses
two build slots on macOS, one on Linux, and one suite slot on each. This is a
server-side OS policy shared by all clients. The 13-GB VMs intentionally do not
stack two compiler builds. Configure/build take build slots; test steps take
suite slots. Mini builds default to half the CPUs; Ubuntu caps default build/
test workers as above. CTest uses the actual host CPU count for `--test-load` to
back off under concurrent load. `--jobs` and `--test-jobs` override command
parallelism, not slot counts. On a dedicated
Mini, `--jobs 12` can use its full 12-core build capacity. Agents should inspect
`status` before increasing parallelism. Manual heavy commands on a host must
use the **same directory and counts**; for the Mini:

```sh
GTI_BUILD_WINDOW_DIR=/private/tmp/gti-remote-runner/window python3 scripts/build_window.py --kind build -- cmake --build build-release -j 6
GTI_BUILD_WINDOW_DIR=/private/tmp/gti-remote-runner/window python3 scripts/build_window.py --kind suite -- ctest --test-dir build-release -j 12 --test-load 12 -LE slow
```

On Ubuntu, set `GTI_BUILD_WINDOW_DIR=/tmp/gti-remote-runner/window` and
`GTI_BUILD_WINDOW_BUILD_SLOTS=1`, keeping `GTI_BUILD_WINDOW_SUITE_SLOTS=1`.
Different hosts can independently hold their own build/suite slots.

The snapshot contains tracked working files and nonignored untracked files,
including edits and deletions. Ignored build trees and Git configuration/hooks
are not copied. `.git`, `.env` and `.env.*` paths are excluded under any spelling
that a case-, Unicode-normalization- or HFS-insensitive filesystem treats as
the same name. **Committed
history is transferred in a Git bundle and is not redacted**: do not use this
runner with secrets in history or other nonignored source files. A symlink is
sent as a symlink with its original relative target, never as a copy, when
that target resolves inside the snapshot to a file or a directory of snapshot
files. Resolution follows chained links before any `..`, over the snapshot's
own entries. Absolute, escaping, dangling and ignored/excluded targets are
rejected, as are targets over 1023 bytes, loops and chains longer than the
32 links macOS follows. Also rejected are entries reached through a symlinked
directory, names that fold together on such a filesystem (`A`/`a`, composed and
decomposed accents), and names or targets with code points that the running
Python's Unicode database does not assign. A newer filesystem's case tables may
fold those code points together. Each link's target is part of the snapshot hash. The
worker accepts symlink entries only in the source archive. It applies the same
checks to every entry before writing, and refuses any `.git` or `.env` spelling. It
creates links after all files, so nothing is written through one. It then confirms
that each link resolves, through the kernel, to the expected file inside the
run directory. Submodules, special files and
snapshots above 512 MiB are rejected rather than silently building different
sources. Snapshot reads pin the root and traverse every directory relative to
checked descriptors without following symlinks. A regular file is read only
after its descriptor matches the recorded device, inode, type, size, mode and
timestamps; reads stop at the recorded size plus one byte to detect growth.
One checked lexical parent descriptor is reused for adjacent entries; eviction
closes it, while expected directory identities remain available for final
namespace checks. Descriptor use stays bounded independently of tree depth.
The root, directories, files, symlink targets and tracked deletions are
revalidated after creating the Git bundle. Unsupported nofollow primitives
fail closed. This detects identity and metadata changes, rather than promising
an atomic view of arbitrary concurrent same-inode writes. Retry once edits
settle. Evidence records original HEAD, working-tree
status, a hash of the exact snapshot, commands, elapsed time and exit status.
Submitting an uncommitted snapshot is useful during iteration but does not
replace the lifecycle's exact head/base validation before integration.

`run` normally waits and fetches automatically, returning the build/test exit
status. `--detach` prints the run ID immediately. The worker survives SSH/client
disconnection; reconnect with `status`/`fetch`. Ctrl-C requests cancellation.
Before submission, the client records the run's named host and full token-free
connection under `<git common dir>/gti-remote-runner/runs/<run-id>.json`.
`status`, `fetch`, `cancel` and `clean` for that ID use its recorded connection
even after the default, environment or saved profile changes. Conflicting
explicit connection options fail instead of contacting the wrong host. Legacy
IDs without a record still use the selected profile; select their original
host explicitly. Records remain local recovery metadata after fetching.
Cancellation and the default three-hour deadline (including window waits,
overridable with `--timeout` in seconds) stop the command process group before
releasing its slot and cleaning its files. Commands must not intentionally
daemonize into an unrelated process group; this is trusted build automation,
not a sandbox for arbitrary untrusted programs.

Results default to `<git common dir>/gti-remote-runner/results/<run-id>/`;
`--results <directory>` overrides the location. They include `report.json`,
`request.json`, command/worker logs and CTest's `Testing/` evidence. Logs are
bounded to 32 MiB total, at most 8 MiB per file, keeping the tail;
`truncation.json` identifies truncated files. Binaries are not exported. Fetch
validates/extracts locally **before** deleting remote evidence. A failed fetch
leaves remote results retrievable; it never overwrites existing local results.

Every run uses a marked directory below
the selected root's `runs/run-<32-hex-digits>`. Source, build, upload
and staging files are deleted **before completion**, on success, failure,
timeout and cancellation. Only a small result bundle, state and worker scripts
remain until fetching; fetching deletes the whole run directory. Terminal state
is published once, as the worker's final filesystem write, so fetching can safely
remove results immediately after observing completion. Unfetched
results expire after 24 hours. Each remote action sweeps only marked inactive
runs; after a crash/reboot, it also recovers abandoned uploads/workers after a
60-second launch grace period. Active workers/recorded children are never
swept. Crash recovery is serialized across agents. Cleanup is not a scheduled
background service: following a power loss or SIGKILL, the next runner command
performs recovery. Use `clean` to trigger that sweep; `clean <run-id>` explicitly
discards a finished run's results without fetching. It refuses active runs and
cleanup errors. Unmarked/pre-existing directories and other users' worktrees
are never deleted. Small shared connection/window metadata intentionally stays.

For non-CMake harnesses or custom multi-step validation, `--steps-file` replaces
the default configure/build/test sequence with a JSON array such as:

```json
[
  {"name":"configure","kind":"build","cwd":"source","argv":["cmake","-S","{source}","-B","{build}","-G","Ninja","-DCMAKE_BUILD_TYPE=Release","-DLLVM_DIR=/opt/homebrew/opt/llvm/lib/cmake/llvm"]},
  {"name":"build","kind":"build","cwd":"source","argv":["cmake","--build","{build}","--target","gti","--parallel","6"]},
  {"name":"fixture","kind":"suite","cwd":"source","argv":["python3","tests/my_fixture.py","{build}/gti"]}
]
```

These are argument arrays, not shell strings; `{source}` and `{build}` are
substituted with isolated absolute paths. Commands run in the indicated
directory. Custom plans remain responsible for optimized GTI compilers,
correct test inputs and evidence. Do not nest `agent_workflow verify` or another
`build_window` acquisition for the same slot inside a step: the wrapper already
holds that slot. To validate a published task through the normal PR lifecycle
without occupying a laptop suite slot, use:

```sh
python3 scripts/agent_workflow.py verify <task> --remote-steps-file /absolute/path/plan.json
```

Prefix that command with `GTI_REMOTE_RUNNER=ubuntu-6` or `ubuntu-8` to use a VM
without changing other agents' shared default. Each invocation submits one
plan to one host; split independent plans explicitly when using several hosts.

The helper submits that plan through the runner, retains results under its
local task metadata, and checks success and source identity before binding
validation to the clean published head and current upstream base. Remote HEAD
and Git status are recorded again after checks, before cleanup; a plan that
changes source cannot validate the published commit. Changes to
either head/base still invalidate evidence. Failed remote runs cannot authorize
integration. Publication still uses `agent_workflow finish` after reviewing the
retrieved evidence; the remote worker never publishes or installs.

## Integration and validation

The first branch push can contain no changes; draft creation waits for a real
commit because unchanged branches cannot form meaningful PRs. PRs are created
as GitHub drafts; creation verifies that state. `finish` applies the final
title, marks the PR ready for review and verifies the draft state cleared. An
interrupted PR-create request is
recovered by branch lookup before another create. Head and base repository identities must both be canonical GTI, so a
similarly named fork branch cannot be adopted or modified. Closed task branches
are not reused.

Checkpoint publication is distinct from validation. The agent selects suitable
checks using the owning skill and `verify-change`, with optimized compilers
and cross-phase evidence; new tests follow [Writing Tests](../../AGENTS.md#writing-tests). Verification records are operational
evidence, not a security attestation or a replacement for code review. Each
record includes executed commands, head, base and time. Any changed commit or
dirty source requires verifying again; an advancing main does not, because the
merge queue validates the combination. Failed checks never mark the task ready.

For fixes, record the parent failure for the intended reason. Bound
resource-exhaustion reproduction and record the concrete reason when the
parent failure cannot be reproduced. Check execution, cleanup, and rejection
where applicable to code-generation changes. For an assigned integration
failure, reproduce only the failing tests. The designated integrator's
remote batch procedure below covers degraded-mode validation.

Follow the [UI test guide](../../tests/ui/README.md) for fixture placement,
directives, budgets, and runner usage. Use one behavior per fixture and start
source fixtures with a `// ` line describing the proof. Use the narrowest
import and exhaustive rejection annotations. Run changed fixtures with
`build-release/gti-test <path-or-substring>` and review any `--bless` diff.
New-style tests need no CMake, ownership, or inventory registration. A
justified removal or downgrade of an expectation in a compiler PR needs a
reason on a `- expectations:` line in its `Validation:` block.

`finish` hands the PR to a rollup (below) or registers native GitHub
`enablePullRequestAutoMerge` with `expectedHeadOid` equal to the validated head.
A branch that moved before registration is refused. GitHub owns the durable
wait for required checks/reviews and automatic entry to the required queue;
no agent polling loop, scheduled waiter or CI bypass is needed. `awaiting-ci`
means GitHub confirmed that intent, not that CI passed. `status` reports live
`remote_integration` (awaiting-ci, queued, not-requested, or head-changed) without
rewriting historical validation. Lost responses can be retried without duplicate
requests; a refused/unconfirmed request is an error, not completion.

The expected-head guard applies at registration. A later direct push by a
writer can retain GitHub auto-merge intent, so task authors must publish through
`checkpoint`/`reconcile`: before pushing a changed head they disable auto-merge,
dequeue if necessary, confirm cancellation, and invalidate previous verification.
Failure to confirm cancellation prevents publication. `--pr-only` also withdraws
intent. New work after a confirmed merge belongs to a new task. The `main` ruleset requires
pull requests, the merge queue and the `CI gate` status check, denies force
pushes and deletion, and has no bypass actors, administrators included. The
queue builds each candidate on the current `main`, runs the bounded gate
(build and fast checks on both platforms) and merges it only if `CI gate`
passes; it removes a failing PR and rebuilds the entries behind it. The
complete suite runs after integration on each main head
(`full-validation.yml`); a red main is reported in the `main-broken` issue and
is fixed forward or reverted, and no channel selects a main commit full
validation has not passed. A run red only because required jobs never got a
hosted runner (cancelled with zero steps executed) is not reported:
`validation-retry.yml` re-runs those jobs once when it is the newest run of
main, and the re-run attempt's own verdict and report decide. A job that
executed any step is never retried; a superseded or second starved attempt is
reported like any failure. When the failure is a test that ran and failed and one
merge carries the blame, `auto-revert.yml` can revert that merge through an
ordinary queued PR ([automatic revert](#automatic-revert-of-a-red-main)). The last handoff record stays `rollup`, `awaiting-ci` or `queued` until refreshed;
GitHub owns the transition and failures/conflicts still need repair. Once GitHub reports
the merge, and `sync` (or a repeated `finish`) then advances local main. Do not force a merge
or bypass a server rule. Release workflows run after integration and need not
finish before local installation. VERSION follows normal repository policy;
workflow-only automation does not change the packaged compiler version.

The sanitizer jobs below run in `sanitizers.yml`, daily on the nightly commit,
not in full validation (see "Primary Targets" in `verification.md`). The
sanitizer jobs retain per-case outcomes and durations. Missing, stale, failed
or timed-out case evidence fails the gate.
The compiler sanitizer job builds only the targets of its library subset
(which includes the `gti_unit_tests_<i>` shards, the compiler-API checks) and
`gti_test_ui`, whose instrumented `gti-test` run analyses the `tests/ui`
and `tests/project` cases; this avoids filling runner disks with unexecuted sanitizer binaries.
The LLVM backend sanitizer job runs the backend's test binaries and its cheap
control harnesses (`GTI_LLVM_SANITIZER_TESTS` in `sanitizers.yml`) in the
same sanitized tree under the LLVM-only backend policy. The `llvm_*` execution
harnesses compile and run dozens of programs each; under ASan they cost 20-30
hours of test time in total (measured 2026-11-03: the thread, placement and
memory execution harnesses alone took 41-68 minutes each on six cores), and
several bound their compiler subprocesses at a fixed 90 seconds that no timeout
scale reaches, so they remain native integration gates. Any archive that `gti`
links into a generated program is built uninstrumented in a sanitized tree
(`gti_program_component` in CMake: the runtime archive and the cleanup oracle
component): such archives are linked by the host toolchain, and runtime code
inside a generated program is sanitized through the driver's instrumentation
plan, which recompiles the runtime units with matching flags. Building `gti`
also builds the Tree-sitter grammar module, so a tree that built only its
tests' targets can still stage the `gti_toolchain` install component.
This avoids assigning the entire lifecycle suite to one library shard without
removing sanitizer coverage or increasing timeouts. Runner termination still
fails the sanitizer verdict; this scheduling change does not claim to repair host loss.

## Risk-based batch validation

The risk tiers below select how broad a change's focused checks must be. The
batch commands that follow are the degraded-mode path: in normal operation each
PR goes through the merge queue, which runs the bounded gate; post-integration
full validation runs the complete suite on the merged result.

Per-change validation establishes that a patch fixes its motivating problem
and preserves the affected rules. Integration validation establishes that the
selected patches work together. Neither an ICE symptom nor a short diff is a
low-risk classification. The plan names the invariant and its affected users.

| Tier | Changed invariant | Component evidence before admission |
| --- | --- | --- |
| T1 | Confined recovery, diagnostic or otherwise narrow behavior | Meaningful regression, owning tests, affected cross-phase checks, compiler smoke |
| T2 | Shared semantic, generic, ownership or lowering behavior | T1 plus relevant subsystem suites and supported boundaries |
| T3 | System, layout/ABI/runtime, lifecycle or optimizer invariants | T2 plus explicit platform, runtime/performance and other applicable acceptance gates |

For an independent isolated change, the affected invariant and consumer graph
determine completion coverage, not patch size or tier alone. An isolated LLVM
lowering slice that leaves frontend semantics, MIR/LoweredProgram contracts and
C++ emission unchanged can complete with its backend execution/rejection,
dependency, driver, ABI, installed-consumer and required platform/performance
checks. It does not automatically require unrelated C++ runtime matrices or
an all-target build/full CTest run. Record the untouched boundaries and why the
selected gates cover the change. Shared-contract or cross-cutting changes need
broader consumer coverage; full integration/release campaigns and the combined
batch protocol below retain their explicit full-suite requirements. This is
test selection, not permission to skip an affected, failed or mandatory gate.

[`tests/ownership.toml`](../../tests/ownership.toml) is the shared source for
this selection. It maps source paths to their owning (T1) and consumer (T2)
CTest tests and marks `shared` and `system` risk; `system` areas (ABI/layout,
runtime services and allocation, CMake/toolchain, CI and release workflows,
test infrastructure) validate alone and are never combined with other
changes. It is the one source the planner, PR CI and reviewers share: the
verify-change planner selects from it, CI's workflow regression job
validates it (as the `test_ownership_map` entry of the `tree-consistency`
label), and reviewers check a change's evidence against it. Its
selection is a lower bound that the author extends from the changed
invariant. `tests/ownership_map_test.py` keeps it complete: every tracked
source file has an area or a stated reason, and the `test_ownership_map`
CTest requires every named test to be registered. A new test under `tests/ui/`,
`tests/lsp/`, `tests/project/` or `tests/unit/` needs no map entry: the
directory-walking `gti_test_ui` entries (`gti_test_ui` and its `tests/ui`
shards `gti_test_ui_<i>`) and the `gti_unit_tests_<i>` shards own them.

The compiler-smoke execution covers scalar control flow and owning strings in
a vector at O0/O3. The GTI executable itself is always optimized. Each plan
also includes `gti_test_ui`. Shared semantic/IR/representation/runtime
paths have a script-enforced T2 floor; analysis may always raise the tier.
Tier selection is reviewable policy, not a proof inferred from filenames.

A regression should fail for the intended reason on a known-bad revision,
pass with the patch, and pass on the combined candidate. Preserve the original
command, source identity, failure and log. When historical binaries are
unavailable or reproduction would be unsafe, state the concrete reason and
retain existing evidence. Use time/memory bounds for exhaustion cases; never
reproduce an OOM without a guard. Code-generation fixes also check execution,
cleanup and relevant source rejections rather than only disappearance of an
ICE. Existing safety, platform and runtime-performance requirements still apply.

### Component admission

Publish the task as a draft PR, reconcile current main, and configure a separate
optimized CMake tree. Write a temporary JSON plan, for example:

```json
{
  "tier": "T2",
  "rationale": "Preserve cleanup publication for this newly supported MIR shape",
  "regressions": ["owning_regression"],
  "owning": ["owning_suite"],
  "cross_phase": ["related_runtime"],
  "broader": ["optimizer_conformance"],
  "targets": ["gti_owning_tests", "gti_optimizer_conformance_tests"],
  "platforms": ["darwin"],
  "reproduction": {
    "revision": "0123456789012345678901234567890123456789",
    "command": ["old-gti", "repro.gti", "--emit-cpp"],
    "failure": "GTI-B0001 at the original conditional receiver",
    "log": "/absolute/path/original-failure.log"
  }
}
```

These test/target names illustrate the schema; select real exact CTest names.
`cross_phase` may be empty only with a nonempty `unaffected` explanation.
T2/T3 require `broader`. `reproduction` may instead contain exactly one
`exception` explanation. Optional `additional_checks` is a list of argv arrays
for the applicable non-CTest tooling, native/platform or performance gates.
Optional `platform_tests` maps declared platforms to test names that only apply
on those hosts (a name appearing there is scoped even when also in `regressions`).
`platform_checks` similarly maps platforms to extra argv commands. This keeps,
for example, mandatory macOS native tests out of Linux's required inventory
without weakening the macOS obligation. Admission itself must run a regression
on a declared platform. All unscoped tests/checks remain required everywhere.
Do not include credentials. Every declared gate is executed; plans are not
permission to omit required checks. `platforms` lists hosts on which the
combined full campaign must pass; CI's Linux native/sanitizer jobs are additional
server gates, and macOS evidence is required only for the `darwin` test set.

```sh
python3 scripts/agent_workflow.py batch enroll my-fix \
  --plan /tmp/my-fix-checks.json --build /absolute/optimized-tree
python3 scripts/agent_workflow.py batch status
```

Admission rebuilds the selected targets plus `gti`/runtime, checks the source
directory and host optimization in CMakeCache, rejects missing/disabled tests,
runs the exact selection and smoke, and rejects skipped required results. T1
selections run directly; T2/T3 subsystem coverage uses the shared suite window.
Evidence is retained under the common Git directory's
`gti-agent-workflow/batch-evidence/<task>/<head>/`, including logs and JUnit.
The admission binds head/base, plan and platform requirements. The original
failure log is represented by its SHA256 in the portable plan, not uploaded.

The result is **ready for integration**, not fully verified, merged or released.
An attached PR-body marker makes CI report incomplete integration even if
someone marks it ready manually; the helper independently refuses direct
component integration. A changed source must be reconciled, published and admitted
again. `batch withdraw <task> --reason <text>` clears an unassigned admission
for normal independent validation; it does not authorize a partial merge.
Withdrawal requires a draft PR so marking it ready starts independent CI.

### One bounded combined campaign

A designated integrator selects one to eight admitted task names explicitly.
Collect ready work for at most ten minutes, visible in `batch status`; start
earlier when useful, including a single ready fix. Do not wait for unfinished
features or add unadmitted PRs. One active batch at a time prevents agents
starting duplicate combined campaigns. Other agents keep implementing and
performing focused checks while that batch runs.

```sh
python3 scripts/agent_workflow.py batch prepare fixes-oct23 \
  --tasks first-fix second-fix --worktree /absolute/new-candidate
python3 scripts/agent_workflow.py batch verify fixes-oct23 \
  --build /absolute/candidate-release-tree --jobs 4
python3 scripts/agent_workflow.py finish fixes-oct23 --body-file /tmp/batch-pr.md
```

Prepare creates a normal task branch/PR and merges exact original commits.
`.gti-validation/batches/<batch>.json` records the starting main, each original
task/PR/head, and its plan. Records already integrated into main are immutable.
Member conflicts stop with the candidate and original branches preserved;
review the invariant, resolve and commit, then `batch resume <batch>`. The
membership cannot silently move to a newer PR head. A member's unpublished
commits also prevent selection.

Full verification rebuilds the whole optimized candidate, executes every
registered CTest without a selection filter, requires every component's exact
tests and smoke to be present and passed, and executes additional gates once
per distinct argv command. Nonrequired platform skips remain explicit evidence;
they are never reported as passes. A focused or incomplete report cannot stand
in for a full result. Reports are bound to the clean published head and main
base; all declared platforms must have evidence for that same pair. Retain an
old run if main advances, inspect the delta, reconcile near the acceptance
boundary and obtain the affected/required fresh evidence. Never relabel the
old run or repeatedly restart it while it is still running.

Remote verification uses `batch verify <batch> --remote-steps-file <plan.json>`
with the normal remote runner. Configure its separate optimized build first
in that plan. Include a source-directory suite step whose argv is
`["python3", "scripts/validation_checks.py", "full", "--build", "{build}",
"--base", "<exact-current-main-sha>"]`. The remote snapshot carries Git history
but no `origin/main` ref, so the explicit base SHA is required. The worker owns
the remote shared window; its complete source identity and structured full
result are checked before platform evidence is recorded. No installation occurs.

When a combined test fails, retain the report and identify the patch owning
the violated invariant. That owner repairs it; another agent may help after
establishing intended behavior, not by weakening unrelated expectations. To
remove a suspect patch, publish the current source, use
`batch release <batch> --reason <text>` and prepare a new explicit selection.
Release closes the unsuccessful batch while preserving its branch/worktree
and returns its members to the queue. Do not erase conflict work to release it.

Normal `finish` refuses component admissions and requires full platform evidence
for batches; the combined PR then still passes through the merge queue. An
umbrella merge preserves all original commits. GitHub need not mark included
PRs merged:
component `sync` verifies the committed membership manifest, exact original
head/admission, every required platform's accepted combined proof, the umbrella
PR's real merged state and both heads' main reachability. Only then it closes
the original PR with an explicit umbrella/merge link, recording
`integrated_via_batch` without pretending its remote state is merged. Normal
cleanup repeats that proof. Heuristic merged detection and manual-merge
overrides are not enabled to fake a provider state. The primary checkout
and release policy remain the normal completion boundary; there is no backup push.

### Required CI and the merge queue

Owner policy revision (2026-10-29): CI is the required integration gate, and
contributors no longer run the complete suite. This supersedes the 2026-10-23
advisory-CI policy. `.github/workflows/ci.yml` reports one required check,
`CI gate`, from a job that depends on every other job:

| Event | Mode | Jobs the gate requires |
| --- | --- | --- |
| `pull_request` (ready) | full | lint (formatting, release version, Tree-sitter), workflow regressions, and `fast` on macOS arm64 and Linux x64 (`feedback-fast` on both; runner/project/editor/example/unit baselines plus every source-test shard on both platforms, with four `fast-ui` jobs per platform reusing the native build; then the PR's declared T0/T1 tests the gate did not just run, on macOS only those in the `darwin` set) |
| `pull_request` (draft) | draft | lint and workflow regressions only; a draft cannot enter the queue |
| `merge_group` | full | lint, workflow regressions, system-LLVM native builds and all fast source-test partitions on Linux x64 and macOS arm64 on the exact candidate. Enterprise capacity enables macOS by default (`GTI_QUEUE_MACOS` defaults to `true`); an explicit `false` is an outage override, under which macOS combination failures are caught after integration. The gate requires exactly the scheduled platforms and every test partition |
| `workflow_dispatch` on main | full | the same bounded gate on both platforms, for recovery |
| `push` to main, or `workflow_dispatch` (`full-validation.yml`) | full | post-integration full validation, one concurrency group per commit (every push starts at once and is never cancelled or replaced by a later push; a repeated dispatch of one commit waits), so runs finish in any order and tip admission, nightly selection and the `main-broken` report order results by main's ancestry: production packaging and installed checks, bundled-release `integration` shards (Linux over the per-commit inventory, `--test-set full`; macOS over the `darwin` set, `--test-set darwin`; both leave out tests labelled `slow` and run runtime harnesses at `-O0`); its `Full validation verdict` and retained packages are the nightly/beta/train evidence, a failure opens the `main-broken` issue, and the run refreshes `tests/ci_test_durations.json` (artifact `ci-test-durations`) for shard balancing |
| `schedule` daily, or `workflow_dispatch` (`sanitizers.yml`) | sanitizers | the compiler `sanitizers`, the LLVM-backend sanitizers and the thread sanitizer on the commit the `nightly` tag names (or a dispatched commit on main or a `beta/*` line); its `Sanitizer verdict (<commit>)` is release-train evidence for cuts and promotions, and a failure on the nightly commit opens its own `main-broken` issue. It never blocks the queue or nightly |
| `schedule` daily, or `workflow_dispatch` (`slow.yml`) | slow tier | on the same commit: the `slow`-labelled tests at `-O0` and `-O3` (`--test-set slow`, `darwin-slow`) and an `-O3` re-run of every per-commit runtime harness that follows `tests/backend_modes.py` (`--test-set o3`, `darwin-o3`); its `Slow tier verdict (<commit>)` is the other half of the release train's daily evidence, and a failure on the nightly commit opens its own `main-broken` issue. It never blocks the queue, nightly or `tip` |
| PR or merge group | source-stdlib | lint, workflow regressions, source-library owners and consumers, declared PR regressions and native smoke on both platforms using an admitted full-CI compiler; merge groups also package the new source library |
| PR or merge group | lsp | lint, workflow regressions and the `lsp` lane on both platforms: the adapter rebuilt against an admitted full-CI compiler SDK, registered LSP/editor consumers, declared PR regressions, native smoke and installed checks; merge groups also package the complete toolchain with the reused compiler's provenance |
| PR or merge group | automation | lint and workflow regressions only |
| PR or merge group | component | always fails: a batch component cannot merge directly |

Security scanning is independent of the integration gate. `.github/workflows/codeql.yml`
scans Actions, C/C++, JavaScript/TypeScript, Python and Rust on main pushes,
pull requests, weekly and on dispatch. It uses pinned actions and no-build
extraction, preserving the previous default-setup language coverage; generated
C/C++ code is not covered by this mode. Main scans are not cancelled by newer
pushes. Only the analysis job can upload security results, checkout credentials
are not retained, and cache access is disabled. Default setup stays disabled to
avoid duplicate analysis. A successful scan is evidence of analysis, not an
assertion that the source contains no vulnerabilities.

The restore-only beta, sanitizer and slow-tier workflows explicitly set
`cache-mode: read`. This restricts their cache tokens even for trusted scheduled
or dispatched runs; selecting a restore-only action alone does not restrict a
job's token. Their existing main/beta source-admission checks still apply.

Enterprise runner capacity (2026-11-19) replaces the former five-macOS-runner
assumption. Each platform builds once in `fast`, runs feedback and the
runner/project/editor/example/unit baselines, and uploads the four native
tools needed by source tests. On macOS their exact transitive non-system dylibs
and licenses travel with them, rewritten and signed using the production runtime
bundler; a consumer never depends on matching Homebrew versions. Four `fast-ui` jobs per platform configure the same
CTest inventory without compiling, verify and restore those tools, then execute
disjoint partitions of all `gti_test_ui_<i>` entries. There is no rotating macOS
subset. The gate rejects failed, missing, duplicate or inconsistent partition
reports; artifact and report identities bind to the candidate SHA, workflow run,
platform and producer attempt. GitHub's failed-job retries may reuse successful
artifacts/reports from earlier attempts of that exact run and SHA; future
attempts and cross-run evidence are rejected. Archives have a fixed regular-file
inventory and per-file checksums, with no archive-path extraction. Packaging and
restoration require the recorded Release/system-LLVM/C++-backend-off profile. These short-
lived CI tools are not production archives or nightly evidence.

Full validation uses 12 Linux and 6 macOS integration shards plus its separate
production packaging jobs. The daily tier uses 6 Linux slow shards, 2 Linux O3
shards, 2 macOS slow shards and 2 macOS O3 shards. Shard evidence still proves
complete coverage. Per-runner memory-based build/test limits remain unchanged;
Enterprise concurrency distributes work across machines, not extra compiler
threads on one machine. The queue retains its six concurrent candidate builds,
leaving headroom for PRs, full validation and daily jobs within the 50-macOS-job
capacity. Publication concurrency remains serialized to protect channel state.

Full-validation concurrency is grouped by commit SHA, with no three- or five-run
cap. Each main head can validate concurrently within the organization's runner
quota: up to 500 standard jobs total, including at most 50 macOS jobs. One full
matrix uses up to 13 Linux and 7 macOS workers for packaging and integration,
plus lightweight planning and reporting jobs. Packaging starts one complete,
resource-budgeted build so Ninja can schedule the native driver alongside other
dependencies; a separate driver-object preflight would serialize that work
before the rest of the build. Installed-toolchain tests and all integration
shards still gate publication.

`validation_checks.py shard` executes one cost-balanced shard of a test set.
The frozen C++ backend is separated from default builds, tests and CI
([ADR 031](../decisions/031-native-llvm-backend-foundation.md#c-backend-separation-2026-11-10));
its tests and `cpp-backend.yml` were removed on 2026-11-16
([test-suite redesign](../plans/archive/test-suite-redesign.md)), and no test builds
or runs it. Harness mode tables come from `tests/backend_modes.py`: LLVM at
the levels `GTI_TEST_LLVM_LEVELS` selects, `O0` by default. The shard runner
sets it per test set (`TEST_SET_LEVELS`): `O0` for `full` and
`darwin`, `O0,O3` for the slow sets and `O3` for the re-run sets. The `slow`
CTest label is assigned in one place, `gti_slow_test_patterns` in
`tests/TestThroughput.cmake`; the per-commit sets exclude it, and
`merge-shards`/`ci-gate` still prove each platform ran its per-commit
inventory exactly once. `slow.yml` proves its own sets the same way with
`platform:test-set` keys.
Long aggregates (`allocator_raw_audit_independence`) are
also registered as per-suite or per-source entries; a sharded run executes the parts and
skips the aggregate (`SHARDED_AGGREGATES`), so the same cases run spread
across workers instead of one 16–54-minute test ending a shard alone. Every registered test carries
its observed duration as a CTest `COST` ordering hint from
`tests/ci_test_durations.json` (`tests/TestThroughput.cmake`), which
`validation_checks.py durations` refreshes from JUnit reports, keeping the
maximum.

The bundled LLVM/Clang objects that production packaging and the shards need
are prebuilt once per toolchain definition by `llvm-prebuilt.yml` (on changes
to `CMakeLists.txt`, `cmake/`, the toolchain and cache scripts, weekly, and on
dispatch) and saved as a `main`-scoped ccache keyed by those inputs, never by
commit; validation runs only restore it, and the integration shards no longer
wait for packaging. `cache.yml` warms the native and sanitizer profiles the
same way and is never cancelled by a newer push, so the instrumented warm can
finish once. No validation run saves a cache: per-commit keys were unreachable
by later runs and evicted the reachable entries from the 10 GB cache.

`validation_checks.py ci-mode` classifies the candidate from its diff. A
conservative automation-only diff (docs and the workflow scripts with their own
tests) runs the inexpensive gates; CMake, compiler tests, runtime, packaged
scripts, release packaging, integration/build workflows and unknown paths select full
coverage, so a change to an integration job is itself validated by it. Only the
explicit orchestration allowlist (`rollup.yml`, `train.yml`, `backport.yml`,
`rollback.yml`) can use automation mode. Their lint and workflow regressions
remain mandatory on both PRs and merge groups. Changes to validation routing,
batch selection or named-test sharding always select full coverage, even when
combined with an allowed workflow. Mixed candidates inherit full coverage from
any non-automation path; adding a new workflow does not automatically exempt it. The
classification step binds `github.event_path` to `GTI_EVENT_PATH` and rejects
missing or non-file payloads before running the classifier.

Source-only standard-library CI is a separate, fail-closed optimization
(`scripts/source_stdlib_ci.py`). A candidate must change `stdlib/std/*.gti` and
may accompany it with GTI fixtures/examples, registered Python harnesses,
explicit surface/census metadata, Markdown docs and changelog fragments. Changes
to compiler/runtime/native tests, CMake/test registration, ownership or validation
policy, prelude/module routing, VERSION and unknown paths retain full coverage.
Unregistered changed harnesses or fixtures with no registered consumer fall back
to full CI. Adding a new CMake test therefore deliberately takes the full lane;
extending an existing registered harness or source surface manifest can reuse.

Planning searches retained successful **full** integration builds of an ancestor
with identical native-input Git identities (including native build/configuration
scripts and VERSION). No compatible retained compiler means `mode=full`; the
first library change after a native/build change may need that baseline build.
PR-only, automation-only, failed, expired and derived source-library artifacts
cannot seed reuse. Manual main dispatches always remain full recovery builds.

The source lane verifies the exact run/attempt, source, platform, release profile
and archive checksums again before use. It replaces the entire staged stdlib,
including deletions, and verifies that the native payload is unchanged.
`GTI_REUSE_TOOLCHAIN` imports the optimized production libraries and binaries;
only test consumer targets are built. The CMake target graph rejects dependencies
that would rebuild compiler/runtime sources. Ownership-map T1 owners and T2
consumers, changed registered harnesses/fixtures, `gti_test_ui`, native O0/O3
smoke and affected example gates must execute without missing/disabled/skipped
results. This includes runtime
and rejection coverage, not compilation alone.
PR-declared tests add to this mandatory selection. Installed CLI/LSP/project and
resource checks exercise the updated packaged library without source overrides.

On a merge group, the resulting production archives retain the candidate BUILD_ID
and `share/gti/COMPILER_ORIGIN.json` (original compiler source/run/attempt and native
input digest). Their provenance repeats that origin. A successful source-library
integration can supply nightly artifacts; it is not described as a new full
compiler build. Compiler sanitizer binaries are not rebuilt: their native inputs
are unchanged, while generated-program sanitizer checks selected by the library
ownership map still run. This lane does not publish a PR as nightly.

In full integration, production packaging builds the pinned bundled LLVM/Clang
release configuration on both platforms and validates the staged toolchain
before archiving it. The integration shards reuse its object cache, with the
same bundled release configuration; the cache never substitutes for validation.
Compiler object caches use a 2 GB local ccache limit per job, separate from
GitHub's repository-wide cache quota and the runner's filesystem capacity.
The main-branch warmup builds only `gti` (plus `gti_lsp` for native profiles),
using CI's identical compile configuration; it does not link every sanitizer
test executable. It trims restored caches before compiling and removes its
scratch build tree before cache archival, leaving room for the upload archive,
and saves only when that build ran to completion. Validation runs (`ci.yml`,
`full-validation.yml`) only restore the shared main caches; `cache.yml` and
`llvm-prebuilt.yml` are the only writers. Cache misses merely recompile
objects: they never relax validation or artifact admission.

`validation_checks.py shard` builds the optimized tree, takes the
complete CTest inventory, and runs its share of a deterministic partition:
longest first onto the lightest shard, weighted by a duration table (unknown
tests take the default). Each full validation starts from the newest table an
earlier run refreshed, its `ci-test-durations` artifact, falling back to the
committed `tests/ci_test_durations.json`; its plan job shares that one table
with every shard, so all shards of a run compute the same partition. The
verdict job averages each test's stored seconds with this run's observation
and uploads the result for the next run, so the table tracks real cost
without anyone committing it. Overlapping runs never share an artifact: each
reads one completed earlier run's own `ci-test-durations` and shares its
choice under its own run's `shard-durations`, so a table never mixes the
measurements of runs still in progress. The first shard on
each platform also runs the native smoke, and the first Linux shard checks
deterministic docgen. The system-LLVM `fast` checks also run in full
integration; their Linux job retains the installed-library and process-resource
consumer checks against system LLVM. Production packages independently run
their installed-consumer checks against bundled LLVM. On Linux, the shard step
and the package's installed-toolchain step run `scripts/runner_monitor.sh`
beside their work, logging memory, swap, free disk, the largest processes and
the running CTest entries every minute (30 s in the package), because a
runner that exhausts its memory loses the shard log. Each shard uploads a report
of its head, tree, inventory and executed tests. The gate merges them and fails
unless, for each required platform, the shards are complete, disjoint, agree
on source and inventory, ran every registered test exactly once and include the
smoke, and both platforms validated the same source. Commit a refreshed table
only to improve the fallback, for example after adding many long tests.

Nightly consumes these CI-produced archives; it does not repeat compilation or
the full suite. Publication binds the complete artifact set to the successful
full CI run and attempt, exact source, platform, configuration and file hashes.
The main-only full CI dispatch provides the same evidence for commissioning or
recovery, including a main commit admitted under an explicit merge exception.
The exception itself is not release evidence. Automation-only passes produce
no production archives, and missing or expired artifacts require a new full
run rather than reuse of older binaries under a new source identity. See
[GitHub nightly publication](build-and-driver.md#github-nightly-publication).

Shards run with every test timeout scaled three times
(`-DGTI_TEST_TIMEOUT_SCALE=3`): hosted runners have 3-4 cores, against the
8-12 core hosts the bounds were measured on. A test that still times out is too
slow for its bound, not flaky.

`tests/ci_quarantine.json` lists tests that already fail on `main` and that the
queue excludes on the named platforms until their linked issue is fixed. Every
entry names exactly one registered test, its platforms, a
`lang-gti-official/gti` issue, the reason and the date. The smoke cannot be
quarantined, and every shard of a platform must apply the same exclusions. The
gate prints the exclusions it applied. Adding an entry requires review and
complete-suite evidence in addition to the ordinary fast queue checks. Add
an entry only for an existing failure reproduced on a clean `main` build. The fix for a
quarantined test removes its entry in the same change.

A ready, full-mode pull request declares its evidence in a `Validation:` block
in its body. The `T0` (reproducer or new regression) and `T1` (owning tests)
items list CTest names only; other items are prose for reviewers. A new
`gti-test` case is declared as `gti_test_ui` (a `tests/unit/` case as the shard
`gti_unit_tests_<i>` whose `gti_unit_tests --shard <i>/<N> --list` names it),
never by a per-test name; verify with `-R '^gti_test_ui'`,
which also selects the `tests/ui` shards the CI gate runs beside it.
The plan job uses `validation_checks.py declared` to parse the block and
rejects missing or malformed declarations. The `fast` job selects declared
tests by exact name when the gate's fast checks have yet to cover them.
On macOS it selects only tests in the `darwin` set. Each selected test must
be registered and enabled. The PR body is untrusted input. A name must match
the CTest name grammar and reaches CTest only as an escaped, anchored pattern.
`finish` enforces the same declaration locally and requires every declared
test to appear in the recorded `verify` selection. A test counts as selected
when a `ctest -R` or `--tests-regex` pattern matches it or a focused
validation plan names it. The merge queue runs the required fast checks on
the integration candidate. The full-validation workflow runs the complete
per-commit inventory across the required platform shards after merge.

A queue failure belongs to the change that introduced it. The queue removes
that PR and rebuilds the entries behind it, so other work keeps merging; the
owner reproduces the failing tests locally, repairs the change without
weakening unrelated expectations, verifies and re-queues. The Linux
workflow-regression job installs the reviewed toolchain
(`configure_ci_toolchain.sh` with `GTI_CI_CONFIGURE_ONLY=1`, which keeps the
preinstalled toolchains a build would delete), configures without building
and runs the `tree-consistency` CTest label: `agent_workflow` with its real,
disposable CMake/CTest batch fixtures, `repository_hosting`, the
ownership-map coverage check, the planner's tests and every other entry that
checks the tree against itself without a built compiler.

### LSP adapter CI classification

Only `src/lsp/`, `lua/gti/`, `lsp/` and `plugin/` adapter changes with allowlisted
Python LSP/Neovim harnesses and documentation/fragments may use the `lsp` lane.
`scripts/lsp_ci.py` owns this allowlist. Any shared compiler/stdlib/runtime/parser,
build, CI, test-registration or unknown path retains full integration. A missing
full-CI ancestor SDK or unequal shared-input identity also selects full CI.
Contributors still record focused owning evidence and submit through the normal
PR lifecycle; this lane is not a local-validation exemption. Both platform
LSP jobs must pass the CI gate: like `source-stdlib`, the lane is a mode-gated
`ci.yml` job that runs on pull requests and merge groups, never a
post-integration job. The full-CI SDK it reuses comes from `full-validation.yml`
on a main head, and `lsp.yml` publishes components after a successful `CI`
merge-group run or `Full validation` run. Reused compiler provenance is mandatory when
nightly consumes their complete packages. LSP-only evidence cannot seed another
compiler SDK. Independent component publication is detached after integration
and does not require an agent to poll publication or install anything.

### Rollups

A complete queue run is long and hosted macOS concurrency is small, so the
queue's group size is one and rollups combine compatible work instead.
`scripts/rollup.py`, run by `.github/workflows/rollup.yml` after CI completes,
every 30 minutes, on dispatch, and on an exact `/rollup` comment from a writer, composes several
green PRs into one queue entry. Only `main`'s code runs; PR content is never
checked out or executed, and merges are Git plumbing with hooks disabled.

| Label | Meaning |
| --- | --- |
| `rollup=maybe` | Default for a ready PR that is not Risk-system |
| `rollup=always` | Automation-only (docs and workflow scripts with their tests) |
| `rollup=never` | Validates alone; `finish` sets it for Risk-system diffs and `--no-rollup`, and on every rollup PR |
| `p=N` | Priority; higher goes first |
| `rollup-failed` | Bot-managed: the PR was in a failed rollup and validates alone |
| `needs-rebase` | Bot-managed: the PR conflicts with `main`; cleared once it merges cleanly |

Risk-system is a conservative path rule (`validation_checks.system_risk`),
applied to the diff and to every path any member commit touched: CMake and
toolchain files, `.github/workflows/`, `tests/CMakeLists.txt`,
`tests/TestThroughput.cmake`, `scripts/configure_ci_*`, `runtime/include/gti/`,
`runtime/src/atomic_lane.h`, `include/gti/object_layout.h` and the LLVM ABI,
layout and runtime-ABI sources. It will later read the `risk = "system"`
areas of the test ownership map.

`compose` takes open, ready PRs on `main` labelled `rollup=maybe` or
`rollup=always` whose `CI gate` passed on their current head, excluding queued
PRs, members of an open rollup, `rollup=never` or `rollup-failed` PRs, and
heads the merge queue rejected since their gate passed (the bot comments once;
push a fix or re-run the PR's CI to retry). It
orders them by priority, then the time their gate passed, then number, and
merges each exact head onto current `main` with `--no-ff`, up to six members. A
PR that conflicts with `main` is skipped and labelled `needs-rebase` with a
comment; one that conflicts only with an earlier member waits for a later
rollup. The bot never resolves conflicts. `reconcile` applies the same label
and comment to every open, non-draft PR on `main` that no longer merges
cleanly, whichever path it was on: the merge queue drops a conflicting entry
without a run, a status or a comment, and merge-when-ready never fires, so a
PR that waited while `main` moved otherwise vanishes from every pipeline (on
2026-11-03, 13 of 31 open PRs). An open rollup that no longer merges with
`main` is closed the same way, with a comment, so its members return to the
pool and the next `compose` rebuilds from current heads instead of leaving
them "busy" behind a rollup the queue would drop without a verdict. The census baselines
(one file per example under `tests/census/`)
store per-example counts only, never totals, and a recorded example fails only
when a count leaves the census budget (`tests/census_budget.py`: the larger of
five counts or five percent). A PR therefore edits a census baseline only for
an example it changes materially, and `--update` rewrites only those rows; an
added example is reported as unrecorded until someone runs `--refresh-all`.
Declarations are not recorded, because one more stdlib function changed that
count in nearly every example. Two PRs conflict there only when both move the
same example past its budget. The LLVM readiness baseline pins no provider
member count or inventory digest: the audit derives both from the tree on every
run (a pinned copy went stale whenever two PRs that each added a stdlib-surface
case or example merged in sequence, and the merge queue does not run the audit). A single eligible member enters the
merge queue alone, so it cannot wait indefinitely for a second PR. With no
eligible members it does nothing. Otherwise it commits `.gti-validation/batches/rollup-<date>-<n>.json`
(the batch manifest schema that `validation_checks.py full` checks) and opens
`Rollup of N pull requests`, labelled `rollup=never`, listing each member and
carrying a `Validation:` block whose T0/T1 items are the deduplicated union of
the members' declared tests, at most 60. Members are not batch admissions, so
each manifest plan names only the member's declared T0/T1 tests (the compiler
smoke when it declared none), records an undeclared tier as T2 and points to
the member's PR for reproduction; it claims no other evidence. A rollup
manifest does not change the CI mode its members' paths select.

`enqueue` queues a rollup once its own `CI gate` passed, pinned to its head.
`reconcile` handles the verdict. When a rollup merged, it closes every member
whose head is now reachable from `main` with a comment that records the proof
`sync` checks (a merged canonical rollup PR whose head contains the member's
exact head, with both reachable from `main`); a member with newer commits stays
open with a note. When the rollup failed (its merge-queue `CI gate` or its PR
`CI gate` failed), it labels every member `rollup-failed` with a link, queues
each one alone so the queue isolates the culprit, then closes the rollup and
deletes its branch. A queue drop without a `CI gate` verdict counts as
infrastructure and is re-queued once per rollup. A member that moves or closes
before its rollup is queued makes the rollup stale: the bot closes it and the
members return to the pool. Close a rollup PR to stop it. Bisection of a
failed rollup is future work. Every command takes `--dry-run`. The bot writes
only with its GitHub App installation token; see `.github/README.md`.

CI completion is a wakeup, not acceptance evidence. The authorization job
checks the canonical repository and CI workflow identity, and the bot executes
only `main`'s code without downloading run artifacts or checking out a PR.
It queries current PR heads and gates again before any queue operation. Failed
and cancelled CI runs also wake reconciliation; they do not qualify a PR for
integration. Admission requires the latest CI run for that exact head to finish
successfully and its own matching check suite's gate to pass; an older green
draft gate cannot substitute for pending ready-for-review validation. The
scheduled trigger remains a recovery fallback only: GitHub delivers a
half-hourly schedule sporadically (on 2026-11-03 it fired twice in a day), so
CI completion is the bot's working cadence and a dispatch is the way to force a
tick.

Automation-only and source-only GTI stdlib local owning checks may use
`verify --focused`, which checks the actual diff and does not reserve a
broad-suite slot. The source-library path requires a change under `stdlib/std/`
ending in `.gti`; accompanying GTI fixtures/examples,
Python test harnesses, explicit surface/census metadata, changelog fragments and
Markdown documentation are permitted. Compiler, native runtime, CMake and
other implementation changes cannot use that path. Its checks require a named
`tests/*_test.py` harness or CTest with one anchored exact test name, such as
`-R '^encoding_runtime$'`. Obvious native builds, shell wrappers, orchestration,
full corpus scripts and unfiltered CTest are refused. This is a conservative
selection guard, not a proof of a Python harness's workload or adequate coverage:
the agent must review actual scope, use an optimized compiler, and retain owning
positive/negative, affected consumer and performance evidence. Broad workloads
still use the shared window. An active `verify` is atomically refused on
duplicate submission; resume the recorded operation instead.

Degraded mode: if GitHub Actions is unavailable for more than four hours, a
designated integrator may validate one combined candidate with `batch verify`
on a remote runner and record that evidence on the PR. Agents never fall back
to per-PR local full suites. Do not reintroduce advisory CI or administratively
bypass a server rejection.

### Automatic revert of a red main

`auto-revert.yml` runs `scripts/auto_revert.py` when a full validation of main
completes, and on dispatch for a given run id. It is switched off by default:
unless the repository variable `GTI_AUTO_REVERT` is `true`, it writes its
decision to the job summary and, for a `revert` or `track` decision, a note on
the `main-broken` issue saying what it would have done, and nothing else. A
dispatch only writes the summary. The decision is a pure function over facts
read from the run, its latest attempt's jobs, recent full validation runs of
main, the red commit's pull request and main's history:

1. **Real failure.** The run is the newest attempt, it failed, and a required
   job (plan, release package or integration shard) failed in a test step:
   `Run this shard of the complete release suite`, `Test installed toolchain`
   or `Verify deterministic API generation`. A job that never got a runner
   (zero steps), was cancelled after starting, or failed only in another step
   (job set-up, checkout, toolchain installation, caches, artifact transfer,
   runner checks) is not evidence; neither is the verdict alone. Unknown step
   names count as infrastructure, so renaming a step can only make the bot do
   less (`tests/ci_release_test.py` keeps the names in step with the
   workflow). When `validation-retry.yml` will re-run starved jobs, the retry
   decides. A failure only in a build step (configure, build, stage, package)
   is tracked, never reverted.
2. **Do not fight a fix.** Nothing happens when a newer main commit
   containing the red one passed full validation, a commit on main already
   reverts it (`This reverts commit <sha>` or an `Auto-Revert-Of:` trailer), a
   revert PR for it is open, or the red commit is itself an automatic revert.
3. **Attribution.** The red commit must be a pull-request merge whose first
   parent passed full validation. Otherwise (a push of several queue merges, an
   unvalidated, cancelled, pending or red parent, a direct commit) it is
   tracked: a comment on (or a new) `main-broken` issue names the failing jobs
   and tests and the merges back to the last green main.
4. **Caps.** At most one automatic revert is open, and at most one is made
   per 24 hours; beyond that the failure is tracked. A merge that changes
   `VERSION` (a release cut), a revert that conflicts with current main,
   changes workflow files (the App has no Workflows permission) or fails
   `check_release_version.py` or `check_test_freeze.py` is tracked too.

A `revert` is `git revert -m 1` of the merge on current main, made with Git
plumbing and pushed as `codex/revert-<pr>-<sha10>`, whose message carries
`Auto-Revert-Of: <sha>`, `Release-Impact: internal` and a `Release-Reason:`
(no full validation of main containing the merge has passed, so no channel
carries it). It never changes `VERSION`; a fragment the merge added is removed
with it. The PR is labelled `auto-revert` and `rollup=never`, its body carries
a `Validation:` block declaring the failing CTest names as T1 for PR CI's
declared-test selection, and the bot registers merge-when-ready for its
exact head, so it joins
the queue alone once its own `CI gate` passes. It does not jump the queue:
jumping rebuilds every entry already in it, and the App's right to do so is
unverified. The original PR gets a comment with the failing jobs and tests,
the run and the revert. Newer pending runs do not hold a revert back: the
revert still passes PR CI and the queue, and a later green run of a main
commit containing the merge closes it (`withdraw`). All writes use the rollup
App token (a PR opened with `GITHUB_TOKEN` would run no CI); `GITHUB_TOKEN`
only reads, and the writing job is serialized so the caps hold.

**When your PR is reverted.** A merged PR cannot be reopened. Once the
revert has merged, bring the change back with a fresh PR from the same branch:
merge `main` into it, revert the revert commit there (otherwise Git treats
your commits as already merged and the PR changes nothing), fix the failing
tests and open the new PR. If the failure was not your change's, close the
revert PR with the evidence before it merges.

## Retired combined preview

The early combined `preview` channel is retired. Agents no longer submit
completed tasks to it, and the helper has no `preview` command, attention
notice or `preview_attention` status field. `preview.yml`, the admission,
submission, packaging and remote-publication scripts, and the
`preview_workflow`, `preview_release` and `preview_admission` CTests were
removed. The example-gate inventory that source-library and LSP CI share moved
to `scripts/example_gates.py`. Nightly, which publishes the newest commit that
passed full validation, is the early channel.

Existing task records may still carry preview fields and the metadata
directory may still hold `preview/` submission state; the helper ignores both.
The frozen `preview` branch and its GitHub release are left untouched for the
owner to delete. The CI release-version gate, the release train and release
source resolution still reject `.gti-preview.json` history, so that frozen
branch cannot reach main or a published channel by accident.

## Preservation and cleanup

Fast-forward sync leaves unrelated primary edits in place and refuses overlap.
Incoming paths are checked for untracked/ignored collisions, and Git receives
`--no-overwrite-ignore` so a newly tracked path cannot overwrite ignored data.
The agent backs up only the overlapping intended files and reconciles them
before retrying. Divergent primary commits receive a named recovery ref and
must be integrated through a separate PR; no reset or hidden merge rewrites
the primary checkout. Report merge success separately from blocked local sync.

Cleanup requires remote PR integration, local main reachability and unchanged
branch tips. Remote deletion uses a compare-and-delete lease for the merged SHA;
this is a conditional deletion, never a rewritten shared history. New source,
untracked files, unexpected commits or ignored files stop removal. Managed app
worktrees should be archived with the app after preserving needed ignored data,
then the helper can finish branch cleanup. A recovery snapshot retained by that
archive remains accessible through the chat attachment. Unmerged abandoned work
is retained indefinitely until a separate explicit disposition.

A task can have no work at all: no PR, and local, remote and worktree tips
already contained in `origin/main`. GitHub refuses a PR for such a branch, so
`abandon` retires it directly instead.
- Every check runs before the first removal. Uncommitted changes or ignored
  files stop it, and primary `main` must contain the local branch.
- It removes the worktree without force, deletes the remote branch with a
  compare-and-delete lease and deletes the local branch with `git branch -d`.
- It records the reason. A retry after an interruption skips the pieces already
  removed.
- Any unique commit, published or not, keeps the checkpoint-and-close path.

Interrupted operations are retried using the same task. Task records survive
merge rejection and sync failure. A confirmed remote merge resumes at sync;
cleanup tolerates branches already deleted. If records are lost, preserve and
adopt the published branch/worktree, rediscover the PR, and confirm the remote
merge before proceeding. Recovery adoption accepts an existing open/ready PR
even when main advanced, allowing helper reconciliation without first requiring
an unknown task to reconcile itself. Already merged tasks resume sync; lost
abandonment responses are confirmed remotely and do not republish closed work.
Server API rejections are reported without secrets.
