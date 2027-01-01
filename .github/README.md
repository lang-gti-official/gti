# GTI on GitHub

https://github.com/lang-gti-official/gti is canonical for source, branches,
pull requests, issues, CI and toolchain releases. The reference website and the
`gti add` package registry stay on Gitea; see [Gitea](../.gitea/README.md).

## Integration

Agents can push branches and open draft pull requests before CI passes. Use
`agent_workflow.py start` to publish the task branch and `checkpoint` after a
meaningful change to create or update its draft PR. Run focused validation
before `finish`; only integration into `main` waits for the required checks
and merge queue. Nightly, beta and stable publication are separate steps and
do not block contributors from submitting their work.

`main` changes only through the merge queue. The `main` ruleset requires pull
requests, the merge queue and the `CI gate` status check, denies force pushes
and deletion, and has no bypass actors. Configure or audit it with:

```sh
python3 scripts/agent_workflow.py protection --configure
python3 scripts/agent_workflow.py protection
```

`workflows/ci.yml` reports the single required check, `CI gate`:

- On a pull request: lint (formatting, release version, the old-suite test
  freeze `scripts/check_test_freeze.py`, Tree-sitter), the
  workflow regression job, which runs every `tree-consistency` CTest entry
  (the workflow and release harnesses, harness lists, allowlists,
  registration and ownership maps, manifests) from a Linux tree that is
  configured but not built, then rejects a skipped or missing entry
  (`scripts/tree_consistency.py run`), and a macOS arm64 and Linux x64 build running
  `feedback-fast` and the `gti-test` entries, with per-case JUnit reports
  uploaded as `gti-test-<platform>-<attempt>`. Linux runs `gti_test_ui`, every
  `tests/ui` shard `gti_test_ui_<i>`, `gti_test_examples` and every
  `tests/unit` shard `gti_unit_tests_<i>`. macOS, whose hosted runners are scarce, runs what differs
  on the platform: `gti_test_ui` (runner self-test, tidy, `tests/project`,
  `tests/lsp`), every `gti_unit_tests_<i>` and one `tests/ui` shard chosen from the
  commit's hash, so successive candidates rotate through every shard
  (`validation_checks.py gate-tests`, the matrix row's `gate` and `rotate`);
  full validation runs every shard and `gti_test_examples` on macOS after
  integration. The PR's declared T0/T1 tests are then re-run, except those
  the gate step just ran, and on macOS only those in the `darwin` set
  (`tests/ci_darwin_tests.json`). On Linux,
  `gti-test --changed HEAD^1` then fails a case the pull request adds or
  changes when it uses more than half its CPU limit. The daily slow tier runs
  `tests/slow` and an `--isolate` run; the daily sanitizers run the `gti_test_ui`
  entries' cases with instrumented programs. See
  [verification](../docs/architecture/verification.md). Drafts run lint only.
  A merge-queue candidate the queue has discarded stops before its build.
- On every push to main, full validation starts at once in a concurrency
  group of its own commit (`full-validation-<sha>`): a later push never
  cancels or replaces it, and only a repeated dispatch of the same commit
  waits. Runs of several commits overlap and finish in any order, so tip
  admission, nightly selection and the `main-broken` report decide by commit
  ancestry on main (a result is reported only while no newer commit has its
  own verdict). Each run's `tip` job republishes that run's
  production archives as the rolling `tip` prerelease once both platforms pass
  their installed-toolchain checks, before the integration shards finish. It
  builds nothing, never affects the run's verdict, never moves the tag back to
  an older commit, and nightly still publishes only a commit that passed the
  complete suite.
- When full validation of main is red only because required jobs never got
  a hosted runner (cancelled having executed zero steps; GitHub drops
  long-queued macOS jobs), `workflows/validation-retry.yml` re-runs those
  jobs, with the verdict and report, once, and only for the newest run of
  main; that run's report leaves `main-broken` alone. A job that executed any
  step is never retried. When only the failed jobs re-run, nightly takes the
  packages from the attempt that built them, after checking the latest
  attempt lists those very executions as green
  (`release_artifacts.py package_attempt`).
- On manual dispatch from main: full integration and production packaging,
  without PR-body declarations, for release commissioning or artifact recovery.
- In the merge queue: the same lint and workflow regression jobs, and the
  Linux x64 fast-checks build (`feedback-fast` and every `gti-test` tier) on
  the exact candidate. The macOS row runs there too only when the repository
  variable `GTI_QUEUE_MACOS` is `true`; unset or any other value means Linux
  only. Turn it on only while the plan has ample hosted macOS runners (the
  Enterprise trial's 50); turn it off (delete it or set `false`) before the
  organisation returns to a plan with few macOS runners (five on the free
  plan), where several queue candidates building at once would each take one
  from PR checks and full validation's three macOS jobs. **Trade-off with the
  switch off:** macOS coverage of a change is its own PR check (the platform
  subset above, which must pass before the PR may queue) and
  post-integration full validation (the whole `darwin` set). A macOS-only
  failure that only the combination of queued PRs causes is not caught in
  the queue: it reaches main, and full validation of that main head catches
  it, keeps nightly off that commit and opens `main-broken`. The `CI gate`
  requires exactly the rows the plan scheduled for the event (both for a pull
  request; Linux, or both with the switch on, for a queue candidate) and
  never accepts a missing, skipped or failed Linux row
  (`validation_checks.py fast_platforms`). A manual main dispatch of `ci.yml`
  runs both platforms. The `source-stdlib` and `lsp` lanes always run on both
  platforms in the queue, because they package the nightly archives for both.
- Runners: workflows use only the standard hosted labels `ubuntu-24.04` and
  `macos-26`, which are free for this public repository. Larger runners,
  runner groups and other billed features add cost beyond the plan fee and
  are not used; `tests/ci_release_test.py` (`STANDARD_RUNNER_LABELS`) fails on
  any other `runs-on` or matrix `os` label.
- Explicitly allowlisted orchestration-only PRs and merge groups run the
  inexpensive lint and workflow checks. They produce no release packages;
  publication still requires admitted release-producing integration evidence for its exact source.

The `source-stdlib` and `lsp` lanes reuse a full-CI-validated compiler SDK for
strictly allowlisted source-library or LSP/editor changes. Shared native, build,
validation-selection and unknown paths retain full CI; missing compatible SDK
artifacts also fall back to full CI. Both platform jobs and their owning,
installed and compiler smoke checks must pass. Reused compiler provenance is
retained in complete toolchain artifacts. See the canonical
[compatible LSP contract](../docs/architecture/build-and-driver.md#independent-compatible-lsp-updates).

`workflows/lsp.yml` separately extracts already-tested adapters from successful
integration packages that reached main, verifies exact source/run/attempt and
compatibility, and publishes immutable checksummed and attested component
prereleases. It neither rebuilds the compiler nor changes compiler channel tags.
Users explicitly select updates through `gtiup update lsp [channel]`; editor
startup does not install them.

Sanitizer jobs run the compiler aggregate separately from the other library
tests, allowing the long compiler and driver suites to overlap. Both jobs are
required, and each builds only its selected test targets.

Sanitizer jobs stream verbose CTest output and retain JUnit and CTest logs even
when a test fails.

Every native job builds with the reviewed runtime compiler that
`scripts/configure_ci_toolchain.sh` installs and exports: GCC 14 with LLVM 20 on
`ubuntu-24.04`, and Apple clang 21 (Command Line Tools 27) with Homebrew LLVM 22
on `macos-26`. The script fails before the build if `runtime/src/atomic_lane.h`
does not admit the compiler.

Contributors run focused checks only; post-integration full validation owns
the complete suite. A queue failure belongs to the change that introduced it.

## Nightly toolchain

`workflows/nightly.yml` runs daily at 02:00 UTC and on manual dispatch (an
optional exact main commit; by default the newest main commit whose full
validation passed). It downloads the production archives from that commit's
successful full CI run and attempt,
checks their source/platform/configuration manifest and file hashes, and
republishes the rolling `nightly` prerelease without rebuilding or repeating
the complete suite. Full CI builds `GTI_RELEASE_BUILD=ON` bundled-LLVM packages
for `linux-x64` (`ubuntu-24.04`) and `darwin-arm64` (`macos-26`), validates their
installed consumers, runs the per-commit release suite (runtime harnesses at
`-O0`, tests labelled `slow` left to the daily slow tier) and retains the
archives for 30 days. Nightly publishes one archive and
`.sha256` per platform plus
`BUILD_ID`. A commit older than the published nightly does not publish; one
that main has moved past still does. Scheduled runs skip when nothing newer is
validated; rerunning a failed publish job or dispatching the same commit can
finish an interrupted upload. Missing, expired,
mixed or mismatched artifacts stop publication; they never cause an older
compiler to be stamped with a new commit. Dispatch `ci.yml` on main to obtain
fresh full evidence when commissioning after an approved merge exception or
recovering artifacts. A merge exception itself and PR/automation-only CI are
not release evidence. The publish job alone holds
`contents: write` (plus provenance attestation scopes), is serialized, and moves
the `nightly` tag with an explicit lease. `linux-arm64` is not packaged until a
runtime-safety review admits a linux-aarch64 compiler profile in
`runtime/src/atomic_lane.h`. Stable `v<VERSION>` releases come from the release
train below, which cuts the commit this workflow published. See
[GitHub nightly publication](../docs/architecture/build-and-driver.md#github-nightly-publication).

## Release train

`scripts/release_train.py` decides; four workflows act. See
[GitHub release train](../docs/architecture/build-and-driver.md#github-release-train)
for the full contract.

| Workflow | Trigger | Does |
| --- | --- | --- |
| `workflows/train.yml` job `cut` | 09:00 UTC daily, after the daily sanitizer and slow-tier runs; cuts once per ISO week, from Monday until one lands; dispatch | cuts the published nightly once it has passed full CI with retained release artifacts, the daily sanitizers (`sanitizers.yml`) and the daily slow tier (`slow.yml`: `slow`-labelled tests at `-O0`/`-O3` plus the `-O3` re-run); opens and queues a `rollup=never` `Release-Cut:` PR with the App token |
| `workflows/beta.yml` | `push` to `main` (the queue's merge) or `beta/**` (a merged backport), daily 05:30 fallback, dispatch | builds the release cut (or the line's new tip) with its own bundled build, installed checks and full release-suite shards; publishes prerelease `v<VERSION>-beta.<K>` with provenance; creates `beta/<major>.<minor>` |
| `workflows/backport.yml` | pull requests into `beta/**` | `Backport provenance` (each commit a `cherry-pick -x` of a `main` commit; an optional final patch release cut), the release suite, `Backport gate` |
| `workflows/train.yml` job `promote` | with the train, dispatch | behind the `stable` environment: republishes the newest beta that soaked 48 h with no open `release-blocker` issue naming its version, and whose commit passed both daily verdicts, as `v<VERSION>`, byte for byte, and marks it latest |
| `workflows/rollback.yml` | dispatch only | behind the `stable` environment: `withdraw-beta` or `yank-stable`, recorded on the `release-status` branch the installer reads |

The cut job is the only train job with a secret (the rollup App's, for the
PR). Beta publication, promotion and rollback write with `GITHUB_TOKEN`
(`contents: write`): their tags, releases and status commits need not trigger
workflows. No train job forces, moves or deletes a tag, branch, release or
asset. Dispatch overrides (`min_age_hours`, `soak_hours`) exist for the owner's
bootstrap; neither waives full CI evidence for the nightly source or the
separate merge-queue evidence for the release-cut landing, and a lowered soak is
written into the stable release notes.

The beta workflow initializes the installer's `release-status` registry before
packaging/publication, even when there have been no stable promotions or
rollbacks. This is automatic, not a manual branch push. An existing registry is
validated and left unchanged, including its yank and withdrawal entries. If a
previously published beta cannot be installed because that branch is missing,
dispatch `workflows/beta.yml` from `main`: the status job also runs when beta
selection finds nothing new to build, preserving the existing release assets.

One-time owner setup, in this order:

1. Install the rollup App (section "Rollup bot"); the cut job reuses its
   `GTI_ROLLUP_APP_ID` and `GTI_ROLLUP_APP_PRIVATE_KEY` secrets and needs no
   new permission.
2. Create the label `release-blocker` (Issues, Labels). An open issue with
   it whose title or body names a version (`0.494.0`, `v0.494.0`,
   `0.494.0-beta.2`) blocks that version's promotion.
3. Create the `stable` environment (Settings, Environments, New environment):
   required reviewer yourself, leave *Prevent self-review* off so you can
   approve your own dispatches, deployment branches limited to *Selected
   branches* `main`, and no environment secrets. Promotion and rollback wait
   for its approval.
4. Wait for the first `nightly` release to exist, then enable release
   immutability (Settings, General, Releases, *Enable release immutability*).
   It applies only to releases published after it is enabled, so the rolling
   `nightly` release keeps replacing its assets and moving its tag; never
   delete and recreate the `nightly` release afterwards, or it becomes
   immutable and stops rolling. The rolling `tip` release has the same
   constraint: let full validation publish it once before enabling this. Beta and stable releases are published from
   drafts, so their assets are complete before they lock.
5. Apply the three proposed rulesets. Review them first:

   ```sh
   python3 scripts/release_train.py rulesets
   ```

   It prints a JSON list: `release-tags` (`refs/tags/v*`: no update, force
   update or deletion; creation stays open so the train can tag), `beta`
   (`refs/heads/beta/*`: pull requests merged by rebase, an up-to-date branch with `CI gate` and `Backport gate`, no force or
   deletion), and `release-status` (no force or deletion). Apply each with:

   ```sh
   for name in release-tags beta release-status; do
     python3 scripts/release_train.py rulesets --name "${name}" |
       gh api -X POST repos/lang-gti-official/gti/rulesets --input -
   done
   ```

   If the first beta's final step cannot create `beta/<major>.<minor>` under
   the `beta` ruleset, create the branch from the published tag
   (`git push origin v0.N.0-beta.1^{commit}:refs/heads/beta/0.N`) with the
   ruleset briefly disabled, then re-enable it.
6. Bootstrap: dispatch `train.yml` with `stage=cut`. After the cut PR merges and
   `beta.yml` publishes beta 1, dispatch `stage=promote` (with `soak_hours=0`
   to skip the soak) and approve the `stable` deployment.

To withdraw a beta or yank a stable version, dispatch `workflows/rollback.yml`
with the action, the version (`0.494.0-beta.2` or `0.494.0`) and a one-line
reason, and approve the `stable` deployment. A backport is a pull request into
`beta/<major>.<minor>` labelled `backport` whose commits are
`git cherry-pick -x <main commit>`; end it with
`python3 scripts/cut_release.py --title "<title>"` committed with its
`Release-Cut:` trailer when it carries a user-visible fragment.

## Rollup bot

`workflows/rollup.yml` runs `scripts/rollup.py` after each CI run completes,
on manual dispatch, when someone with write, maintain or admin permission
comments exactly `/rollup` on an issue or pull request, and on a half-hourly
schedule that GitHub delivers only sporadically (a fallback, not the cadence). It composes green PRs labelled
`rollup=maybe` or `rollup=always` into one `rollup/<date>-<n>` PR, queues that
PR once its `CI gate` passes, and reconciles the result, so one complete queue
run covers up to six PRs. Labels: `rollup=never` validates a PR alone, `p=N`
raises its priority, and the bot manages `rollup-failed` and `needs-rebase`.
The bot runs only `main`'s code; it never checks out or executes PR content,
and merges with Git plumbing with hooks disabled.

Pull requests and pushes made with `GITHUB_TOKEN` trigger no other workflow,
so a rollup PR opened with it would never get its PR checks. The bot therefore
writes only with a short-lived installation token of a GitHub App, minted in
the job by `actions/create-github-app-token` for this repository only. It never
falls back to `GITHUB_TOKEN` for writes; that token only reads (the checkout,
the commenter's permission and the merge-queue CI run list). If either secret
below is missing, the job fails and names both.

One-time owner setup:

1. Create a GitHub App owned by the `lang-gti-official` organization
   (Settings, Developer settings, GitHub Apps, New GitHub App). Give it any
   homepage URL and **disable the webhook** (clear *Active*); the bot needs no
   events. Grant exactly these repository permissions:

   | Permission | Access | Used for |
   | --- | --- | --- |
   | Contents | Read and write | push and delete `rollup/*` branches |
   | Pull requests | Read and write | open, close and queue rollup PRs; close integrated members |
   | Merge queues | Read and write | add rollup PRs and isolated members to the merge queue |
   | Issues | Read and write | labels and comments on PRs |
   | Checks | Read-only | the `CI gate` check run on each head |
   | Commit statuses | Read-only | commit status reads (the bot itself reads check runs today) |
   | Metadata | Read-only | mandatory |

   No organization or account permissions. Allow installation only on this
   account.
2. Install the App on the organization with **Only select repositories** and
   select `lang-gti-official/gti` alone.
3. Note the App ID from the App's settings page and generate a private key
   (a `.pem` download).
4. In `lang-gti-official/gti`, Settings, Secrets and variables, Actions, add two
   repository secrets: `GTI_ROLLUP_APP_ID` (the numeric App ID) and
   `GTI_ROLLUP_APP_PRIVATE_KEY` (the whole `.pem` contents).
5. Optionally create the labels `rollup=maybe`, `rollup=always`,
   `rollup=never`, `rollup-failed` and `needs-rebase` with colours of your
   choice; otherwise GitHub creates them on first use.
6. Run the workflow once with *dry_run* to see the planned actions.

The App bypasses no rule: rollup PRs pass the same `CI gate` and merge queue.
Because the App has no Workflows permission, a PR whose commits touch
`.github/workflows/` can never be rolled up; such changes are Risk-system and
validate alone anyway. Rotate the private key by generating a new one, replacing the
secret and deleting the old key.

## Automatic revert

`workflows/auto-revert.yml` runs `scripts/auto_revert.py` when a full
validation of main completes. When a test step failed on a merge that is the
only change since a green main, it opens a `codex/revert-<pr>-<sha10>` PR
labelled `auto-revert`, registers merge-when-ready for it and comments on the
original PR; when the failure cannot be pinned on one merge, or the caps (one
open, one per 24 hours) are reached, it comments on the `main-broken` issue
instead; a later green run containing the merge closes its revert. Rules:
"Automatic revert of a red main" in `docs/architecture/agent-workflow.md`.

It ships switched off. Until the owner sets the repository variable
`GTI_AUTO_REVERT` to `true` (Settings, Secrets and variables, Actions,
Variables), each run only writes its decision to the job summary and notes a
`revert` or `track` decision on the `main-broken` issue with `GITHUB_TOKEN`.
Dispatch the workflow with a full-validation run id to see the decision for
that run (summary only). Switched on, it writes with the rollup App's token
(section "Rollup bot"; no new permission: contents, pull requests, merge
queues and issues) and `GITHUB_TOKEN` only reads. Because the App has no
Workflows permission, a merge that changed workflow files is never reverted
automatically; it is tracked. The `auto-revert` label is created on first use.
Delete the variable, or set it to anything else, to switch the bot off again.

## Workflow policy

Actions are pinned to full commit SHAs. Workflows run with a read-only token.
Only these jobs write: nightly publication, beta publication, stable promotion
and rollback, with `GITHUB_TOKEN`; and the rollup bot, the release cut and the
automatic revert's `act` job, with the rollup App's token. No other workflow
uses a secret.
Set positive `GTI_JOBS` and `GTI_TEST_JOBS` repository variables to override
the CPU/memory-based budgets. Full validation's Linux shard and installed-toolchain
steps log `scripts/runner_monitor.sh` samples, so a runner GitHub reports as
lost or shut down still shows its memory, disk and largest processes. Compiler-object caches are separate for native, sanitizer and bundled-release
profiles; cache errors never skip builds or validation.
GitHub shares a cache across branches only when `main` saved it, so
`workflows/cache.yml` warms the system-LLVM native and sanitizer configurations
after merges to `main` (and weekly). The production package job saves the
bundled-release cache for its integration shards. Cache reuse only accelerates
compilation; every required test and package check still runs.

Before its build, the sanitizer job runs `scripts/check_ci_sanitizers.py`: a
small, race-free ASan/UBSan probe with no GTI code, so a runner that cannot
execute sanitizer binaries fails in seconds instead of after a long build.
A sanitized tree builds `libgti_runtime.a` (and any test archive that `gti`
links into a generated program) uninstrumented, because the host toolchain
links those archives; the LLVM backend sanitizer job depends on this. That job
runs the backend's test binaries and cheap control harnesses only: the
execution harnesses cost 20-30 hours under ASan and stay native.
Hosted jobs configure with `GTI_ENABLE_THREAD_SANITIZER_TESTS=OFF`; dedicated
ThreadSanitizer CTests then report an explicit skip (return code 77), never a
pass. A runner meant for TSAN must first pass
`scripts/check_ci_sanitizers.py --sanitizer thread` in its exact environment.
If it reports `ThreadSanitizer: unexpected memory mapping`, check the compiler
runtime, kernel, address-space limits and container seccomp policy rather than
using a privileged container.

The previous GitHub-era workflows are archived under
`docs/plans/archive/github-actions-20261024/` and do not run.

Compiler sanitizer coverage is one library partition, its curated CTest subset
(including the `gti_unit_tests_<i>` shards, the compiler-API checks) and the instrumented
runner's self-test, plus sixteen `gti-test-instrumented` shards over `tests/ui`
and `tests/project`, which analyse every former compiler-aggregate case with
the sanitized compiler. The existing
timeout and per-runner memory limits remain in force.

The serial single-body compile-scaling check warms all three workloads, then
uses the median growth from three interleaved baseline/small/large measurements.
This avoids subtracting independently selected fastest times from different
runner conditions. Every sample is logged; the fourfold workload increase and
8x growth limit are unchanged. `single_body_scaling_measurement` checks transient
baseline noise, persistent excessive growth, and quadratic/cubic rejection.

## Toolchain channels and gtiup

The preview channel and its `preview.yml` publisher are retired. Nothing builds
or admits preview any longer; the frozen `preview` branch and release remain
only until the owner deletes them.
The standalone C++ manager [gtiup](https://github.com/lang-gti-official/gtiup)
has separate CI and manager downloads; this repository builds only its compiler
toolchain payloads and editor integration. It downloads and selects complete toolchains for nightly, beta and
stable, and selects linked local builds; managed Neovim uses the selected LSP/parser. See the root README and
[managed toolchains](../docs/architecture/build-and-driver.md#managed-toolchains).
