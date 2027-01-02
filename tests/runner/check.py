#!/usr/bin/env python3
"""The gti_test_ui gate: gti-test's own behaviour, then tidy and the cases.

usage: check.py <gti-test> [--jobs N] [--junit FILE] [--json FILE]
                [--without-cases | --without-ui | --shard I/N]

Without options it runs the self-test, tidies every root and runs the cases
of tests/ui, tests/project and tests/lsp. `--without-ui` leaves tests/ui's
cases to the sharded `gti_test_ui_<i>` entries (tests/gti_test.cmake), which
run `gti-test tests/ui --shard I/N` directly; tidy still covers tests/ui.
`--without-cases` stops after the self-test and tidy. `--shard I/N` runs only
shard I of every root's cases (gti-test's stable path hash) and leaves the
self-test and tidy to one `--without-cases` run: the sanitizer workflow splits
the instrumented corpus this way. `--json FILE` keeps the runner's per-case
report, which the case run also reads to print its progress.

The self-test drives gti-test over tests/runner/fixtures and checks every
outcome class it reports: pass, wrong/missing/unmatched annotations, stdout
mismatch, internal compiler error, crash, CPU and wall-clock limits, bless
(including its refusals), tidy, sharding, JSON, --isolate and --package;
and the other test kinds: parse-only modes, analysis options, and the mir,
llvm-ir, diagnostics and format snapshots with their failure and bless paths.
"""

import json
import os
from xml.etree import ElementTree
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests/runner/fixtures"


LAST_RUN = Path(tempfile.mkdtemp(prefix="gti-test-self-")) / "last-run"


def run(runner, *args, env=None, cwd=ROOT, fixtures=True):
    environment = dict(os.environ)
    environment.pop("CI", None)
    environment.pop("GTI_TEST_SELF_TEST", None)
    # The self-test's runs keep their own --failed record; the real run's
    # stays beside the runner for `gti-test --failed`.
    if fixtures:
        environment["GTI_TEST_LAST_RUN"] = str(LAST_RUN)
    if fixtures:
        environment["GTI_TEST_SELF_TEST"] = "1"
    environment.update(env or {})
    # Self-test runs are small; the real runs are bounded by their CTest
    # entry or workflow step (an instrumented run takes most of an hour).
    result = subprocess.run([str(runner), *map(str, args)], cwd=cwd,
                            env=environment, capture_output=True, text=True,
                            timeout=600 if fixtures else None)
    return result.returncode, result.stdout + result.stderr


def scaled(factor):
    """GTI_TEST_TIME_SCALE for a self-test run that tightens the limits.

    A fixture's factor is relative to the runner it tests: the ambient scale
    (an instrumented runner's workflow sets 50) says how much slower that
    runner and the programs it builds are, so it multiplies the factor. A
    replaced scale let a sanitized `gti --emit-mir` exceed a transcript's
    0.1 x 20 s and report a timeout instead of its wrong exit code (sanitizer
    run 45004167431). The cases meant to time out never finish, so a larger
    limit only delays them. Work the runner does not instrument (a shell
    loop) is not slower and keeps an absolute scale.
    """
    try:
        ambient = float(os.environ.get("GTI_TEST_TIME_SCALE") or 1)
    except ValueError:
        ambient = 1
    return repr(factor * (ambient if ambient > 0 else 1))


def expect(condition, message, output=""):
    if not condition:
        sys.stderr.write(f"FAIL gti-test self-test: {message}\n{output}\n")
        sys.exit(1)


def block(output, status, name):
    """The failure block for one test, or ''."""
    match = re.search(rf"^{status} \S*{re.escape(name)} .*?(?=^\S|\Z)", output,
                      re.M | re.S)
    return match.group(0) if match else ""


def admission_evidence_test(runner):
    """The test-only evidence command preserves bytes and fails closed."""
    with tempfile.TemporaryDirectory(prefix="gti-admission-self-") as directory:
        root = Path(directory)
        (root / "stdlib").symlink_to(ROOT / "stdlib", target_is_directory=True)
        source = root / "main.gti"
        source.write_text("int main() { return 0; }\n")
        inputs = root / "inputs.json"
        inputs.write_text(json.dumps(["main.gti"]))
        tool = ROOT / "scripts/llvm_admission_evidence.py"
        captures = [root / "ordinary", root / "validation"]
        for index, output in enumerate(captures):
            argv = [sys.executable, str(tool), "capture", "--root", str(root),
                    "--runner", str(runner), "--output", str(output),
                    "--inputs", str(inputs)]
            if index:
                argv += ["--validation"]
            result = subprocess.run(argv, capture_output=True, text=True, timeout=120)
            expect(result.returncode == 0, "admission evidence capture succeeds",
                   result.stdout + result.stderr)
            manifest = json.loads((output / "manifest.json").read_text())
            for entry in manifest["cases"].values():
                artifact = output / entry["directory"] / "module.o"
                expect(artifact.is_file() and artifact.stat().st_size > 0,
                       "admitted evidence contains native object bytes", str(artifact))
        examples = root / "examples"
        examples.mkdir()
        (examples / "unnumbered.gti").write_text("int main() { return 0; }\n")
        default_output = root / "default-corpus"
        result = subprocess.run(
            [sys.executable, str(tool), "capture", "--root", str(root),
             "--runner", str(runner), "--output", str(default_output)],
            capture_output=True, text=True, timeout=120)
        expect(result.returncode == 0 and set(json.loads(
            (default_output / "manifest.json").read_text())["sources"]) ==
            {"examples/unnumbered.gti"},
            "default corpus includes examples without numeric prefixes",
            result.stdout + result.stderr)
        def compare():
            return subprocess.run([sys.executable, str(tool), "compare",
                                   *map(str, captures)], capture_output=True,
                                  text=True, timeout=30)
        result = compare()
        expect(result.returncode == 0, "validation preserves plan/IR/object bytes",
               result.stdout + result.stderr)
        manifest_path = captures[1] / "manifest.json"
        manifest = json.loads(manifest_path.read_text())
        entry = next(iter(manifest["cases"].values()))
        plan = captures[1] / entry["directory"] / "plan.txt"
        original = plan.read_bytes()
        plan.write_bytes(original + b"forged occurrence\n")
        result = compare()
        expect(result.returncode == 1 and "evidence changed" in result.stdout,
               "changed admission evidence is rejected", result.stdout)
        plan.write_bytes(original)
        manifest["complete"] = False
        manifest_path.write_text(json.dumps(manifest))
        result = compare()
        expect(result.returncode == 1 and "incomplete" in result.stdout,
               "incomplete admission capture is rejected", result.stdout)
        code, out = run(runner, "--llvm-admission-evidence", source,
                        captures[0], "O0")
        expect(code == 1 and "already exists" in out,
               "evidence cannot reuse a stale directory", out)
        source.write_text("//@ execution-profile: concurrent\nint main() { return 0; }\n")
        code, out = run(runner, "--llvm-admission-evidence", source,
                        root / "concurrent", "O0")
        expect(code == 0 and "ExecutionProfile.Concurrent" in
               (root / "concurrent/plan.txt").read_text(),
               "evidence preserves the input execution profile", out)
        library = root / "library.gti"
        library.write_text("int seed() { return 7; }\nmut int current = seed();\n"
                           "int answer(int value) { return current; }\n")
        request = {"source": "library.gti", "execution-profile": "single-threaded",
                   "program": {"kind": "library", "exports": [
                       {"function": "answer", "symbol": "embedded_answer"}]}}
        inputs.write_text(json.dumps([request]))
        library_captures = [root / "library-before", root / "library-after"]
        for output in library_captures:
            result = subprocess.run(
                [sys.executable, str(tool), "capture", "--root", str(root),
                 "--runner", str(runner), "--output", str(output),
                 "--inputs", str(inputs), "--validation"],
                capture_output=True, text=True, timeout=120)
            expect(result.returncode == 0, "library evidence preserves exports",
                   result.stdout + result.stderr)
        command = [sys.executable, str(tool), "compare", *map(str, library_captures)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=30)
        expect(result.returncode == 0, "library evidence compares exact artifacts",
               result.stdout + result.stderr)
        manifest_path = library_captures[1] / "manifest.json"
        manifest = json.loads(manifest_path.read_text())
        entry = next(iter(manifest["cases"].values()))
        ir = (library_captures[1] / entry["directory"] / "module.ll").read_text()
        expect("embedded_answer" in ir, "library export reaches LLVM evidence", ir[:300])
        manifest["configurations"]["library.gti"]["program"]["exports"][0]["symbol"] = "other"
        manifest_path.write_text(json.dumps(manifest))
        result = subprocess.run(command, capture_output=True, text=True, timeout=30)
        expect(result.returncode == 1 and "incomparable input configurations" in result.stdout,
               "different export requests cannot compare as equivalent", result.stdout)
        code, out = run(runner, "--llvm-admission-evidence", library,
                        root / "invalid-export", "O0", "--library", "answer=")
        expect(code == 1 and "invalid evidence library export" in out,
               "malformed export request is rejected", out)
        code, out = run(runner, "--llvm-admission-evidence", source,
                        root / "explicit-profile", "O0", "--execution-profile", "single-threaded")
        expect(code == 0 and "ExecutionProfile.Concurrent" not in
               (root / "explicit-profile/plan.txt").read_text(),
               "provider-selected profile overrides standalone directive", out)
        source.write_text("int main() { return undefined_name; }\n")
        code, out = run(runner, "--llvm-admission-evidence", source,
                        root / "invalid", "O0")
        expect(code == 1 and "GTI-S2001" in out,
               "failed compilation cannot become admission evidence", out)

