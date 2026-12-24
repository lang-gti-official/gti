# RFC 0020 final validation on hosted runners

The final run of RFC 0020 Phases 4 to 7 after their merge into main, on
GitHub's standard hosted runners (ubuntu-24.04 and macos-26), instead of the
two local machines. It exists only on the temporary branch
`codex/rfc0020-final-validation`, cut from main's merged commit; deleting the
branch removes it.

| File | What it is |
| --- | --- |
| `final_ci.py` | the plan (final.py's parts for both machines), one shard's run, and the cover proof |
| `cases_cover.py` | the proof that every fast or slow gti-test macro test of the product ran in exactly one part |
| `final_ci_test.py` | the verdict's rules on synthetic reports; the source job runs it first |
| `ruled-failures.json` | failures the verifier ruled on by name (run, attempt, part); empty at the start |
| `pins.json` | the reviewed pins: product and base commits, the carrier matrix, the saved_outputs check.py (its repeats are in the tree since PR 1078), the corpus and parity counts |
| `inputs/` | the verifier's named sets, p38's probes, the gate's repros, the V17 depth programs; pinned in `inputs.sha256` |
| `export-manifest.json` | each tools file's source and exported SHA-256 and the substitutions applied |
| `.github/workflows/rfc0020-final-validation.yml` | the workflow |

`python3 final_ci.py table` prints every shard, its parts, its estimate and
what of final.py's plan is left out and why. A run passes only when the
verdict job's cover finds every part of the plan passed, on the pinned commit,
from one tools commit, with one compiler a platform and, on macOS, main's
build at the pinned base (the product's first parent, checked by preflight
and the source job). A lost runner or a timeout is a missing part. A
rehearsal (`run --sample`, writable prefixes, or other pins) is never a pass.

Macro tests (coordinator, PR 1078 at b0380b459). No slow test is named:
the product's own gti-test lists them from its tree. The fast ones
(`gti-test procedural macro`) run in on-phase5-corpus, twice; the slow
parity parts in on-parity; every other slow macro test (`gti-test --root
tests/slow procedural macro`) alone, one test a run, in on-phase5-tests'
step 5. A Phase 5 PROJECT test that main moved to the slow tier runs there.
The cover part `macro-cases-cover` (`cases_cover.py`) proves that each test
ran in exactly one of these parts and passed. Phase 5's named re-runs
(PROJECT, main's macro tests in both engines) are printed, not counted.
Shard estimates are mini minutes, at least twice the measured time where a
measurement exists; the matrix and table print 3.6 times them (the hosted
Linux runner's ratio for sums of many tests), and the self-test keeps every
shard within 80% of the shard job's timeout. Single small transcripts took
up to 6.9 times their mini CPU time, so the table prints, and the self-test
requires, about 7 times headroom for the longest transcript of each part
that runs gti-test.

Every part that runs a transcript of the macro_saved_outputs family (nine at
4cf93bee0) must print exactly one REPEATS TOTAL line, or it fails.

Re-runs (verifier C-H1). Every report records the run id and attempt, and
every attempt's evidence is uploaded under its own name, never overwritten
(`rfc0020-shard-<shard>-a<attempt>`). The verdict lists every attempt of
every shard. A part that reported a failure in any attempt makes the run NOT
A PASS until the verifier has ruled on that failure by name in
`ruled-failures.json`. A later attempt counts by itself only for a part that
never reported (a lost runner, or a shard cut off mid-part). The covers job
runs only when every shard succeeded, on each shard's latest attempt.

Printed by the verdict and kept as evidence: the limits below; each part's
step-limit runs by engine from its own ledger (C-H4, V38); the gate parts'
counts and the complete IMPROVEMENT, PREEXISTING and KNOWN lists by
`gate/native_lists.py`, and the EXCUSED lists of full, depthfull and p38 on
their own, as decision.sh's summary printed them (C-H2, C-H3; part
`gate-lists` of the macOS covers); what is left out and not covered.

Limits scaled for hosted runners (slower, 3 cores on macOS, 4 on Linux):
capped.py's per-command cap 45 to 165 minutes (45 x 3.6; it only stops a
hung command: a stopped command exits 124 with a CAPPED line and its part is a
reported FAILURE for the verifier, which no re-run heals; so is a transcript's
own gti-test timeout); gti-test's per-test CPU limits
(`GTI_TEST_TIME_SCALE=3`) in phase5_tests' three parts, and twice that, 6, for
the slow tier: phase5's slow tests alone and on-parity; phase5_tests' whole-step timeouts (`PD_TIMEOUT_SCALE=2`). Scale 3
is the coordinator's (2026-12-24): on the VM at 8 jobs, scale 1 gave 48
timeouts and no other failure, scale 3 passed 10,298 of 10,298. Unchanged:
the compiler's own limits (steps, depth, memory, the native engine's named
limits); v90 and v91's 10 s of native wall time a row (an overrun fails the
part and goes to the verifier); forced_native.py's scales, which its rulings
fix (UI tests, not transcripts); the tools' other fixed timeouts.

GitHub's own job list (verifier C-H7), kept beside the evidence after every
attempt: every workflow run on the final branch, the first included, each
attempt's jobs (run id, attempt, job, status, conclusion, start, end). No new
run is started to turn a failed one green; every run id is reported.

```bash
gh run list -R lang-gti-official/gti -b codex/rfc0020-final-validation -w rfc0020-final-validation.yml -L 1000 --json databaseId,attempt --jq '.[] | "\(.databaseId) \(.attempt)"' | while read -r id n; do for a in $(seq 1 "$n"); do gh api --paginate "repos/lang-gti-official/gti/actions/runs/$id/attempts/$a/jobs?per_page=100" --jq ".jobs[] | [\"$id\", \"$a\", .name, .status, (.conclusion // \"none\"), .started_at, .completed_at] | @tsv"; done; done > rfc0020-github-jobs.tsv
```
