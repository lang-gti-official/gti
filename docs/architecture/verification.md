# Compiler Verification

Use [Writing Tests](../../AGENTS.md#writing-tests) to choose and run a regression.
Use the [agent workflow](agent-workflow.md#integration-and-validation) for
validation evidence and PR completion. The [verification archive](archive/verification.md)
records detailed feature coverage, release runs and earlier backend milestones.

- [Validation scope](#validation-scope-and-combined-batches)
- [Test entry points](#test-entry-points)
- [MIR erasure and corpus checks](#rfc-0004-erasure-gate)
- [Scheduling, platforms and optional tools](#bounded-case-workers-and-development-selections)
- [Advisory checks and suite measures](#advisory-checks)

## Validation scope and combined batches

Developers run the exact reproducer or regression, the owning subsystem and
affected cross-phase and tooling checks, `gti_test_ui`, and the native smoke.
Use the LLVM backend and build host compilers and fuzzers with `Release`,
`RelWithDebInfo` or `MinSizeRel` for verification. For a fix, capture the
regression on the parent revision where practical. Record the checks and
outcomes with `verify`. The [risk-based batch contract](agent-workflow.md#risk-based-batch-validation)
defines the T1/T2/T3 scope and additional platform, runtime or performance
evidence. The [build window](agent-workflow.md#build-window) governs full builds
and broad local suites. The [remote runner](agent-workflow.md#remote-buildtest-hosts)
provides managed platform evidence.

The [required CI gate](agent-workflow.md#required-ci-and-the-merge-queue)
validates the exact queue candidate with lint, tree consistency and the Linux
x64 and macOS arm64 fast builds and test baselines, including all source
shards. Follow that contract for the queue's macOS outage switch and its
automation-only and source-only stdlib paths. Post-integration full validation
runs the per-commit inventory on Linux, the Darwin coverage set on macOS and
installed-toolchain checks. Daily sanitizer and slow-tier runs supply release
train evidence. The merge queue and post-integration workflows own the broad
integration campaign.

## Test entry points

| Proof | Entry point |
| --- | --- |
| Language diagnostics, verified MIR, LLVM execution, snapshots and formatting | `tests/ui/`, run with `build-release/gti-test <path-or-substring>` |
| Editor protocol and project behavior | `tests/lsp/` and `tests/project/`, included in the `gti_test_ui` baseline |
| C++ library and runtime internals | `tests/unit/`, run with the `gti_unit_tests_<i>` shards |
| Single-file examples | `gti_test_examples` |
| Expensive source and project regressions | `tests/slow/` and the slow tier |
| Source tests across a package boundary | `gti_test_package` in the daily slow tier and changed run cases in Linux PR CI |
| Test registration and repository consistency | CTest label `tree-consistency` from a configure-only tree |
| Workflow and evidence contracts | Owning automation regressions such as `agent_workflow` |

Use `ctest --test-dir build-release -R '^gti_test_ui'` to select the baseline and
all its source shards when that selection is required. The LLVM runtime
harnesses use `tests/backend_modes.py`, with O0 per commit and O3 coverage in
the daily slow tier. Keep each fixture's execution coverage and observe cleanup
and failure behavior where the change can affect them. The legacy harnesses
listed in the [test-suite redesign](../plans/archive/test-suite-redesign.md)
retain their existing scope. The frozen C++ backend is excluded from test runs.

### Annotated test suites

The source runner checks annotation and test-catalog rules, lifecycle and
failure behavior, and assertion semantics. The `test_runner` and `test_report`
unit cases independently exercise native child status, process-group cleanup,
timeout progress, report data and malformed bytes. The
`tests/project/test_command_controls` and `test_command_suites` transcripts
cover suite selection, worker failures and reporting through the real driver.
Check the source assertion behavior under `tests/ui/stdlib/testing/assertions`.
The [archived runner evidence](archive/verification.md#annotated-test-suites)
records the individual assertions.

## C++ unit tests

C++ tests of library code that need no GTI program (runtime ABI boundaries,
driver helpers, LLVM pass units, formatter checks) live in `tests/unit/` and
link into one executable, `gti_unit_tests`. `tests/gti_test.cmake` registers it
as the shards `gti_unit_tests_<i>`, each `--shard i/N` by a stable hash of the
case name; run them all with `ctest --no-tests=error -R '^gti_unit_tests_[0-9]+$'`.
No test has the plain name, so that a pattern for it cannot pass with a part. A file declares `GTI_UNIT_TEST(name)` cases
(`tests/unit/unit_test.h`); each case runs in its own child process, and 77
skips. CTest reserves up to two workers for each shard within the configured test budget.
Each child has its own output pipe, process group and elapsed time limit.
Direct runs are serial unless given `--jobs N`. The cases keep the names of the CTest entries they replaced, so a name
below such as `runtime_failure_boundary` or `test_runner` is now
`gti_unit_tests --test <name>`; `--list` shows them all. Outside that target a
file's case is its `main`, which is how the installed-library smoke and the
native cthread harnesses still compile single files.

## Isolated native test fixtures

C++ test executables that write source/module fixtures use
`tests/temporary_directory.h`. Atomic directory creation gives each process a
private root; descriptive fixture names live beneath it, and RAII cleanup removes
only that owned root on normal exit or exception unwinding. Fixed paths directly
under the system temporary directory are not safe across concurrent CTest runs
or worktrees. Failure-only MIR dumps go to captured stderr so their evidence
stays with the failed test. The `frontend_api` case of `gti_unit_tests`
(`tests/unit/frontend_api_tests.cpp`) checks independent roots and cleanup
without removing a surviving fixture.

## RFC 0004 erasure gate

RFC 0004 moved borrow checking into MIR and made loan ends a product of
liveness. The erasure comparison preserves these invariants:

1. Only loan identity and loan bookkeeping may be normalized: loan IDs,
   semantic loan numbers and the position of EndBorrow (loan-end) markers.
   Everything else in MIR stays byte-identical: values, places, calls, moves,
   control flow and, above all, drop and cleanup instructions and their order.
   If EndBorrow placement can move a drop or cleanup, that is a behaviour
   change and the gate fails.
2. Backend output stays identical for lifetime-free examples: the LLVM IR, and
   the native O0/O3 run results.
3. The normalizer stays narrow, tested and documented, so it cannot start
   hiding other fields.

`tests/mir_lifetime_erasure_identity_test.py` checks conditions 1 and 2. For
every example the reference compiler (built from the base `main` commit)
compiles, it requires byte-identical `--emit-mir --mir-normalize-loans`
output, byte-identical `--emit-llvm` output at `-O0` and `-O3` (with each
compiler's own standard-library root spelled `<stdlib>`, since `!gti.source`
provenance names absolute source paths and the two libraries live in different
checkouts), and the same exit code and stdout from the native LLVM executable
at `-O0` and `-O3`
(see [build and driver](build-and-driver.md) for both flags). Each category is
reported separately; an example that needs the concurrent profile is compiled
with it by both compilers, a reference executable whose own runs disagree is
reported as nondeterministic rather than compared, and lifetime examples the
reference cannot parse are compiled by the candidate only. CTest registers it
as `mir_lifetime_erasure_identity` when `GTI_MIR_REFERENCE_COMPILER` and
`GTI_MIR_REFERENCE_STDLIB` are configured.

The normalizer itself (`src/compiler/mir_loan_normalization.{h,cpp}`) leaves
MIR-local loan IDs, loan rows and loan operands alone. It zeroes
`MirLoan::semanticLoan`, removes every non-tombstone EndBorrow, and renumbers
instruction IDs densely per body in block order, rewriting every
instruction-ID field the header lists, including the cross-body thread-task,
constructor dispatch, program-initialization and hosted-startup references. It
fails closed: an EndBorrow carrying anything beyond its loan and its own
source attribution, a reference to a removed EndBorrow, an ID outside its body
or a repeated ID stops emission with an internal-error diagnostic instead of
being normalized. A forgotten instruction-ID field keeps its original value
and so shows up as a difference. Because renumbering follows block order,
instruction-ID allocation order is not compared; block order, instruction
order and every reference between instructions are. `mir_loan_normalization`
proves that EndBorrow placement and semantic loan numbers normalize away, that
a moved Drop and a changed literal or call target still differ, that every
remapped reference names the same instruction, and each refusal. Any change to
what the normalizer erases, or to its EndBorrow attribution allowlist, needs
owner review.

The owner later decided that borrow contracts come only from signatures: an
unannotated borrowed result borrows from every borrow-carrying input
(reference parameters, parameters whose type carries borrowed state, and the
receiver). The historical reference compiler inferred narrower contracts from bodies. Call-result
dependency metadata may therefore widen, under these conditions:

1. Instructions, places, calls, moves, control flow, drops and machine code
   stay strictly compared.
2. An automated monotonicity check over the same corpus replaces manual
   review: for every call result, the new dependency set is a superset of the
   old one, and every added dependency is a borrow-carrying input of the
   callee, as the conservative default predicts. A set that shrinks or gains
   anything else fails and is reported individually.
3. The gate prints a summary (counts per example and every failure), so the
   widening stays visible without line-by-line review.

The gate therefore compares MIR with `--mir-normalize-loans
--mir-normalize-borrow-dependencies`. `normalizeBorrowDependencies` clears
exactly the dependency fields its header lists: loan parents, stored and
additional dependencies and transferred-from loans; for call-published
(CallResult and Stored) loans also the primary source, field path and
conditions; the contents of value dependency sets; the borrow-contract fields
of Call, Construct and CallBody instructions; the parent-loan reference of a
Borrow's Loan operand (its operand kind and place stay compared); and the
function, constructor and lambda return-borrow contract rows. It refuses a
Borrow whose parent operand names no loan of its body. The widening itself is
checked by `tests/borrow_dependency_monotonicity.py` over the two
`--emit-borrow-dependencies` dumps; a call or contract present in only one dump
fails too, and an element is compared exactly (root, source fields and result
fields), so replacing a field-specific dependency by its root counts as a
shrink. `borrow_dependency_monotonicity` self-tests that check on synthetic
dumps, and `mir_loan_normalization` proves that dependency-only changes
normalize away while a call target, a moved Drop and a Loan operand's kind
still differ. Extending either list needs owner review.

## Example corpus walk

`gti-corpus` (`tests/corpus/gti_corpus.cpp`, the slow-tier `gti_corpus` entry)
analyses each example once per configuration and checks three whole-program
invariants on it: `order` (complete versus deferred trusted-body order gives
identical diagnostics and validity), `trusted` (the editor's reachable policy
and an adopted trusted preamble keep the complete check's application
diagnostics and a subset of its library ones) and `reuse` (analyses through a
cold and a warm instance cache equal a fresh one, MIR included). Each keeps the
entry set of the walk it replaced (`body_analysis_order_*`,
`trusted_body_analysis_*`, `instance_reuse_*`). A violation fails; the
per-entry census and CPU times in its `--json` report are information only.
`--only`, `--shard I/N`, `--jobs N` and entry substrings narrow a run. Those
binaries' own fixtures stay as the `*_fixtures` entries.

The trusted check proves one cold preamble build and a warm adoption separately
for the reachable editor and complete configurations. Reachable entry-unit
analysis can include imported application modules in its reusable prefix;
complete analysis uses only the compiler-trusted prefix. A policy switch may
therefore require a different preamble. Both configurations must still preserve
application diagnostics and valid HIR; complete analysis preserves all library
diagnostics, while reachable analysis may report a subset.


## Bounded case workers and development selections

Use an optimized CMake build with Ninja and preserve the compiler driver's
invocation spelling. CTest charges participating cases their
`GTI_TEST_CASE_JOBS` worker count (default 2) or their
`GTI_TEST_HEAVY_CASE_JOBS` count (default 4). Match these reservations to the
outer CTest budget. Standalone shared harnesses default to serial execution
and accept `--jobs`; fixture and mode filters provide focused evidence.
Keep each case's compile, execution and observation budgets intact. The
`test_case_jobs` and `test_throughput_registration` controls check worker
accounting, isolated test state, result coverage and registration.

CTest registers tests with the `coverage-full` label and applies an explicit
timeout. The default `GTI_TEST_DEFAULT_TIMEOUT` is 600 seconds.
`tests/TestThroughput.cmake` sets longer case-specific budgets and applies
`GTI_TEST_TIMEOUT_SCALE` for instrumented or slow hosts. The
`feedback-fast` label selects a focused subset of compiler, IR and model
checks. The registration control checks timeout bounds and verifies that
one `gti_corpus` entry runs in the slow tier and that the source shards cover
the intended tier.

## Platform signal

Use platform-appropriate evidence for target layout, ABI, runtime and
optimizer changes. Native provider fixtures use `tests/native_fixture_build.py`
to link explicitly declared test providers before the production static
runtime. Preserve the selected driver alias, optimization, strict
floating-point and sanitizer options and both phases' failure diagnostics.
Use isolated fixture roots for concurrent tests. Tests for behavior that can
vary across standard libraries, such as path canonicalization and container
assertions, must exercise the production code path directly.

## Advisory checks

Census pin drift is reported as `GTI-ADVISORY:` findings while behavioral
assertions still fail on regressions. The full validation verdict collects
findings from shard reports and publishes them as warnings and in the job
summary. `GTI_ADVISORY_CHECKS=strict` makes pin drift fail for a deliberate
baseline refresh.

Linux PR CI checks warm CPU time for added or modified source cases using
`scripts/gti_test_budget.py`. Crossing half the case-kind limit with the hosted
scale produces an advisory finding while calibration continues. Other
changed-case failures still fail that job. Follow the slow-tier placement rule
in the [test runner guide](../../tests/ui/README.md).

## Suite yardsticks: source coverage and seeded bugs

Two measures tell whether rewriting the suite (the
[test-suite redesign](../plans/archive/test-suite-redesign.md), §11.4) loses
assurance. Both run only from `.github/workflows/suite-measures.yml`, by
dispatch or weekly on Sunday; neither gates `main`, `tip`, `nightly`, the
slow tier or the release train. The owner's acceptable loss is: no compiler
source file loses more than 2 points of line coverage without a written
reason, and the seeded-bug kill rate falls by at most 5 points.

- **Source coverage.** `-DGTI_ENABLE_SOURCE_COVERAGE=ON` instruments every
  first-party target with Clang source-based coverage, except program
  components (`gti_program_component`), which generated programs link without
  a profile runtime; `runtime/` is therefore not measured. Linux CI's reviewed
  host compiler is GCC 14, so `configure_ci_toolchain.sh` with
  `GTI_CI_COVERAGE=1` adds the one Clang major `runtime/src/atomic_lane.h`
  admits on Linux x86_64 (with its profile runtime, `llvm-profdata` and
  `llvm-cov`) from the same apt.llvm.org repository and key. The workflow runs,
  across eight Linux shards with `LLVM_PROFILE_FILE=…/%m.profraw` and a 6×
  timeout scale, every test set of the shard runner that makes up the
  complete Linux suite: `full`, plus `slow` and `o3` where the runner defines
  them. Whatever CTest registers, `gti_test_ui` included, is in those sets.
  Each shard exports LCOV with `scripts/coverage_report.py collect`; the final
  job unions them with `summarize`. Test failures under instrumentation are
  recorded in the artifact, never fatal: what ran still counts.
- **Seeded bugs.** `scripts/seeded_bugs.py` draws a deterministic sample of
  single-point mutants (comparison flips and boundaries, literal off-by-one,
  `&&`/`||`, negated conditions, skipped early exits, dropped diagnostic
  statements) from the `src/` files that `gti`, `gti_lsp` and the tested
  binaries compile, stratified by directory and balanced across operators.
  For each it rebuilds incrementally, confirms the object was rebuilt, runs
  the test command with stop-at-first-failure, records `killed` (and the
  killing test), `survived`, `build-failed` or `not-built`, and restores the
  file. The kill rate is killed / (killed + survived). The workflow runs 180
  mutants as eight slices of about 23 (one hosted job each, under a
  250-minute budget) against the per-commit gate tier: `feedback-fast` plus
  the `tests/ui` shards (`gti-test-ui`). The complete suite would
  cost hours per surviving mutant. Mutant ids are stable for unchanged
  sources, so `run --replay` scores another test command on exactly the same
  mutants.

Dispatch, then download, as below; `measure` is `coverage`, `seeded-bugs` or
`both`:

```sh
gh workflow run suite-measures.yml --repo lang-gti-official/gti -f measure=both
gh run download <run-id> --repo lang-gti-official/gti -n suite-coverage -n seeded-bugs
python3 scripts/coverage_compare.py tests/coverage_baseline.json suite-coverage/coverage.json \
  --allow tests/coverage_allow.txt
```

`suite-coverage` holds `coverage.json` (schema 1: `commit`, `totals`,
`directories`, and per repository-relative file `"lines": [covered, total]`
and `"branches": [covered, total]`), the merged `coverage.lcov.gz` for
line-level comparison, and each shard's test-set status; `seeded-bugs` holds
`seeded-bugs.json` (`results` per mutant, `summary.kill_rate`, per-directory
and per-operator rates). Artifacts are kept 90 days.

The coverage baseline lives at `tests/coverage_baseline.json`. Every run
compares against it and `tests/coverage_allow.txt`; the comparison appears in
`compare.txt` and the job summary. For a file beyond the reviewed budget,
restore coverage or record a specific reason in the allow file. Remove entries
reported as `UNUSED`. Refresh the baseline only at a deliberate new reference
point. Record its source and workflow run and clear obsolete allow entries.
In-process `gti-test` workers write coverage profiles before calling `_exit`.

## Opt-In Borrow Verification Laboratory

[`experiments/borrow_verification/`](../../experiments/borrow_verification/README.md)
contains the manually run phase-one and phase-two tools from
[RFC 0002](https://github.com/lang-gti-official/rfcs/pull/2): rule inventory,
source/MIR/compiler mutations, CLI/LSP comparisons, independent static and
concrete models, bounded generation, reduction, and source/MIR/native core
comparisons. It has no CMake/CTest registration or CI workflow integration.
Retained measurements inform a later owner decision about automation budgets.

The lab distinguishes rule enforcement, model behavior and compiler
correspondence; unsupported cases are not verified. Its numeric, allocation,
cleanup and call profiles are explicit, and findings remain linked even when
outside the current independent core. A small Lean feasibility prototype does
not establish the phase-three soundness theorem or prove the production compiler.


## Optional local language audit

`scripts/local_language_audit.py` performs opt-in model comparisons, generated
source checks and malformed-source probes. The registered
`typed_differential_smoke` slice compares original and transformed GTI and an
independent portable C++ reference with the typed evaluator. Use the shipped
LLVM path for GTI and preserve the captured inputs and logs for a mismatch.
Run a broad audit through the shared suite window when an acceptance plan
calls for it. The [archived audit record](archive/verification.md#optional-local-language-audit)
describes the model's coverage and retained failures.

## Borrow comparison with Rust

`scripts/debug/rust_borrow_comparison.py` compares GTI's borrow verdicts with
`rustc` on generated pairs of programs. `rust_borrow_model.py` combines what is
borrowed, what holds the borrow, how it gets there, the control flow around the
store, what then happens to the owner, and how the holder is last used. Each
fragment is written once for both languages. Lifetimes GTI elides or infers are
written out in the Rust text.

`rust_borrow_shapes.py` adds destructors, closures and callables, inheritance, `mut`
borrows, functions that store a borrow of an object they get by reference, generic classes
and functions, and results that borrow the receiver, a parameter or what an object holds.
It also hides borrows: in raw storage, behind an interface, behind an erased reference and
behind an untyped address. Where the type does not show the borrow, only a borrow of static
data is right, and Rust says so with `'static`. A last group calls functions whose bodies are
not in the program, only their declarations. A copy with the bodies is what runs. Further
groups cover library wrappers, containers and exchanges, globals, borrows from temporaries,
`mut` borrows put into payloads, fields and elements, borrows of borrows, async functions,
control flow, and constructs that no other shape needs, for example iterators, spans, arrays,
parameter packs and consuming methods.
The `payload` group is about the direction in which a lifetime may change. A view may get a
shorter one, a function pointer that takes one a longer one, and a function pointer that takes
and returns one none. Each goes over the ways to store, return and pass a value, with a longer
lifetime asked for, a shorter one and the same.
Its cases cover each pair of choices once instead of every combination.
Each group says how its GTI constructs are written in Rust. Where the Rust program has
another structure, the shape is marked `approximate`, and agreement there is no evidence
that GTI is right.

```sh
python3 scripts/debug/rust_borrow_comparison.py run --compiler build-release/gti
python3 scripts/debug/rust_borrow_comparison.py run --check unsound
python3 scripts/debug/rust_borrow_comparison.py run --sample --check unsound
python3 scripts/debug/rust_borrow_comparison.py run --new ../checker/build-release/gti
python3 scripts/debug/rust_borrow_comparison.py run --only '*/enum/kept*'
python3 scripts/debug/rust_borrow_comparison.py run --only '*/drop_reads.*' --kinds
python3 scripts/debug/rust_borrow_comparison.py show int/enum/kept_local/once/none/whole
```

It needs `rustc` on `PATH` and is run by hand; the full set takes hours,
and `--sample`, with every new shape and few cases of the first set, less than one. A
program GTI accepts and Rust rejects is also run at `-O0` and `-O3`, since a wrong
result proves the problem. `--check unsound` fails unless
`rust_borrow_reviewed.json` explains every such program, by an open issue or by the
reason GTI is right to differ, and fails when an entry no longer matches anything.
False rejections and internal errors are counted and grouped; `--check all` would
require reviewing those as well.

`--new` names a build with the checker of RFC 0021. It gets its own table, from its own
report. An acceptance of a program Rust rejects counts against it even if nothing
confirms that it checked every body. A program that compiles although the report judged
nothing (`mir=no`, `checked=0`, or `region-check NOT JUDGED`) is `built without a check`.
That always fails and cannot be listed as reviewed.

Today's checker can leave a body that it refuses incomplete, so the new one takes back its
acceptance of such a body. Those programs have a column of their own, `taken back`. Most of
them are valid programs that only the new checker gets right. One that rustc rejects would be
a wrong acceptance, so it is listed and the run fails.

Every function that stores is called, by a caller that rustc accepts and by one that it
rejects. A rejected program has one fault. The names in rustc's errors do not show that,
since two faults may be about one variable: a run fails if rustc reports two kinds of error,
or rejects the same program without its event. If a store involves several owners, a separate
caller ends or changes each while the others stay alive, and rustc judges each caller. The
Rust text writes every relation a store needs. A few routes leave one out on purpose; Rust
rejects those functions for any caller, which is reported as `no relation` and never as
unsafe. A run fails if a program breaks one of these rules.

Some elements crash today's compiler when they are read directly. For those, a second case
reads the result in a function, `called`, so that the pair gets a verdict.

A long run prints its progress and every unsafe acceptance or second fault when it finds them,
and `--json FILE` writes each result to `FILEl` at once.

The number of unsafe programs a checker accepts is always printed with the number that it
judged. `JUDGED NONE` marks a shape about which its zero says nothing.

An interface is a trait and a call through it a call on `dyn Trait`, so those shapes are
exact. A base class has no counterpart in Rust. Instead, GTI is compared with itself: the
same program with the members of the base in the derived class, and with direct calls in
place of virtual ones, must get the same verdict, and it may not be accepted if rustc rejects
the pair. A run fails if it does not, also if only
one of the two is an internal error, unless `CRASHES_IN_ONE_FORM` lists an issue for it.

Every shape needs a program that both compilers accept and one that both reject, and so
does every choice within a group. Otherwise a checker could pass by never looking.
`rust_borrow_one_sided.json` explains each exception.

Two routes may share the two kinds, if one statement cannot be both right and wrong. They
name each other as `twin`.

`scripts/debug/borrow_coverage.py --compiler GTI` lists what the shapes do not contain. It
reads the MIR of the generated programs and of a corpus, `tests/ui` and `examples`. It prints
every form of an instruction, operand, loan or terminator with a borrow that occurs in the
corpus and in no shape, and the MIR names that occur nowhere.

A sample of the accepted programs, which includes every new shape, also runs under
AddressSanitizer (`memory_check.py`). Any finding is an unsound program, whatever Rust
says. The end of a block and a move do not show in the IR, so the check writes them into
its copy of the program. A parameter that is passed by value ends when its function
returns. A program has to exit as its Rust program does. `rust_borrow_exits.json` gives the
status of those that compute something else than their Rust program, with the reason. Run
`memory_check.py --compiler GTI --clang CLANG` after a change of the check: it has a program
with a known fault for each kind that the check finds, and right programs close to them. To measure what it can see, it also runs a twin of each rejected
program with raw pointers in place of the borrows. The table gives the detection rate for
each shape. `rust_borrow_undetected.json` says why each missed kind cannot be seen at run
time, for example a read beside a live `mut` borrow of an owner that is still alive. Each
reason names the routes it is true for, and every name has to be needed. For those only Rust's verdict and the reason stand. The check needs the `clang` of the LLVM
that built the compiler; `--memory none` skips it.

`rustc` is evidence, not a definition of GTI's rules, and agreement is not proof: the
model covers only the shapes it builds. "No unsafe program accepted" says nothing about:

- closures and erased callables that hide a borrow. The library's owning wrappers refuse
  most types with a borrow, so those shapes compare few verdicts;
- C functions. They are in the past reports below, not in a shape, since Rust's `extern`
  functions follow the same rules as its other functions;
- threads and tasks that run beside the code that started them. The async shapes await in one
  function, and passing an argument to a task is only approximate;
- default captures and structured bindings, which GTI does not accept for borrows today;
- globals that are destroyed at exit, whose order Rust does not have;
- variables that the memory check could not follow. The run counts the accepted programs
  that ran without every variable watched;
- `own_unrelated`, which has no twin with raw pointers. Its function is wrong for some
  caller and not for this one, so only the verdicts are compared. `python3 scripts/debug/selftest.py` checks
the tool's own decisions with stand-in compilers and needs no Rust.

`scripts/debug/borrow_gate.py` separates exploratory comparison from qualification.
The exploratory run retains `known.json` to show progress; its success does not
qualify a checker for the default. `--strict` runs the complete generated key
inventory as well as the hand-written sets, past reports, examples, projects,
library and retained-rule checks. Every missing, duplicated, skipped,
unsupported, unconfirmed or wrong result fails, including documented exceptions.
The exit status and structured result of each downstream comparison must agree.
Optional `--decisions FILE` records reviewed language differences separately:
each entry pins an exact generated key, `gti_sha256`, `rust_sha256`, actual
`outcomes` (`gti` and `rust`, each exactly `accept` or `reject`), a written
`rationale` and a completed `review` reference. There are no built-in entries.
The source hashes cover the exact UTF-8 generated text. A decision cannot waive
an incomplete verdict, a rejection elsewhere, failed normal compilation proof,
or downstream process failure. Its review remains a human approval gate, not
something the presence of a reference proves. Uninstantiated library generics
are counted separately; every reached instance still needs a judgment.
Per-route counts and source-qualified body evidence are retained in
`--output/qualification.json`; `gate_qualified` describes this gate alone, not
performance, mutation evidence, independent review or release readiness.

A strict run pins a clean `--source-commit`, its `--library` directory, and
`--compiler-sha256`. The coordinated build record must establish that this
binary was built from that source; comparing a supplied hash alone cannot
establish its origin. The selected stdlib is applied to every subprocess.
`--strict` rejects subset selection, recording exemptions, inherited checker
settings and an opt-in default setting. `--default-setting ''` tests ordinary
native compilation. `--default-diagnostic CODE` identifies the native borrow
error, and can be repeated; an unrelated diagnostic, an internal error, a
mixed failure, timeout or unexpected exit status cannot prove a rejection.

```sh
python3 scripts/debug/rust_borrow_comparison.py rustc rustc.json
python3 scripts/debug/borrow_gate.py --compiler build-release/gti --rust-verdicts rustc.json
# Qualification additionally requires --strict --source-commit <full-commit>
# --compiler-sha256 <binary-sha256> --source <clean-source> --library <clean-source>/stdlib
# --output <evidence-directory> --default-setting '' --default-diagnostic <native-code>
```

### Source-qualified borrow proof identity

Every listed body has an additive, machine-readable line; existing summary,
body, rejection and total lines retain their format:

```text
region-check proof: compilation=612e677469 body-kind=3 body-owner=17 verdict=rejected
```

`compilation` is the lowercase hex encoding of the entry source path's UTF-8
bytes (`a.gti` in this example). The source path comes from the frontend source
graph. `-` means unavailable and cannot qualify. Together with the body kind
and owner, it separates duplicate function names, generic instances and
separately compiled sources. These addresses describe one analysis; consumers
must not mix identities from different compiler revisions or compilations.
The external source/binary identity and program content digest remain part of
the evidence. `formatRegionProofIdentity` supplies the same fields to native
diagnostic emission.

A native error's note must carry the same fields, followed by its verdict:

```text
help: region-proof compilation=612e677469 body-kind=3 body-owner=17 verdict=rejected kind=relation-missing borrow-line=0 borrow-column=0 borrow-file=-
help: region-proof compilation=612e677469 body-kind=3 body-owner=18 verdict=unsupported
```

The native diagnostic contract requires this line from a `Diagnostic.hints` entry
only with `GTI_REGION_PROOF=1`; native emission is a prerequisite for qualification.
Strict replay first compiles without that setting and requires identical status
and output after removing just the proof hint lines. A source excerpt or arbitrary
line is not a proof. Each error must have exactly one proof note, and duplicate
or unmatched errors fail.

Strict replay requires `GTI-S2017` for place conflicts, `GTI-S2045` for
`lifetime-too-short` and `not-static`, `GTI-S2127` for `relation-missing` and
`callable-for-one-lifetime`, and
`GTI-S2145` only for `unsupported`. Mixed rejected and unsupported bodies each
require their own matching native error. Rejected hints include `borrow-line`,
`borrow-column` and `borrow-file` (lowercase hex filename bytes, or `-` for an
absent origin). The report supplies that source identity on an adjacent line:

```text
region-check origin: borrow-file=612e677469
```

It follows its `region-check reject:` line immediately. Matching coordinates
in different source files remain distinct origins. Missing origin source at
nonzero coordinates, duplicate full identities and unrelated diagnostics fail.

For a rejection, the native diagnostic must also have the same file, line and column
and stable rejection kind as that body's shadow rejection. Proof fields from
another diagnostic cannot satisfy it. Unsupported bodies use their identity
and the stable `unsupported` verdict: no English reason or reason ID is needed
to prove refusal. They still fail strict qualification; proving refusal never
turns unknown semantic behavior into a pass. Missing, contradictory or repeated
proof identities fail, and the inventory must account for every listed body.

The comparison runner can pin separate previous and candidate binaries and
libraries with `--compiler`, `--library`, `--new` and `--new-library`.
`--execute-accepted` retains separate LLVM O0 build and execution results for
each accepted side. Generated results also retain both program hashes and the
model's structural approximation label. Completed result records include explicit `audit_classes`. With
`--execute-accepted`, unresolved classifications make the command fail even if
the exploratory legacy comparison listed no problems. Nonzero generated-main
returns require a result oracle; they are not automatically called crashes. Approximate comparisons require a
separate audit and never silently count as exact agreement. Negative probes of
unsupported handling are separate from qualifying corpus judgments.

Strict tooling is not itself evidence that a switch qualifies. Missing native
proofs, incomplete library declaration/instance/lifetime facts, unreviewed
language differences, failed execution and unknown results remain blockers.
Previous source/stdlib build provenance, source import identity and exact
reviewed-decision propagation through the comparison layer still require
completion before a final qualification claim.

Procedural syntax and tracked-file intrinsics are operations inside the
compiler-evaluated bodies that the region checker judges. Their handles belong
to the current evaluation; their text results are copied owning values. The
intrinsic flow describes result slots as independent of body-local loans while
still reading the inputs. This does not give syntax handles runtime lifetime:
semantic runtime-use restrictions and the evaluator's refusal to publish or
import `TransientSyntax` remain mandatory. Unrelated front-end-folded intrinsics
retain their separate folded classification. The edited-asset project test
checks these bodies and still rejects an invalid borrow after the asset changes.

Declaration evidence is separate from proof hints. The compiler record
is parsed without inferring identity from a function's display name:

```text
region-check instance: body-kind=3 body-owner=17 file=612e677469 offset=0 instance=616263 constant=no omitted=no coverage=judged generic-arguments=2 lifetime-arguments=1 arguments-complete=yes
```

`file` and `instance` are lowercase hex byte strings, or `-` when unknown;
`offset` is a zero-based source byte offset. Judged records have
`coverage=judged` and correspond exactly to the listed body judgments. Other
addresses use `region-check other-instance:` with otherwise identical fields
and `coverage=empty|external|startup|omitted|unjudged`. No address may appear
in both inventories. Empty, startup and omitted row counts must equal their
explicit totals; external declarations lie outside the program-body count.
Startup rows must have the startup body kind. Omitted rows must have
`omitted=yes`, and other rows must have `omitted=no`.

Strict qualification rejects unjudged, omitted and incomplete bodies and
missing constant judgments distinctly. `region-check missing-constant:` carries
its source file hex and byte offset, and never supplies affirmative coverage.
`constant=yes` means the instance was evaluated: a fully checked constant
instance supplies its own judgment and needs no nonconstant twin. Missing
source/instance facts still cannot establish declaration identity. Uninstantiated
generics are counted separately; a fixture's filename cannot prove
lifetime-bearing instantiation.

With `GTI_REGION_CHECK`'s `records` option, each instance also reports the
number of actual generic type arguments and how many have at least one
lifetime slot. This counts the HIR function or constructor substitutions and
the enclosing class's substitutions for methods and special members. Nested
argument types use the checker's ordinary type-slot layout. Parameter types,
borrowed values in a body, declaration names and fixture names do not supply
this evidence. Lifetime-only parameters are not type substitutions; the library
scanner treats those declarations separately from type-generic declarations.
This is structural type-argument coverage, not evidence that a particular call
bound a slot to a nonstatic lifetime or exercised a borrowing operation.

`arguments-complete=yes` means every counted argument had a complete slot
layout. A missing record, `arguments-complete=no`, or an incomplete layout is
unknown, including when the reported counts are zero. Collection is opt-in:
ordinary builds and reports without `records` do not inspect generic argument
layouts. These facts never change a body verdict or qualify an unjudged body.

The library audit matches actual instances by source file and UTF-8 byte offset
within each declaration, keeping same-named overloads separate. It counts
uninstantiated declarations separately from reached instances without a qualified
judgment and from unresolved argument metadata. An exported generic declaration
gets positive lifetime-argument coverage only from actual compiler facts; all
reached instances still need their independent judgments or explicit empty-body
accounting. Unknown argument metadata cannot be recorded as a known exception.

Strict source provenance also requires `--previous-source`,
`--previous-source-commit`, `--build-record` and `--previous-build-record`.
Each externally supplied optimized-build record has `source_commit`,
`compiler_sha256`, `stdlib_sha256`, `configuration` (Release, RelWithDebInfo or
MinSizeRel) and `llvm_version`. The stdlib digest is SHA256 over sorted compact
JSON mapping tracked source input paths to their content SHA256s. Both source
trees must be clean, their libraries must belong to them, and candidate/tool
corpus content must agree. Extra ignored source inputs fail provenance.
Rejection replay also compares exact placement and imported-source content.
These records bind evidence to an externally established build; a JSON claim
alone does not authenticate the compiler's origin.

Exact reviewed decisions are passed to the comparison layer. They may excuse
only their matching completed language disagreement, never a process error or
unknown result. A required or previously compiling case additionally needs an
explicit `compatibility_review` reference before a rejection can be approved.
No decisions are manufactured by the tooling.

`borrow_old_errors.py --source SOURCE/src/compiler --inventory FILE.json`
emits a source-qualified inventory for S2017, S2045 and S2127. Rows pin the file,
function, line, column and source hash and link historical purpose/fixture
metadata. `candidate_for_regions` is a migration candidate, not a validated
replacement. A mixed emission site needs classification at its semantic branch;
production logic must not inspect the diagnostic message string. Fixture hashes
and annotated lines are replay inputs, not proof of actual emission-site coverage.

Strict report replay runs the two historical `only_today` cases instead of
skipping them. Their original fault placements remain required; rejection of a
second fault alone cannot pass. Written-lifetime counterparts still provide the
separate single-fault coverage. A final native compiler run must resolve any
placement differences before these cases qualify.

Strict historical reports require every primary rejection to name an expected
function and line in the actual compiled source. Unsupported bodies disqualify
the report even when another body was rejected. Recorded primary identities
include kind, function, resolved file, line and column. Fresh replay must match
these identities as well as the verdict. Only the actual copied source path is
normalized between compilations. Missing identities require fresh evidence.

## Breaking the checker on purpose

`scripts/debug/borrow_breaks.py` asks which program would show a mistake in the checker. It
takes the breaks that `scripts/region_check_breaks.py` tries against the unit tests, and adds
some for mistakes that reviewers found. One build holds all of them:

```sh
python3 scripts/debug/borrow_breaks.py build --tree ../checker-copy
python3 scripts/debug/borrow_breaks.py run --tree ../checker-copy --unit unit.txt
```

Both `build --strict` and `run --strict` are required for mutation qualification.
They require the complete mutation and program inventory, unique applicable
anchors, an exact unmutated proof, and a real wrong verdict for every mutation.
Missing anchors, crashes, incomplete reports, unsupported outcomes and the
exploratory `coverage only`, `later` or `no program can catch` lists cannot pass.
The coordinator also runs the strict unit mutation drivers; this source-program
harness does not replace them.

For each break it names the first past report or generated pair that gets a wrong verdict.
Unsupported bodies, crashes and rejections at another place do not count and are listed apart.
A break that no program catches is a missing shape, a rule with a second one behind it, or a
rule that makes no difference; `--unit` marks those that a unit case catches.

`scripts/debug/borrow_library.py --compiler GTI --library stdlib` asks the same of the
library's own code, which the checker judges like any other. It gives each owner of the
library a function with a mistake that its author could make, in a private copy, and the same
function without the mistake. The break tool runs these programs too.

## Ways to build a program

`scripts/debug/borrow_routes.py --compiler GTI` asks whether the check of RFC 0021 reaches a
program at all. It calls functions of another module, of a package with its source and of a
compiled package, through `gti check`, a first build, a build without the cache, and a build
after an edit of the caller or of the callee. Each caller has a wrong twin. A build that
succeeds while nothing judged `main` is `built without a check` and fails.

## Checking region solutions

The RFC 0021 verifier checks the solver's result independently. Each
batch assigns up to 64 distinct loans or caller lifetimes to bits. Before
following a holding, the verifier checks that its region exists and that
every set bit names a source. Each source can occur in only one batch.

A compressed range of needs, holdings or dismissal scopes must split at a branch or join,
even when consecutive point numbers connect two blocks. The verifier
checks incoming paths at the first point of each range, including the
backward propagation of writable borrows. The tests in
`tests/unit/region_solver.cpp` also submit incomplete solutions to check
that the verifier rejects them.

## Past use-after-free reports

`scripts/debug/borrow_reports.py` runs a borrow checker over every use-after-free
reported so far, one program for each form of each report, and over programs written
by a reviewer from the rules of
[RFC 0021](https://github.com/lang-gti-official/rfcs/pull/23). Every program that must
be rejected is paired with the nearest valid one, so a checker that rejects everything
fails too.

Keep the source and oracle consistent when repairing a fixture. For example, the
#927 unwritten-result case must omit the result lifetime: its call borrows the
local holder and cannot store that reference beyond the holder. Its explicit-result
companion names the stored referent's lifetime and is valid. The pair differs only
in `get`'s signature, so the inventory's same-place check detects accidentally
turning the negative into the positive. Preserve a formerly mislabeled valid
program as an accepted control with a matching Rust program; do not relabel an
old measurement after changing its source or expected outcome.

```sh
python3 scripts/debug/borrow_reports.py run --compiler build-release/gti
python3 scripts/debug/borrow_reports.py run --only 'i1101_*' --gaps
python3 scripts/debug/borrow_reports.py run --checker new
python3 scripts/debug/borrow_reports.py rust
```

Programs that today's checker gets right live in exactly one of
`tests/ui/borrow/reports` and `tests/slow/borrow/reports`, according to their CPU budget.
The others are in `scripts/debug/borrow_reports/gaps` and are listed in `known_gaps.json`,
with what the checker does instead. The list fails when an entry is fixed or changes.
Then remove its line and move the program to the appropriate test tier; `gti-test --bless` adds the
annotations. `--checker new` uses the second list.

While the new checker runs beside today's, its verdict comes only from its own report.
A report that is missing, incomplete, contradicts itself or leaves out a body of the
program is `not judged`, which is a failure for every program. The outcome of the
compilation belongs to today's checker and is never used instead. Compiler crashes,
internal errors and resource limits remain fatal outcomes even when the report is
missing, incomplete or contains an unrelated primary location; strict instance
auditing must not hide them as missing judgments or placement failures. The bodies it checked
are compared with its own count of the program's bodies, with the MIR and with the
functions in the source. There is no MIR for a program that today's checker refuses. An
acceptance of such a program is `accepted, bodies not confirmed`, which is not right.

A rejection by the new checker counts only if its valid pair is not rejected too, and
only at the `place` in the entry: a function and the lines in it that an error may name.
An error in another place fails, and so does one without a line. The lines are:

- the statement that breaks the rule, and a later use of the borrow;
- if an owner ends too early: the borrow, the statement that lets it out and the end of
  the scope, but not the declaration of the owner;
- if the signature does not promise a lifetime: the statement that returns or stores the
  borrow.

The function must differ from the one in the valid pair, or name something that does.
Write the place from the source, before running any checker. `origin` is `source` for
such a place and `rewritten` for one first written with a checker's output in view and
then again from the source.

A compiler that runs longer than a minute or uses more than 4 GB has crashed.

Each program has a Rust equivalent where one exists. `rust` checks the recorded
verdicts and needs `rustc` on `PATH`. The Rust program writes the lifetimes that GTI
elides or infers. `approximate` marks an entry whose Rust program relates more than the
GTI signature does. Where GTI's rule differs from Rust's, the entry
says why. A new report adds its program, the nearest valid one and both Rust programs
to `entries.json`. Only the reviewer changes the programs in `reviewer/`, including
their `EXPECT` and `PAIR` lines.

## Borrow checker compile-time budget

`scripts/debug/borrow_checker_budget.py` measures the budget of
[RFC 0021](https://github.com/lang-gti-official/rfcs/pull/23): a full build, the
build after a one-line edit, editor diagnostics after an edit, peak memory, and how
much longer a function takes when it doubles in size. It alternates two compilers and
reports `ok`, `rework` or `stop` for each row, with the noise beside it.

```sh
python3 scripts/debug/borrow_checker_budget.py \
  --baseline ../rfc0021-baseline/build-release/gti --baseline-commit 97edb4e30 \
  --candidate build-release/gti --config projects.json
python3 scripts/debug/borrow_checker_budget.py --baseline build-release/gti \
  --candidate build-release/gti
```

The first command exits with 0 only if every budget row was measured for every
configured project, or waived by name with `--waive`, and none is over a limit or
uncertain. The baseline is always today's checker, never an earlier candidate. Build
it, with `gti_lsp`, in a detached worktree at the pinned commit (`git worktree add
--detach ../rfc0021-baseline 97edb4e30`) that no other task uses. A checker behind a flag also needs `--candidate-proof`, a
pattern in its output that shows it ran. The second command compares a compiler with
itself. It shows the noise of the machine and gives no verdict.

On macOS CPU time, instructions and memory are those of `gti` alone. A whole build can
hide the cost of one phase, so the generated functions are judged by their cost as
well as by their growth. The tool is run by hand; timing never gates CI.

## Failure capture and opt-in fuzzing

`scripts/debug/capture_compiler_failure.py` retains a replayable direct-source
or project failure bundle. Use `scripts/debug/reduce_compiler_failure.py` for
predicate-preserving reduction and `scripts/debug/decline_census.py` for
corpus-level attribution. `scripts/debug/feature_interactions.py` generates
bounded typed compositions and retains source, cases, logs and triage results.
The `fuzz/` libFuzzer harnesses exercise parsing, formatting and compiler paths
on demand. Reduce findings to deterministic regressions in the owning suite.
The [tool recipes and evidence](archive/verification.md#failure-capture-and-opt-in-fuzzing)
give command lines, profile boundaries and artifact formats.

## Historical anchors

The [feature and gate catalog](archive/verification.md#primary-targets),
[cross-phase coverage map](archive/verification.md#cross-phase-feature-coverage)
and [native LLVM admission records](archive/verification.md#native-llvm-admission-gates)
preserve the earlier inventories and their evidence. Consult the owning test
and current CTest registration for today's coverage. Older restrictions and
admission checkpoints describe the compiler and backend at the recorded stage.

<a id="built-in-expected-retirement-internal-0453"></a>
[Built-in expected retirement (internal, 0.453)](archive/verification.md#built-in-expected-retirement-internal-0453)

<a id="combined-03600-release-validation"></a>
[Combined 0.360.0 release validation](archive/verification.md#combined-03600-release-validation)

<a id="combined-03620-release-validation"></a>
[Combined 0.362.0 release validation](archive/verification.md#combined-03620-release-validation)

<a id="combined-lifetimestorage-and-payload-enum-release-gate"></a>
[Combined lifetime/storage and payload-enum release gate](archive/verification.md#combined-lifetimestorage-and-payload-enum-release-gate)

<a id="completion-acceptance-2026-10-08"></a>
[Completion acceptance (2026-10-08)](archive/verification.md#completion-acceptance-2026-10-08)

<a id="composable-io-and-mutable-buffer-validation"></a>
[Composable I/O and mutable-buffer validation](archive/verification.md#composable-io-and-mutable-buffer-validation)

<a id="container-iterator-completion-delivery-acceptance-2026-10-12"></a>
[Container iterator completion: delivery acceptance (2026-10-12)](archive/verification.md#container-iterator-completion-delivery-acceptance-2026-10-12)

<a id="documentation-reconciliation-capability-probes-2026-10-11"></a>
[Documentation reconciliation capability probes (2026-10-11)](archive/verification.md#documentation-reconciliation-capability-probes-2026-10-11)

<a id="ephemeral-borrowed-carrier-receivers"></a>
[Ephemeral borrowed-carrier receivers](archive/verification.md#ephemeral-borrowed-carrier-receivers)

<a id="low-level-memory-phase-1"></a>
[Low-level memory Phase 1](archive/verification.md#low-level-memory-phase-1)

<a id="native-llvm-admission-gates"></a>
[Native LLVM Admission Gates](archive/verification.md#native-llvm-admission-gates)

<a id="optional-raw-audit-and-combined-reconciliation"></a>
[Optional raw audit and combined reconciliation](archive/verification.md#optional-raw-audit-and-combined-reconciliation)

<a id="panic-adoption-in-formatting-and-stdout"></a>
[Panic adoption in formatting and stdout](archive/verification.md#panic-adoption-in-formatting-and-stdout)

<a id="panic-expected-ergonomics-and-library-contract-diagnostics"></a>
[Panic, expected ergonomics, and library contract diagnostics](archive/verification.md#panic-expected-ergonomics-and-library-contract-diagnostics)

<a id="programmable-allocation-and-cleanup-bound-resource-leases"></a>
[Programmable allocation and cleanup-bound resource leases](archive/verification.md#programmable-allocation-and-cleanup-bound-resource-leases)

<a id="release-bug-closure-after-panic-adoption"></a>
[Release bug closure after panic adoption](archive/verification.md#release-bug-closure-after-panic-adoption)

<a id="safe-atomic-waiting-2026-10-12"></a>
[Safe atomic waiting (2026-10-12)](archive/verification.md#safe-atomic-waiting-2026-10-12)

<a id="scoped-concurrency-04050"></a>
[Scoped concurrency (0.405.0)](archive/verification.md#scoped-concurrency-04050)

<a id="shared-failure-cleanup-0402-2"></a>
[Shared failure cleanup (0.402.2)](archive/verification.md#shared-failure-cleanup-04022)

<a id="shared-failure-cleanup-04022"></a>
[Shared failure cleanup (0.402.2)](archive/verification.md#shared-failure-cleanup-04022)

<a id="shared-normal-exit-cleanup-04211"></a>
[Shared normal-exit cleanup (0.421.1)](archive/verification.md#shared-normal-exit-cleanup-04211)

<a id="source-prefix-ownership-and-allocation-abort-acceptance-03970"></a>
[Source prefix ownership and allocation abort acceptance (0.397.0)](archive/verification.md#source-prefix-ownership-and-allocation-abort-acceptance-03970)

<a id="standard-library-adoption-campaign"></a>
[Standard-library adoption campaign](archive/verification.md#standard-library-adoption-campaign)

<a id="stored-borrow-aggregates-and-integral-enum-formatting"></a>
[Stored-borrow aggregates and integral-enum formatting](archive/verification.md#stored-borrow-aggregates-and-integral-enum-formatting)

<a id="unsafe-declaration-keyword-migration-and-dependency-warnings"></a>
[Unsafe declaration keyword migration and dependency warnings](archive/verification.md#unsafe-declaration-keyword-migration-and-dependency-warnings)