def ui_evidence_test(runner):
    # The existing coverage claim must follow actual shard selection, not the
    # self-test/tidy entry or a second implementation of the shard hash.
    sys.path.insert(0, str(ROOT / "tests"))
    try:
        audit = runpy.run_path(str(ROOT / "tests/llvm_coverage_evidence_test.py"))
    finally:
        sys.path.pop(0)
    with tempfile.TemporaryDirectory(prefix="gti-ui-evidence-") as raw:
        root = Path(raw).resolve()
        relative = "tests/ui/owner.gti"
        source = root / relative
        source.parent.mkdir(parents=True)
        original = "// Execution evidence.\n//@ run-pass\nint main() { return 0; }\n"
        source.write_text(original)
        report = {"rows": [{"state": "implemented", "acceptance": {
            "test": "gti_test_ui", "assertion": relative}}]}
        inventory = {f"gti_test_ui_{i}": {
            "command": [str(runner), str(source.parent), "--shard", f"{i}/2"],
            "properties": [{"name": "LABELS", "value": ["gti-test-ui"]},
                           {"name": "WORKING_DIRECTORY", "value": str(root)}]}
            for i in (1, 2)}
        resolve = audit["ui_profile_sources"]
        records = resolve(report, root, inventory)
        expect(records[relative]["source"] == original and
               records[relative]["execution-profile"] == "single-threaded" and
               records[relative]["shard"] in inventory,
               "UI evidence uses the exact source and registered shard", records)
        source.write_text(original.replace("//@ run-pass", "//@ run-pass\n//@ execution-profile: concurrent"))
        expect(resolve(report, root, inventory)[relative]["execution-profile"] == "concurrent",
               "UI evidence preserves the parsed execution profile", records)

        def rejected(entries, message):
            try:
                resolve(report, root, entries)
            except AssertionError as error:
                expect(message in str(error), "UI evidence rejection", str(error))
            else:
                raise AssertionError("invalid UI execution evidence was accepted")

        for directive in ("check-pass", "run-pass\n//@ define: EXTRA",
                          "run-pass\n//@ opt: O3\n//@ reason: control"):
            source.write_text(original.replace("run-pass", directive))
            rejected(inventory, "not probe-compatible")
        source.write_text(original)
        rejected({}, "exactly one registered")
        duplicate = dict(inventory)
        duplicate["duplicate"] = inventory[records[relative]["shard"]]
        rejected(duplicate, "exactly one registered")


def self_test(runner):
    admission_evidence_test(runner)
    ui_evidence_test(runner)
    code, out = run(runner, FIXTURES / "pass", "--jobs", "2")
    expect(code == 0 and "RESULT ok: 8 passed, 0 failed" in out,
           "passing fixtures pass", out)

    code, out = run(runner, FIXTURES / "fail", "--jobs", "2")
    expect(code == 1 and "RESULT fail: 0 passed, 5 failed" in out,
           "failing fixtures fail", out)
    wrong = block(out, "FAIL", "wrong_code.gti")
    expect("expected: ERROR GTI-S9999 at line 3" in wrong and
           "actual:   ERROR GTI-S2001 at line 3" in wrong and
           "rerun: " in wrong and "--bless" in wrong,
           "wrong code shows expected, actual, rerun and bless", out)
    expect("actual:   ERROR GTI-S2001 at line 4" in
           block(out, "FAIL", "unannotated.gti"),
           "an unannotated error fails", out)
    unmatched = block(out, "FAIL", "unmatched.gti")
    expect("expected: ERROR GTI-S2001 at line 4" in unmatched and
           "actual:" not in unmatched, "an unmatched annotation fails", out)
    expect("-expected\n      +actual" in block(out, "FAIL", "wrong_stdout.gti"),
           "stdout mismatch shows a diff", out)
    revision = block(out, "FAIL", "wrong_revision.gti")
    expect("[bad] stdout differs" in revision and "[good]" not in revision,
           "a failing revision is named and a passing one is not", out)

    faults = {"GTI_TEST_TIME_SCALE": scaled(0.1)}
    # A sanitized runner's handler reports the SIGSEGV itself. On Linux it
    # then exits with status 1 unless told to abort (macOS aborts by default),
    # and the runner would report an ordinary exit instead of a signal
    # (sanitizer run 44292710563). The option means nothing to a plain runner.
    sanitizer = os.environ.get("ASAN_OPTIONS", "")
    faults["ASAN_OPTIONS"] = ":".join(filter(None, [sanitizer, "abort_on_error=1"]))
    code, out = run(runner, FIXTURES / "faults", "--jobs", "2", env=faults)
    expect(code == 1, "faults fail the run", out)
    # A sanitized runner's handler reports the SIGSEGV and then aborts.
    crash = block(out, "CRASH", "crash.gti")
    expect("the worker died with SIGSEGV" in crash or
           "the worker died with SIGABRT" in crash,
           "a crash is attributed to its case", out)
    expect("never blessable" in block(out, "ICE", "ice.gti"),
           "an internal compiler error is reported", out)
    expect("exception escaped" in block(out, "ICE", "throw.gti"),
           "an escaping exception is an internal compiler error", out)
    expect("CPU limit" in block(out, "TIMEOUT", "spin.gti"),
           "a spinning case exceeds its CPU limit", out)
    expect("wall time" in block(out, "TIMEOUT", "hang.gti"),
           "a hanging case reaches the wall-clock backstop", out)
    expect(re.search(r"RESULT fail: 1 passed, 0 failed, 2 ice, 2 timeout, "
                     r"1 crash", out), "a restarted worker keeps running cases",
           out)

    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "ui"
        shutil.copytree(FIXTURES / "fail", work)
        shutil.copy(FIXTURES / "faults/cases/ice.gti", work / "annotations")
        before = {path: path.read_text() for path in work.rglob("*.gti")}

        code, out = run(runner, work, "--bless", env={"CI": "true"})
        expect(code == 2 and "refused" in out, "bless is refused under CI", out)
        expect(all(path.read_text() == text for path, text in before.items()),
               "a refused bless changes nothing", out)

        stdout_test = work / "run/wrong_stdout.gti"
        code, out = run(runner, stdout_test, "--bless")
        expect(code == 1 and "not blessed: the expected output is `//@ stdout:`"
               in out and stdout_test.read_text() == before[stdout_test],
               "bless leaves `//@` lines alone without --bless-directives", out)
        code, out = run(runner, work, "--bless", "--bless-directives", "--jobs",
                        "2")
        expect(code == 1 and "ICE" in out and out.count("BLESSED") == 4,
               "bless rewrites failures but not the internal error", out)
        ice = work / "annotations/ice.gti"
        expect(ice.read_text() == before[ice], "an ICE is never blessed", out)
        declared = work / "annotations/unannotated.gti"
        expect(declared.read_text() == before[declared] and
               "not blessed: a check-pass test" in out,
               "bless keeps a declared check-pass test failing", out)
        ice.unlink()
        declared.unlink()
        code, out = run(runner, work, "--jobs", "2")
        expect(code == 0, "blessed tests pass", out)
        wrong = (work / "annotations/wrong_code.gti").read_text()
        expect("//~ ERROR GTI-S2001" in wrong and "S9999" not in wrong,
               "bless rewrote the annotation", wrong)
        unmatched = (work / "annotations/unmatched.gti").read_text()
        expect(unmatched.count("//~") == 1, "bless dropped the stale annotation",
               unmatched)
        stdout = (work / "run/wrong_stdout.gti").read_text()
        expect("//@ stdout: actual" in stdout and "expected" not in stdout,
               "bless rewrote the inline stdout", stdout)
        revision = (work / "run/wrong_revision.gti").read_text()
        expect("//@[bad] stdout: actual" in revision and
               "expected" not in revision,
               "bless rewrote the revision's inline stdout", revision)

    code, out = run(runner, FIXTURES / "format")
    expect(code == 1 and "is not idempotent" in block(out, "FAIL", "drift.gti"),
           "format-stable fails when formatting is not a fixed point", out)
    kinds_self_test(runner)
    ergonomics_self_test(runner)
    reporting_self_test(runner)
    single_use_preamble_test(runner)
    project_self_test(runner)
    if (runner.parent / "gti_lsp").exists():
        lsp_self_test(runner)

    code, out = run(runner, "--tidy", "--root", FIXTURES / "tidy")
    for problem in ("unknown directive 'check-pas'", "no_purpose.gti: the first line",
                    "format-stable needs a check-pass test without annotations",
                    "orphan.stdout: expected output without a test",
                    "top_level.gti: tests live in a subdirectory",
                    "orphan_snapshot.mir: expected file without `//@ snapshot: mir`",
                    "unblessed.gti: no unblessed.stderr",
                    "oversized.formatted: snapshot is 450 lines, over the 400-line "
                    "limit; narrow it",
                    "bad_check.gti: line 0: CHECK patterns need",
                    "bad_check_kind.gti: line 3: patterns are",
                    "revision 'third' is not declared",
                    "stray_revision.fourth.stdout: expected output without a test",
                    "project/test.transcript: line 2: expectations follow",
                    "project/test.transcript: line 4: exit codes are",
                    "bad_overlay.gti: line 0: stdlib-overlay names "
                    "'missing.gti', which is neither a section nor",
                    "native_check.gti: line 0: C/C++ sections and native-args "
                    "need build-pass",
                    "reserved_native_args.gti: line 0: native-args cannot pass '-o'",
                    "signal_run_pass.gti: line 4: configuration flag '9bad'",
                    "signal_run_pass.gti: line 5: env is written",
                    "signal_run_pass.gti: line 0: exit-signal needs run-fail",
                    "allow_warnings.gti: line 2: allow-warnings is only for a "
                    "gti-test.defaults file",
                    "tidy/bad/gti-test.defaults: defaults files are for "
                    "directive-less roots",
                    "bad_option.jsonl: line 2: a transcript takes only "
                    "`//@ execution-profile:`, `//@ raw-pointer-audit:`",
                    "bad_sections.gti: line 3: execution-profile must be",
                    "bad_sections.gti: line 0: `step 2 other.gti` edits "
                    "'other.gti', which is not a .gti file section",
                    "bad_sections.gti: line 0: disk-only names 'missing.gti'",
                    "bad_sections.gti: line 9: annotations belong in opened "
                    ".gti documents",
                    "bad_args.gti: line 3: args has an unterminated quote",
                    "new_directives.gti: line 5: 'constexpr-depth' must be an "
                    "integer from 1",
                    "new_directives.gti: line 6: target 'nonsense' is not a "
                    "supported triple",
                    "new_directives.gti: line 0: analyze tests stop before "
                    "HIR",
                    "project/test.transcript: line 5: environment lines are "
                    "`env NAME=value`",
                    "project/test.transcript: line 6: `unset NAME` names one "
                    "variable",
                    "project/test.transcript: line 8: a `$ tty:` command's "
                    "output is all `stdout:`",
                    "project/test.transcript: `slow` is only legal under a "
                    "slow/ directory",
                    "round4_directives.gti: line 5: INFO and HINT annotations "
                    "are for LSP tests",
                    "round4_directives.gti: line 0: no-prelude is for "
                    "analyze-pass/analyze-fail tests",
                    "round4_directives.gti: line 0: snapshot: "
                    "optimization-report is checked by `// CHECK:` patterns",
                    "round4_directives.gti: line 0: stdout/stdout-closed/",
                    "parse_snapshot.gti: line 0: a diagnostics snapshot of a "
                    "parse test needs parse-fail"):
        expect(code == 1 and problem in out, f"tidy reports {problem}", out)
    code, out = run(runner, "--tidy", "--root", FIXTURES / "pass")
    expect(code == 0, "tidy accepts the passing fixtures", out)

    _, full = run(runner, FIXTURES / "pass", "--list")
    _, first = run(runner, FIXTURES / "pass", "--list", "--shard", "1/2")
    _, second = run(runner, FIXTURES / "pass", "--list", "--shard", "2/2")
    expect(sorted(first.splitlines() + second.splitlines()) ==
           sorted(full.splitlines()) and len(full.splitlines()) == 8,
           "shards partition the tests", full + first + second)

    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "report.json"
        code, out = run(runner, FIXTURES / "pass", "--isolate", "--json", report)
        expect(code == 0 and "isolated (0 in-process" in out,
               "--isolate agrees and counts in-process cases", out)
        rows = [json.loads(line) for line in report.read_text().splitlines()]
        expect(len(rows) == 8 and all("cpu" in row for row in rows),
               "the JSON report has one row per test", report.read_text())


def retained_assertion_test(runner):
    # Migration must preserve related-note and silent-runtime assertions in
    # both the linked compiler and the isolated CLI execution path.
    fixture = ROOT / "tests/ui/borrow/retained-storage/o0/record_first_owner_write.gti"
    with tempfile.TemporaryDirectory() as directory:
        case = Path(directory) / "case.gti"
        for isolated in ((), ("--isolate",)):
            case.write_text(fixture.read_text())
            code, out = run(runner, case, *isolated, fixtures=False)
            expect(code == 0, "retained-borrow note matches" + str(isolated), out)
            case.write_text(case.read_text().replace(
                "//@ diagnostic-note: Retained borrow originates here.",
                "//@ diagnostic-note: deliberately absent note"))
            before = case.read_text()
            code, out = run(runner, case, *isolated, "--bless", fixtures=False)
            expect(code == 1 and "diagnostic note containing" in out and
                   case.read_text() == before,
                   "missing note fails and cannot be blessed" + str(isolated), out)
            case.write_text("// A silent program satisfies stderr-empty.\n"
                            "//@ run-pass\n//@ stderr-empty\nint main() { return 0; }\n")
            code, out = run(runner, case, *isolated, fixtures=False)
            expect(code == 0, "empty stderr passes" + str(isolated), out)
            noisy = (FIXTURES / "pass/basic/run_exit.gti").read_text().replace(
                "//@ stderr-contains: index_out_of_bounds", "//@ stderr-empty")
            case.write_text(noisy)
            code, out = run(runner, case, *isolated, fixtures=False)
            expect(code == 1 and "expected: empty stderr" in out,
                   "nonempty stderr fails" + str(isolated), out)
        # `stderr` compares the whole of standard error, unlike
        # `stderr-contains`.
        exact = (FIXTURES / "pass/basic/run_exit.gti").read_text()
        source = exact.replace("//@ stderr-contains: index_out_of_bounds",
                               "//@ stderr: index_out_of_bounds")
        expect(source != exact, "the fixture expects standard error", exact)
        case.write_text(source)
        code, out = run(runner, case, fixtures=False)
        expect(code == 1 and "expected: stderr exactly" in out,
               "a part of standard error is not all of it", out)
        case.write_text("// Revision expectations retain the silent-stderr check.\n"
                        "//@ run-pass\n//@ revisions: first second\n"
                        "//@[first] stderr-empty\n//@[second] stderr-empty\n"
                        "int main() { return 0; }\n")
        code, out = run(runner, case, fixtures=False)
        expect(code == 0, "stderr-empty works in revisions", out)
        for directive in ("//@ diagnostic-note:", "//@ stderr-empty: text"):
            case.write_text("// Malformed assertions are rejected.\n" + directive +
                            "\nint main() { return 0; }\n")
            code, out = run(runner, case, fixtures=False)
            expect(code == 1 and "invalid test" in out, "invalid assertion fails", out)


def package_self_test(runner):
    """--package: a run test as a precompiled library and a client."""
    package = FIXTURES / "package"
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "report.jsonl"
        code, out = run(runner, package / "ok", "--package", "--json", report)
        expect(code == 0 and "1 passed, 0 failed" in out and "1 skipped" in out,
               "--package splits a run test, keeps its lines and file name, "
               "and skips a check", out)
        rows = {row["path"]: row for row in map(json.loads,
                                               report.read_text().splitlines())}
        bodies = rows["tests/runner/fixtures/package/ok/split.gti"].get(
            "sourceBodies")
        expect(isinstance(bodies, int) and bodies > 0,
               "the report counts the library bodies the client compiled",
               report.read_text())
        code, out = run(runner, package / "ok", "--package",
                        "--package-compare", report)
        expect(code == 0, "the same count passes --package-compare", out)
        fewer = Path(directory) / "fewer.jsonl"
        fewer.write_text(report.read_text().replace(
            f'"sourceBodies":{bodies}', '"sourceBodies":0'))
        code, out = run(runner, package / "ok", "--package",
                        "--package-compare", fewer)
        expect(code == 1 and f"compiles {bodies} of the library's bodies from "
               "source, 0 in the compared run" in block(out, "FAIL", "split.gti"),
               "--package-compare fails a test that lost precompiled code", out)
    code, out = run(runner, package / "fail", "--package")
    expect(code == 1 and "0 passed, 2 failed" in out and
           "passes as a package now: remove `//@ package-fails:" in
           block(out, "FAIL", "known.gti") and
           "+from the library" in block(out, "FAIL", "runtime.gti"),
           "a stale package-fails marker and a wrong package run fail", out)
    code, out = run(runner, package / "fail" / "known.gti")
    expect(code == 0, "package-fails does not apply without --package", out)


def single_use_preamble_test(runner):
    # Check the cache decision directly so a slower host cannot change the test.
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        first, second = work / "first.gti", work / "second.gti"
        for source in (first, second):
            source.write_text("import std.string;\nint main() { return 0; }\n")
        report = work / "report.jsonl"
        for cases, expected in (((first,), [False]), ((first, second), [False, True])):
            code, out = run(runner, "--jobs", "1", "--json", report, *cases,
                            env={"GTI_TEST_TIME_SCALE": scaled(8)})
            expect(code == 0, "standalone and shared-prefix checks pass", out)
            rows = [json.loads(line) for line in report.read_text().splitlines()]
            expect(sorted(row.get("cold", -1) for row in rows) == expected,
                   "only a reusable prefix needs a cold build", str(rows))


def reporting_self_test(runner):
    """--opt, --filter, --slowest, --cpu-budget, argument checks, one-pass
    bless of rendered diagnostics."""
    code, out = run(runner, FIXTURES / "opt")
    expect(code == 1 and "CHECK-NOT at line 6: `alloca`" in
           block(out, "FAIL", "follows.gti"),
           "without the override a run test builds unoptimized", out)
    for override in ((("--opt", "O3"), {}), ((), {"GTI_TEST_OPT": "O3"})):
        code, out = run(runner, FIXTURES / "opt", *override[0], env=override[1])
        expect(code == 0 and "RESULT ok: 2 passed" in out,
               f"--opt O3 / GTI_TEST_OPT reach unpinned run tests {override}",
               out)
    code, out = run(runner, FIXTURES / "opt", "--opt", "O2")
    expect(code == 2 and "is O0 or O3" in out, "--opt rejects other levels", out)

    code, out = run(runner, FIXTURES / "pass", "--filter", r"run_\w+\.gti$",
                    "--lsp", "/nonexistent/gti_lsp", "--list")
    expect(code == 0 and sorted(Path(line.partition(" ")[0]).name
                                for line in out.splitlines()) ==
           ["run_exit.gti", "run_output.gti"], "--filter selects by regex", out)
    code, out = run(runner, FIXTURES / "pass", "--filter", "(")
    expect(code == 2 and "--filter" in out, "a bad regex is a usage error", out)
    code, out = run(runner, FIXTURES / "pass", "--slowest", "3")
    expect(code == 0 and out.count("\nSLOW ") == 3 and "BUDGET" not in out,
           "--slowest lists the most expensive tests", out)
    code, out = run(runner, FIXTURES / "pass", "--cpu-budget", "1000")
    expect(code == 0 and re.search(r"BUDGET ok: [\d.]+ of 1000.0 cpu-s", out),
           "a run within its CPU budget passes and says so", out)
    code, out = run(runner, FIXTURES / "pass", env={"GTI_TEST_CPU_BUDGET":
                                                    "0.001"})
    expect(code == 1 and "BUDGET fail:" in out and out.count("\nSLOW ") == 8
           and "RESULT ok" in out,
           "a run over its CPU budget fails, listing the slowest tests", out)

    for use in ("never", "always"):
        code, out = run(runner, FIXTURES / "pass", "--preamble", use)
        expect(code == 0, f"--preamble {use} agrees", out)
    code, out = run(runner, FIXTURES / "pass", "--preamble", "once")
    expect(code == 2 and "--preamble takes never or always" in out,
           "an unknown --preamble is a usage error", out)

    code, out = run(runner, "tests/ui/a\nb")
    expect(code == 2 and "holds a line break" in out and "Traceback" not in out,
           "an argument with a line break is a usage error", out)

    code, out = run(runner, FIXTURES / "pass", "--filter", "matches-no-test")
    expect(code == 1 and "RESULT fail: 0 passed" in out and
           "no tests selected" in out and "RESULT ok" not in out,
           "a run that selects no test does not report success", out)
    missing = FIXTURES / "pass/missing"
    code, out = run(runner, missing, FIXTURES / "pass")
    expect(code == 2 and f"'{missing}' is no file or directory" in out and
           "RESULT" not in out,
           "a path that does not exist is named, beside one that does", out)
    code, out = run(runner, FIXTURES / "pass", "run_exit", "run_output", "--list")
    expect(code == 0 and len(out.splitlines()) == 2,
           "each argument that is no path selects tests by name", out)

    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "ui"
        (work / "x").mkdir(parents=True)
        test = work / "x/rendered.gti"
        test.write_text("// Rendered diagnostics bless with the annotations.\n"
                        "//@ snapshot: diagnostics\n"
                        "int main() {\n  return missing;\n}\n")
        code, out = run(runner, test, "--bless")
        expect(code == 0 and out.count("BLESSED") == 2 and
               "//~ ERROR GTI-S2001" in (work / "x/rendered.stderr").read_text(),
               "one bless writes the annotation and the .stderr quoting it", out)
        code, out = run(runner, test)
        expect(code == 0, "the once-blessed test passes", out)


def ergonomics_self_test(runner):
    """--failed, --junit, --changed and its budget, default roots, strays."""
    run(runner, FIXTURES / "fail", "--jobs", "2")
    code, out = run(runner, FIXTURES / "pass", FIXTURES / "fail", "--failed",
                    "--jobs", "2")
    expect(code == 1 and "RESULT fail: 0 passed, 5 failed" in out,
           "--failed re-runs exactly the last run's failures", out)
    run(runner, FIXTURES / "pass", "--jobs", "2")
    code, out = run(runner, FIXTURES / "pass", "--failed")
    expect(code == 0 and "no failed tests" in out,
           "--failed after a clean run runs nothing", out)

    with tempfile.TemporaryDirectory() as directory:
        junit = Path(directory) / "junit.xml"
        run(runner, FIXTURES / "fail", "--jobs", "2", "--junit", junit)
        suite = ElementTree.parse(junit).getroot().find("testsuite")
        cases = suite.findall("testcase")
        expect(suite.get("failures") == "5" and len(cases) == 5 and
               all(case.find("failure") is not None for case in cases),
               "--junit writes one failing testcase per failure",
               junit.read_text())

    with tempfile.TemporaryDirectory() as directory:
        repository = Path(directory)
        tests = repository / "tests/ui/changed"
        shutil.copytree(FIXTURES / "changed", tests)
        git = ["git", "-C", str(repository), "-c", "user.name=t",
               "-c", "user.email=t@t", "-c", "commit.gpgsign=false"]
        subprocess.run(git + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "."], check=True)
        subprocess.run(git + ["commit", "-qm", "base"], check=True)
        base = subprocess.run(git + ["rev-parse", "HEAD"], check=True,
                              capture_output=True, text=True).stdout.strip()
        code, out = run(runner, "--changed", base, cwd=repository)
        expect(code == 0 and "no changed tests" in out,
               "--changed with no change runs nothing", out)
        (tests / "cheap.gti").write_text((tests / "cheap.gti").read_text() +
                                         "// edited\n")
        (tests / "other.stdout").write_text("x\n")
        code, out = run(runner, "--changed", base, "--list", cwd=repository)
        expect(code == 0 and "cheap.gti" in out and "other.gti" in out and
               "budget.gti" not in out,
               "--changed selects edited tests and their companions", out)
        (tests / "other.stdout").unlink()
        (tests / "budget.gti").write_text((tests / "budget.gti").read_text() +
                                          "// edited\n")
        code, out = run(runner, "--changed", base, cwd=repository,
                        env={"GTI_TEST_TIME_SCALE": scaled(0.5)})
        budget = block(out, "FAIL", "budget.gti")
        expect(code == 1 and "over budget:" in budget and
               "fix: make it cheaper, or move it to tests/slow/" in budget and
               "bless:" not in budget and "RESULT fail: 1 passed, 1 failed"
               in out, "a changed test over half its limit fails, without a "
               "bless hint", out)
        code, out = run(runner, cwd=repository,
                        env={"GTI_TEST_TIME_SCALE": scaled(0.5)},
                        *("--lsp", "/nonexistent/gti_lsp"))
        expect(code == 0 and "tests/lsp skipped" not in out and
               "RESULT ok: 3 passed" in out,
               "without arguments every default root runs; old tests keep "
               "their full limit", out)
        slow = repository / "tests/slow/x"
        slow.mkdir(parents=True)
        (slow / "unexplained.gti").write_text("int main() { return 0; }\n")
        code, out = run(runner, "--tidy", cwd=repository)
        expect(code == 1 and "tests/slow/x/unexplained.gti: the first line" in out,
               "tidy covers tests/slow", out)
        (slow / "unexplained.gti").unlink()
        (repository / "tests/lsp").mkdir()
        code, out = run(runner, "--lsp", "/nonexistent/gti_lsp", "--list",
                        cwd=repository)
        expect("tests/lsp skipped" in out,
               "tests/lsp is skipped cleanly without gti_lsp", out)

    code, out = run(runner, FIXTURES / "stray")
    expect(code == 0 and "RESULT ok: 1 passed" in out,
           "a stray test.transcript neither runs nor hides the tests below it",
           out)
    code, out = run(runner, "--tidy", "--root", FIXTURES / "stray")
    expect(code == 1 and "a test.transcript belongs in a directory under a "
           "`project` directory" in out, "tidy reports a stray transcript", out)


def kinds_self_test(runner):
    """Parse-only modes, analysis options and snapshot kinds."""
    for isolate in ((), ("--isolate",)):
        code, out = run(runner, FIXTURES / "kinds", "--jobs", "4", *isolate)
        expect(code == 0 and "RESULT ok: 29 passed, 0 failed" in out,
               f"the other test kinds pass {isolate}", out)
    code, out = run(runner, "--tidy", "--root", FIXTURES / "kinds")
    expect(code == 0, "tidy accepts the kind fixtures", out)

    features_self_test(runner)
    defaults_self_test(runner)

    code, out = run(runner, FIXTURES / "snapshot", "--jobs", "4")
    expect(code == 1 and "RESULT fail: 0 passed, 7 failed" in out,
           "drifted snapshots fail", out)
    expect("CHECK at line 3: `applied [exact-receiver-dispatch` not found" in
           block(out, "FAIL", "report_missing.gti"),
           "a missing optimization-report pattern fails", out)
    mir = block(out, "FAIL", "mir_drift.gti")
    expect("snapshot mir differs from mir_drift.mir (-expected +actual)" in mir
           and "-stale" in mir and "+body kind=3" in mir,
           "a MIR snapshot mismatch shows a diff", out)
    expect("no function 'nosuch' has a MIR body" in
           block(out, "FAIL", "mir_unknown_function.gti"),
           "an unknown mir-function fails", out)
    expect("+main.gti:4:10: error[GTI-S2001]: Undefined name 'missing'." in
           block(out, "FAIL", "diagnostics_drift.gti"),
           "a rendered-diagnostics mismatch shows a diff", out)
    expect("no format_new.formatted yet; bless" in
           block(out, "FAIL", "format_new.gti"),
           "a missing snapshot file asks for a bless", out)
    expect("CHECK at line 4: `@llvm.smul.with.overflow` not found" in
           block(out, "FAIL", "llvm_missing.gti"),
           "a missing CHECK pattern fails", out)
    expect(re.search(r"CHECK-NOT at line 4: `@llvm.sadd.with.overflow` matched "
                     r"output line \d+", block(out, "FAIL", "llvm_not.gti")),
           "a matching CHECK-NOT fails", out)

    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "snapshot"
        shutil.copytree(FIXTURES / "snapshot", work)
        code, out = run(runner, work, "--bless", "--jobs", "4")
        expect(code == 1 and out.count("BLESSED") == 3,
               "bless writes snapshot files but not CHECK patterns", out)
        expect((work / "drift/format_new.formatted").read_text() ==
               "// A format snapshot not blessed yet.\n//@ snapshot: format\n"
               "int main() {\n  return 0;\n}\n",
               "the format snapshot is the formatter's output",
               (work / "drift/format_new.formatted").read_text())
        code, out = run(runner, work, "--jobs", "4")
        expect("RESULT fail: 3 passed, 4 failed" in out,
               "blessed snapshots pass", out)

    # --bless seeds a fail-mode test that has no annotation yet.
    with tempfile.TemporaryDirectory() as directory:
        test = Path(directory) / "ui/x/seed.gti"
        test.parent.mkdir(parents=True)
        test.write_text("// A parse-fail test blessed from nothing.\n"
                        "//@ parse-fail\nint main() {\n  int a = 1\n"
                        "  return a;\n}\n")
        code, out = run(runner, test)
        expect(code == 1 and "has no `//~ ERROR` expectation" in out,
               "an unannotated parse-fail test is invalid", out)
        code, out = run(runner, test, "--bless")
        expect(code == 0 and "//~ ERROR GTI-P0001" in test.read_text(),
               "bless seeds the first annotation", out + test.read_text())
        code, out = run(runner, test)
        expect(code == 0, "the seeded test passes", out)


def features_self_test(runner):
    """Native sections, signals and binary output: the failure paths."""
    code, out = run(runner, FIXTURES / "features/fail", "--jobs", "3")
    expect(code == 1 and "RESULT fail: 0 passed, 3 failed, 0 ice" in out,
           "failing feature fixtures fail (not as internal errors)", out)
    expect("expected: terminated by SIGSEGV\n  actual:   terminated by SIGABRT"
           in block(out, "FAIL", "wrong_signal.gti"),
           "the wrong signal is reported", out)
    expect("-a\\x00c\n      +a\\x00b" in block(out, "FAIL", "binary_mismatch.gti"),
           "binary stdout differences are shown escaped", out)
    native = block(out, "FAIL", "native_error.gti")
    expect("a C/C++ section did not compile" in native and
           "broken.c:1:27: error:" in native and "/case/" not in native,
           "a C section that does not compile shows the C compiler output", out)
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "bless"
        shutil.copytree(FIXTURES / "features/bless", work)
        # Replacing the inline `//@ stdout:` line needs --bless-directives.
        code, out = run(runner, work, "--bless", "--bless-directives")
        test = work / "nul_stdout.gti"
        expect(code == 0 and "stdout:" not in test.read_text() and
               (work / "nul_stdout.stdout").read_bytes() == b"x\0y\n",
               "bless writes NUL output to a sibling .stdout, not inline",
               out + test.read_text())
        code, out = run(runner, work)
        expect(code == 0, "the blessed binary output passes", out)


def defaults_self_test(runner):
    """gti-test.defaults files and sibling-directory imports (examples/)."""
    ok = FIXTURES / "defaults/ok"
    code, out = run(runner, ok / "warned.gti", ok / "scoped.gti",
                    ok / "imports.gti")
    expect(code == 0 and "RESULT ok: 3 passed, 0 failed" in out,
           "defaults allow warnings, scope a profile, and imports are copied",
           out)
    code, out = run(runner, FIXTURES / "defaults/bad")
    bad = block(out, "FAIL", "case.gti")
    expect(code == 1 and "gti-test.defaults:2: a defaults file sets only "
           "analysis options and allow-warnings, not 'run-pass'" in bad and
           "gti-test.defaults:3: a defaults file holds" in bad,
           "an invalid defaults file fails the tests below it", out)


def project_self_test(runner):
    """Project transcripts: commands in a copy of the directory."""
    code, out = run(runner, FIXTURES / "project/ok")
    expect(code == 0 and "RESULT ok: 3 passed, 0 failed" in out,
           "project transcripts pass: env/unset lines, $HOME and $PATH, "
           "a pseudo-terminal", out)
    code, out = run(runner, FIXTURES / "project/fail", "--jobs", "3",
                    env={"GTI_TEST_TIME_SCALE": scaled(0.1)})
    expect(code == 1 and "0 passed, 4 failed, 0 ice, 1 timeout" in out,
           "failing transcripts fail", out)
    late = block(out, "FAIL", "environment/test.transcript")
    expect('stdout lacks "set early"' in late and "      unset" in late,
           "an env line reaches only later commands", out)
    terminal = block(out, "FAIL", "terminal/test.transcript")
    expect("line 2: $ tty: sh -c" in terminal and
           'stdout lacks "\\e[31mbold"' in terminal and
           "terminal (normalised):\n        \\e[1mbold\\e[0m" in terminal and
           "\x1b" not in terminal,
           "a terminal mismatch shows escapes as \\e", out)
    wrong = block(out, "FAIL", "wrong_exit/test.transcript")
    expect("line 2: $ gti main.gti --emit-mir -o out.mir" in wrong and
           "exit code 65, expected 2" in wrong and
           "$DIR/main.gti:1:21: error[GTI-S2001]" in wrong and
           "bless:" in wrong,
           "a wrong exit code shows normalised output and offers bless", out)
    output = block(out, "FAIL", "wrong_output/test.transcript")
    expect('stdout lacks "no such text"' in output and
           'stdout contains "Diagnostics"' in output,
           "missing and forbidden output fail", out)
    expect("over the CPU limit" in block(out, "TIMEOUT", "spin/test.transcript"),
           "a spinning command exceeds the CPU budget", out)
    # These Python children are not instrumented, so their half-second CPU
    # budget stays absolute under a sanitized runner, like the shell loop below.
    code, out = run(runner, FIXTURES / "project/budget", "--jobs", "1",
                    env={"GTI_TEST_TIME_SCALE": "0.025"})
    expect(code == 1 and "1 passed, 0 failed, 0 ice, 3 timeout" in out,
           "project budgets include final commands and completed descendants", out)
    for case in ("children", "commands"):
        expect("s of CPU > 0.500000 s for the transcript" in
               block(out, "TIMEOUT", case + "/test.transcript"),
               "aggregate CPU timeout reports the measured transcript total", out)
    wall = block(out, "TIMEOUT", "wall/test.transcript")
    expect("2.000000 s wall time" in wall and "killed" in wall and
           "over the CPU limit" not in wall,
           "a project wall backstop does not claim a CPU timeout", out)
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "project"
        shutil.copytree(FIXTURES / "project/budget/children", work)
        before = (work / "test.transcript").read_text()
        code, out = run(runner, work, "--bless",
                        env={"GTI_TEST_TIME_SCALE": "0.025"})
        expect(code == 1 and "TIMEOUT" in out and "BLESSED" not in out and
               (work / "test.transcript").read_text() == before,
               "an aggregate CPU timeout cannot bless a transcript", out)
    expect(not list((FIXTURES / "project").rglob("build")),
           "transcripts never write into the source tree")
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "project"
        shutil.copytree(FIXTURES / "project/bless", work)
        code, out = run(runner, work, "--bless")
        text = (work / "exit/test.transcript").read_text()
        expect(code == 0 and "BLESSED" in out and "\n? 65\n" in text and
               "stderr: $DIR/main.gti:1:21: error[GTI-S2001]" in text,
               "bless records exit codes and diagnostics", out + text)
        code, out = run(runner, work)
        expect(code == 0, "a blessed transcript passes", out)
    # The slow tier's limit: 2-3 s of CPU, over a transcript's 1 s here. The
    # shell loop is not instrumented, so this scale stays absolute.
    code, out = run(runner, FIXTURES / "slow", env={"GTI_TEST_TIME_SCALE":
                                                    "0.05"})
    expect(code == 0 and "RESULT ok: 1 passed" in out,
           "a `slow` transcript under slow/ has the slow limit", out)


def lsp_self_test(runner):
    """LSP marker tests and transcripts against a per-worker gti_lsp."""
    code, out = run(runner, FIXTURES / "lsp/ok", "--jobs", "2")
    expect(code == 0 and "RESULT ok: 15 passed, 0 failed" in out,
           "LSP fixtures pass: edit steps, server options, code actions, "
           "several files, a project, cursor markers, prepare-rename, "
           "format options, INFO annotations, $contains/$match", out)
    # One worker keeps a server per option list: the same call is checked
    # under the concurrent and the default profile in turn.
    code, out = run(runner, FIXTURES / "lsp/ok/server_concurrent.gti",
                    FIXTURES / "lsp/ok/server_single_threaded.gti",
                    FIXTURES / "lsp/ok/server_concurrent.gti", "--jobs", "1")
    expect(code == 0 and "RESULT ok: 2 passed" in out,
           "tests with different server options share a worker", out)
    code, out = run(runner, FIXTURES / "lsp/fail", "--jobs", "3")
    expect(code == 1 and "RESULT fail: 0 passed, 13 failed" in out,
           "failing LSP fixtures fail without timing out", out)
    renamed = block(out, "FAIL", "wrong_rename_format.gti")
    for problem in ("line 2 (prepare-rename): expected a rename at @other; "
                    "got @start",
                    "line 3 (prepare-rename): expected no rename here",
                    'line 4 (prepare-rename): expected placeholder "wrong"; '
                    'got "total"',
                    'line 6 (formatting): formatted text does not contain "{',
                    "line 7 (formatting): an unterminated or malformed"):
        expect(problem in renamed, f"prepare-rename/formatting failure "
               f"reported: {problem}", out)
    expect("actual:   INFO GTI-S2003 at line 5" in
           block(out, "FAIL", "wrong_info.gti"),
           "a test annotating INFO must annotate every information "
           "diagnostic", out)
    expect("line 3: expected a message matching" in
           block(out, "FAIL", "wrong_matchers.jsonl"),
           "an unmatched $contains fails", out)
    expect("invalid test: line 3: `$match` (" in
           block(out, "FAIL", "bad_matcher.jsonl"),
           "a malformed $match is an invalid test", out)
    actions = block(out, "FAIL", "wrong_code_actions.gti")
    for problem in ('line 2 (code-action): no code action titled "no such fix"; '
                    "offered: ",
                    "line 3 (code-action): the edited document differs from "
                    "step 2",
                    "-T identity<T>(T value) { int unused = 2; return value; }",
                    "line 4 (no-code-action): expected no code action",
                    "line 5 (code-action): no published diagnostic covers "
                    "@clean"):
        expect(problem in actions, f"code action failure reported: {problem}",
               out)
    navigation = block(out, "FAIL", "wrong_navigation.gti")
    for problem in ("line 2 (definition): expected @twin; got @lib.gti:twin",
                    "line 3 (definition): expected @std:std/thread.gti; got "
                    "@std:std/cthread.gti:",
                    "line 4 (definition): expected "
                    "@std:std/cthread.gti#no_such_symbol; got",
                    'line 5 (hover): hover contains "answer"',
                    'line 6 (signature): signature help does not contain '
                    '"double scale"',
                    "line 7 (completion-detail): detail of 'level' does not "
                    'contain "bool"',
                    "line 8 (hover): no marker @lib.gti:nosuch"):
        expect(problem in navigation, f"navigation failure reported: {problem}",
               out)
    expect("actual:   ERROR GTI-S2001 at step 2:2" in
           block(out, "FAIL", "wrong_step.gti"),
           "a step's diagnostic is located in that step", out)
    never = block(out, "FAIL", "never_arrives.jsonl")
    expect("line 8: gti_lsp fell idle" in never and "window/showMessage" in never
           and float(never.split("] ")[1].split("s")[0]) < 5,
           "an awaited message that never comes fails fast, naming it", out)
    never = block(out, "FAIL", "never_published.jsonl")
    expect("line 5: gti_lsp fell idle" in never and "window/logMessage" in never
           and float(never.split("] ")[1].split("s")[0]) < 5,
           "before any publication an idle server fails the wait fast", out)
    wrong = block(out, "FAIL", "wrong_answers.gti")
    for problem in ('line 2 (hover): hover does not contain "no such text"',
                    "line 3 (definition): expected @local; got @twice",
                    "line 4 (references): expected @twice; got @twice @call",
                    "line 5 (token): expected token variable, got function",
                    "line 6 (rename): expected edits at @local; got @local "
                    "@local_use",
                    "line 7 (completion): completion lacks 'absent'",
                    "line 7 (completion): completion offers 'level'",
                    "line 8 (symbols): document symbols lack 'missing_symbol'",
                    "line 9 (formatting): formatting changes the file"):
        expect(problem in wrong, f"LSP failure reported: {problem}", out)
    expect("actual:   ERROR GTI-S2001 at line 4" in
           block(out, "FAIL", "unannotated.gti"),
           "an unannotated published diagnostic fails", out)
    expect("no marker /*@nowhere*/" in block(out, "FAIL", "bad_marker.gti"),
           "an unknown marker is an invalid test", out)
    expect("line 3: expected a message matching" in
           block(out, "FAIL", "wrong_transcript.jsonl") and "seen: " in out,
           "a transcript mismatch shows what was seen", out)
    # The budget is the server's CPU: replies that are slow in wall time
    # pass, a server burning CPU fails, a server that never publishes hits
    # the hang guard. The shim stands in for gti_lsp (the first test of a
    # server is cold, so the second is the one judged).
    shim = ROOT / "tests/runner/lsp_shim.py"
    pair = (FIXTURES / "lsp/ok/requests.gti", FIXTURES / "lsp/ok/diagnostics.gti")
    shimmed = {"GTI_TEST_SHIM_SERVER": str(runner.parent / "gti_lsp"),
               "GTI_TEST_TIME_SCALE": "0.5"}
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "junit.xml"
        code, out = run(runner, *pair, "--lsp", shim, "--jobs", "1",
                        "--junit", report,
                        env=shimmed | {"GTI_TEST_SHIM_MODE": "slow",
                                       "GTI_TEST_SHIM_SECONDS": "0.4"})
        walls = [float(case.get("time")) for case in
                 ElementTree.parse(report).getroot().iter("testcase")]
        cpus = [float(prop.get("value")) for prop in
                ElementTree.parse(report).getroot().iter("property")]
        expect(code == 0 and "RESULT ok: 2 passed" in out and
               max(walls) > 1.5 and len(cpus) == 2 and max(cpus) < 1.5,
               "replies slow in wall time pass the CPU budget, and JUnit "
               "reports both times", out + report.read_text())
    code, out = run(runner, *pair, "--lsp", shim, "--jobs", "1",
                    env=shimmed | {"GTI_TEST_SHIM_MODE": "spin",
                                   "GTI_TEST_SHIM_SECONDS": "2"})
    expect(code == 1 and "over the CPU budget: gti_lsp used" in out and
           "RESULT fail: 1 passed, 0 failed, 0 ice, 1 timeout" in out,
           "a server burning CPU exceeds the budget", out)
    code, out = run(runner, FIXTURES / "lsp/ok/requests.gti", "--lsp", shim,
                    env=shimmed | {"GTI_TEST_SHIM_MODE": "hang",
                                   "GTI_TEST_TIME_SCALE": "0.05"})
    expect(code == 1 and "within the hang guard" in out and
           "over the CPU budget" not in out,
           "a server that never publishes hits the hang guard", out)
    code, out = run(runner, FIXTURES / "lsp/ok/requests.gti", "--lsp",
                    "/usr/bin/true")
    expect(code == 1 and "could not start /usr/bin/true" in out,
           "a server that does not initialize fails the test", out)
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory) / "lsp"
        shutil.copytree(FIXTURES / "lsp/fail", work)
        code, out = run(runner, work / "unannotated.gti", "--bless")
        expect(code == 0 and "BLESSED" in out and "//~ ERROR GTI-S2001" in
               (work / "unannotated.gti").read_text(),
               "bless annotates published diagnostics", out)


def run_cases(runner, cases, options, report, progress_seconds):
    """Run the cases, streaming the runner's output as it reports.

    A long run (an instrumented shard takes most of an hour) must say where
    it is: failures print as they happen, and every `progress_seconds` a
    PROGRESS line counts the rows the runner has written to its JSON report.
    The runner buffers that file, so the count trails by up to a buffer's
    worth of rows; the final RESULT line is exact.
    """
    environment = dict(os.environ)
    environment.pop("CI", None)
    environment.pop("GTI_TEST_SELF_TEST", None)
    code, listing = run(runner, *cases, "--list", fixtures=False)
    if code != 0:
        sys.stdout.write(listing)
        return code
    total = len(listing.splitlines())
    with tempfile.TemporaryDirectory(prefix="gti-test-progress-") as scratch:
        rows = Path(report) if report else Path(scratch) / "report.jsonl"
        print(f"gti-test: {total} cases", flush=True)
        process = subprocess.Popen([str(runner), *map(str, cases),
                                    *map(str, options), "--json", str(rows)],
                                   cwd=ROOT, env=environment)
        start = time.monotonic()
        while True:
            try:
                return process.wait(timeout=progress_seconds)
            except subprocess.TimeoutExpired:
                try:
                    done = rows.read_bytes().count(b"\n")
                except OSError:
                    done = 0
                minutes = (time.monotonic() - start) / 60
                print(f"PROGRESS at least {done} of {total} cases after "
                      f"{minutes:.1f} min", flush=True)


def option(name):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else None


def main():
    runner = Path(sys.argv[1]).resolve()
    jobs = option("--jobs") or "4"
    shard = option("--shard")
    if shard is not None and not re.fullmatch(r"[1-9]\d*/[1-9]\d*", shard):
        sys.exit("check.py: --shard takes I/N")
    # Trees built without the language server (GTI_BUILD_LSP=OFF) skip it.
    roots = ["tests/ui", "tests/project"]
    if (runner.parent / "gti_lsp").exists():
        roots.append("tests/lsp")
    else:
        print("gti-test: no gti_lsp beside the runner; tests/lsp skipped",
              flush=True)
    # A shard runs cases only: the self-test and tidy check the runner and
    # the tree once, in the unsharded run beside the shards.
    if shard is None:
        self_test(runner)
        retained_assertion_test(runner)
        package_self_test(runner)
        print("gti-test self-test: ok", flush=True)
        for root in roots:
            code, out = run(runner, "--tidy", "--root", ROOT / root,
                            fixtures=False)
            sys.stdout.write(out)
            if code != 0:
                return code
        if "--without-cases" in sys.argv:
            return 0
    cases = [ROOT / root for root in roots
             if not (root == "tests/ui" and "--without-ui" in sys.argv)]
    if shard is not None:
        cases += ["--shard", shard]
    # --junit FILE goes to the run of the tests: CI's per-case report.
    options = ["--jobs", jobs]
    if option("--junit") is not None:
        options += ["--junit", option("--junit")]
    return run_cases(runner, cases, options, option("--json"),
                     float(os.environ.get("GTI_TEST_PROGRESS_SECONDS") or 300))


if __name__ == "__main__":
    sys.exit(main())
