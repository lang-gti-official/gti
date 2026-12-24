#!/usr/bin/env python3
"""The Phase 5 exit tests, by exact name, on one product (RFC 0020 Phase 5).

    phase5_tests.py PREFIX TREE UNITS OUT --commit SHA [--jobs J] [--sample]

PREFIX is the installed product (bin/gti, bin/gti-test, bin/gti_lsp). TREE is
the source tree it was built from, which must be clean and at --commit, so
the tests are the committed ones. UNITS is that build's gti_unit_tests.

1. The unit cases in UNITS, each by its exact name, once in a child process
   each (the default) and once with --no-fork. Every one must print PASS:
   a skip is a failure. procedural_resident is the verifier's D-1.
   Then CTEST, the build's `procedural|macro` ctest set, each by its exact
   name, in UNITS' build directory (P6's from-empty build has the targets
   they run).
2. The project tests in PROJECT, by exact path, with gti-test at J jobs. A
   PROJECT test that main moved to the slow tier is not run here: step 5
   runs it, as it runs every slow macro test (printed: MOVED).
3. MAIN_MACRO_TESTS, main's 14 new *_macro.gti tests for the six interpreter
   rules that changed between 56434be66 and 7b4e597f1 (the verifier's v85
   list; G-1 and G-2 among them), each by its path, with
   GTI_MACRO_ENGINE=interpreter and again with aot: 28 runs.
4. The whole `gti-test procedural macro` corpus in the default mode, with
   GTI_COMPILER_VALIDATION=1 and again without it (M-1: nothing recorded on
   56434be66 carries over). It must be the CORPUS tests that --list names.
5. Then ALONE, derived from the tree (coordinator, PR 1078 at b0380b459): every
   test `gti-test --root tests/slow procedural macro --list` names except the
   parity parts (`... procedural_ordinary_parity`, which phase7/parity.py
   runs), each by itself at one job with GTI_TEST_TIME_SCALE at twice the
   run's (2 here, 6 hosted), after the parallel parts (the coordinator's rule
   for tests that are slow under load). A failure there counts. No test is
   named here; ci/cases_cover.py proves that every fast or slow macro test
   of the tree runs in exactly one part.

--replace-saved-check PATCHED TIED_SHA256 PATCHED_SHA256 (the final run,
verifier RULING P7-FLAKE C-F4): every test whose check.py is the tree's
SAVED_CHECK, by itself or by a link, runs from a copy under OUT in which
PATCHED is its check.py; every other test runs from the tree, which is never
written. Nothing runs unless SAVED_CHECK is TIED_SHA256 and PATCHED is
PATCHED_SHA256. Each copied test is printed (REPLACED). The patched check.py
appends to the file $MACRO_SAVED_REPEATS one line `case NAME repeats N` for
each case that passed, and one line `repeat NAME ...` for each repeat; a
replaced test that passed without a `case` line for each of its cases fails.
Every repeat is printed (REPEAT), and so is the total (REPEATS TOTAL N), so
that a pass with repeats is never shown as a plain pass (C-F2).

Each step must report exactly the tests it was given, every one PASS: a
skip is a failure. The step pins these tests hold (NOTE P5-MAIN-PINS among them)
are read from the tree as committed: nothing here writes or blesses one.
GTI_COMPILER_VALIDATION is taken from the environment (final.py sets 1).
Exit 1 on any failure."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

UNIT_CASES = ("procedural_resident", "procedural_resident_in_flight", "procedural_resident_holders",
              "procedural_resident_lifetime", "procedural_scratch", "procedural_host", "procedural_worker")
# Phase 5's own project tests, and the tests whose pins moved with main (NOTE P5-MAIN-PINS).
PROJECT = ("macro_library_cache", "macro_library_cache_off", "macro_library_identity", "macro_library_identity_resident",
           "macro_resident_files", "macro_reuse_matrix", "macro_reuse_matrix_resident", "macro_saved_outputs",
           "macro_saved_outputs_clean", "macro_saved_outputs_stores", "native_macros", "procedural_refusal_reported",
           "verified_macro_unit", "verified_macro_unit_resident", "verified_macro_unit_worker",
           "procedural_constant_addresses", "procedural_indexed_lifetime", "procedural_raw_values", "procedural_inputs",
           "procedural_pointer_payloads", "procedural_reference", "procedural_text", "macro_native_replay")
CTEST = ("macro_expansion_queries", "macro_result_failures", "macro_result_parser", "procedural_declaration_example",
         "procedural_execution_example", "procedural_html_semantics", "procedural_html_example", "procedural_html_workflow",
         "procedural_html_installed", "procedural_html_cost", "procedural_html_lsp", "macro_neovim_syntax")
# Step 5's tests come from the tree (alone_tests): the slow tier's macro tests
# but the parity parts. Until 0957af80f they were named here.
SLOW = ("--root", "tests/slow")
SLOW_MACROS = (*SLOW, "procedural", "macro")
PARITY = (*SLOW, "procedural_ordinary_parity")
MAIN_MACRO_TESTS = tuple(f"tests/ui/constexpr/{t}.gti" for t in """conditional_temporaries/reference_operand_macro
destruction_step_limit/element_macro destruction_step_limit/field_macro destruction_step_limit/payload_macro
moved_from/consumed_then_assigned_macro moved_from/destructor_reassigned_macro moved_from/field_moved_macro
moved_from/reassigned_macro moved_parts/index_macro provenance_after_move/moved_carrier_macro retained_receiver/consume_macro
retained_receiver/optional_field_macro retained_receiver/optional_value_macro retained_receiver/record_field_macro""".split())
# gti-test --list on the tied tree 8454f0e81: the 383 of f9140eb53 and the 8 project tests Phase 5 added.
# On the Phase 7 tied tree d25bf8862 it lists 404 (phase7/b/final-tools/corpus-d25bf8862.txt):
# the tests Phase 7 added (engine switch, native limits, ...). Step 4's "default mode" is native there.
# In PR 1078 (0957af80f) it lists 408: five moved to the slow tier, nine added
# (gti-test --list of d25bf8862's gti-test on that tree).
CORPUS, CORPUS_COUNT = ("procedural", "macro"), 382  # ci/pins.json
SAMPLE = (("procedural_resident",), ("macro_library_cache",), None)
STEPS = ("units", "ctest", "project", "main", "corpus", "alone")
# PD_TIMEOUT_SCALE (hosted runners: 2) multiplies this script's own whole-step
# timeouts; gti-test's per-test limits are GTI_TEST_TIME_SCALE's.
TIMEOUT_SCALE = float(os.environ.get("PD_TIMEOUT_SCALE") or 1)
# ALONE's tests run at twice the scale the run has (2 on our machines; twice
# GTI_TEST_TIME_SCALE where the run sets one, as hosted runners do).
ALONE_SCALE = f"{2 * float(os.environ.get('GTI_TEST_TIME_SCALE') or 1):g}"
# C-F4: the check.py of macro_saved_outputs; the other tests of its family link to it.
SAVED_CHECK = "tests/project/macro_saved_outputs/check.py"
REPEATS_ENV = "MACRO_SAVED_REPEATS"
REPEATED: list[str] = []  # every REPEATS line printed, for the summary


class InTree:
    """--saved-repeats (PR 1078: the repeats are in the tree's own check.py):
    the tests whose check.py is the tree's SAVED_CHECK, by itself or by a
    link, run from the tree like every other test; only the report file is
    added."""

    def __init__(self, tree: Path, tree_sha: str):
        saved = tree / SAVED_CHECK
        if not saved.is_file() or digest(saved) != tree_sha:
            raise SystemExit(f"FAIL: {saved} is not the pinned check.py {tree_sha}")
        self.root = tree
        target = saved.resolve()
        self.tests = sorted(str(c.parent.relative_to(tree)) for c in (tree / "tests").rglob("check.py")
                            if c.resolve() == target)
        assert SAVED_CHECK.rsplit("/", 1)[0] in self.tests, self.tests
        print(f"SAVED IN TREE {SAVED_CHECK} {tree_sha}: {len(self.tests)} tests report their repeats: {self.tests}")

    def cases(self, transcript: str) -> list[str]:
        text = (self.root / transcript).read_text()
        return [c for m in re.finditer(r'(?m)^\$ python3 check\.py "\$GTI" (.+)$', text) for c in m[1].split()]


def listed(prefix: Path, tree: Path, selectors) -> list[str]:
    """The tests gti-test --list names for SELECTORS, from TREE."""
    p = subprocess.run([str(prefix / "bin/gti-test"), *selectors, "--gti", str(prefix / "bin/gti"),
                        "--lsp", str(prefix / "bin/gti_lsp"), "--list"], cwd=tree, capture_output=True, text=True, timeout=300)
    got = sorted(l.split()[0] for l in p.stdout.splitlines() if l.startswith("tests/"))
    if p.returncode or not got:
        raise SystemExit(f"FAIL: gti-test {' '.join(selectors)} --list gave nothing (exit {p.returncode}): {p.stderr[-300:]}")
    return got


def alone_tests(prefix: Path, tree: Path) -> dict[str, list[str]]:
    """Step 5: every slow macro test but the parity parts, each with the
    selectors of its own gti-test run, keyed by a label made of its path."""
    parity = set(listed(prefix, tree, PARITY))
    slow = listed(prefix, tree, SLOW_MACROS)
    if not parity <= set(slow):
        raise SystemExit(f"FAIL: parity parts outside the slow macro tests: {sorted(parity - set(slow))[:5]}")
    return {re.sub(r"[^A-Za-z0-9_]+", "_", t.removeprefix("tests/slow/").removesuffix("/test.transcript")):
            [*SLOW, t.removeprefix("tests/slow/")] for t in slow if t not in parity}


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Replacement:
    """The tests whose check.py is the tree's SAVED_CHECK, copied under ROOT
    with the patched file as their check.py (links followed: the copy is
    whole). The tree is only read."""

    def __init__(self, tree: Path, patched: Path, tied_sha: str, patched_sha: str, root: Path):
        tied = tree / SAVED_CHECK
        if not tied.is_file() or digest(tied) != tied_sha:
            raise SystemExit(f"FAIL: {tied} is not the pinned tied check.py {tied_sha}")
        if not patched.is_file() or digest(patched) != patched_sha:
            raise SystemExit(f"FAIL: {patched} is not the pinned patched check.py {patched_sha}")
        self.root, self.tied_sha, self.patched_sha = root, tied_sha, patched_sha
        target = tied.resolve()
        self.tests = sorted(str(c.parent.relative_to(tree)) for c in (tree / "tests").rglob("check.py")
                            if c.resolve() == target)
        assert SAVED_CHECK.rsplit("/", 1)[0] in self.tests, self.tests
        for t in self.tests:
            shutil.copytree(tree / t, root / t, symlinks=False)
            (root / t / "check.py").unlink()
            shutil.copyfile(patched, root / t / "check.py")
            assert digest(root / t / "check.py") == patched_sha, t
            print(f"REPLACED {t}/check.py: tied {tied_sha} -> patched {patched_sha}, the test runs from {root / t}")

    def cases(self, transcript: str) -> list[str]:
        """The cases a copied transcript gives check.py."""
        text = (self.root / transcript).read_text()
        return [c for m in re.finditer(r'(?m)^\$ python3 check\.py "\$GTI" (.+)$', text) for c in m[1].split()]


def clean(tree: Path, commit: str) -> str | None:
    head = subprocess.run(["git", "-C", str(tree), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", str(tree), "status", "--porcelain", "--untracked-files=no"],
                           capture_output=True, text=True).stdout
    if not head.startswith(commit) or len(commit) < 9:
        return f"the tree is at {head}, not {commit}"
    if dirty:
        return f"the tree is not clean: {dirty.splitlines()[:3]}"
    return None


def units(binary: Path, cases: tuple[str, ...], out: Path, fork: bool) -> list[str]:
    cmd = [str(binary), *[x for c in cases for x in ("--test", c)], *([] if fork else ["--no-fork"])]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=1800 * TIMEOUT_SCALE)
    (out / f"units-{'fork' if fork else 'no-fork'}.log").write_text(f"$ {' '.join(cmd)}\n{p.stdout}{p.stderr}")
    passed = re.findall(r"(?m)^PASS (\S+)", p.stdout + p.stderr)
    why = [] if p.returncode == 0 else [f"exit code {p.returncode}"]
    if sorted(passed) != sorted(cases):
        why.append(f"passed {sorted(passed)}, not {sorted(cases)}")
    return [f"units ({'forked' if fork else '--no-fork'}): {w}" for w in why]


def ctest(build: Path, names: tuple[str, ...], out: Path, jobs: int) -> list[str]:
    pattern = "^(" + "|".join(names) + ")$"
    listed = subprocess.run(["ctest", "--test-dir", str(build), "-N", "-R", pattern], capture_output=True, text=True)
    found = sorted(re.findall(r"(?m)^\s+Test\s+#\d+: (\S+)", listed.stdout))
    if found != sorted(names):
        return [f"ctest: the build lists {found}, not {sorted(names)}"]
    cmd = ["ctest", "--test-dir", str(build), "-R", pattern, "-j", str(jobs), "--output-on-failure", "--no-tests=error"]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=2700 * TIMEOUT_SCALE)
    (out / "ctest.log").write_text(f"$ {' '.join(cmd)}\n{p.stdout}{p.stderr}")
    passed = sorted(re.findall(r"(?m)Test\s+#\d+: (\S+) \.+\s+Passed", p.stdout))
    print(f"ctest: {len(passed)} of {len(names)} passed")
    why = [] if p.returncode == 0 else [f"exit code {p.returncode}"]
    if passed != sorted(names):
        why.append(f"passed {passed}")
    return [f"ctest: {w}" for w in why]


def repeats_of(replaced: "Replacement | InTree", label: str, passed: list[str], repeats: Path) -> list[str]:
    """Print every repeat the patched check.py reported; fail a passed test
    whose cases it did not all report."""
    lines = repeats.read_text().splitlines() if repeats.exists() else []
    reported: dict[str, list[int]] = {}
    why = []
    for l in lines:
        if (m := re.fullmatch(r"case (\S+) repeats (\d+)", l)):
            reported.setdefault(m[1], []).append(int(m[2]))
        elif l.startswith("repeat "):
            print(f"REPEAT {label}: {l[7:]}"[:900])
        else:
            why.append(f"{label}: a line of {repeats.name} is neither case nor repeat: {l[:200]}")
    want: dict[str, int] = {}
    for t in passed:
        for c in replaced.cases(t):
            want[c] = want.get(c, 0) + 1
    for c, n in sorted(want.items()):
        got = reported.get(c, [])
        if len(got) < n:
            why.append(f"{label}: the patched check.py reported case {c} {len(got)} times, not {n}: "
                       f"a pass without its report does not count")
        elif sum(got):
            REPEATED.append(f"{label} {c} {sum(got)}")
            print(f"REPEATS {label}: case {c} passed after {sum(got)} repeats ({len(got)} runs)")
    return why


def gti_test(prefix: Path, tree: Path, selectors: list[str], out: Path, jobs: int, label: str,
             env: dict[str, str | None] | None = None, count: int | None = None,
             replaced: "Replacement | InTree | None" = None) -> list[str]:
    """Run the tests the selectors name; every one listed must PASS."""
    base = [str(prefix / "bin/gti-test"), *selectors, "--gti", str(prefix / "bin/gti"), "--lsp", str(prefix / "bin/gti_lsp")]
    environ = {k: v for k, v in {**os.environ, **(env or {})}.items() if v is not None}
    listed = subprocess.run(base + ["--list"], cwd=tree, env=environ, capture_output=True, text=True, timeout=300)
    want = sorted(l.split()[0] for l in listed.stdout.splitlines() if l.startswith("tests/"))
    if listed.returncode or not want:
        return [f"{label}: --list gave nothing (exit {listed.returncode}): {listed.stderr[-300:]}"]
    why = [] if count is None or len(want) == count else [f"{len(want)} tests listed, not {count}"]
    family = [w for w in want if replaced and str(Path(w).parent) in replaced.tests]  # --list paths are TREE's
    moved = family  # run apart: from the copy (C-F4) or from the tree (PR 1078), with the report file
    shown = {k: v for k, v in (env or {}).items()}
    repeats = out / f"{label}.repeats"
    runs = [(tree, base, f"{label}", environ)]
    if moved and set(moved) == set(want) and replaced.root == tree:
        # PR 1078 in-tree repeats, a run of family tests only (a slow one alone,
        # --root tests/slow): the same run, with the report file.
        runs = [(tree, base, f"{label}-replaced", {**environ, REPEATS_ENV: str(repeats)})]
        print(f"{label}: {len(moved)} of {len(want)} report their repeats, from {replaced.root}: {moved}")
    elif moved:  # C-F4: the rest from the tree by exact path, the replaced tests from the copy
        assert "--root" not in selectors, selectors
        tools = base[1 + len(selectors):]
        rest = [w for w in want if w not in moved]
        runs = ([(tree, [base[0], *rest, *tools], label, environ)] if rest else []) + [
            (replaced.root, [base[0], *moved, *tools], f"{label}-replaced", {**environ, REPEATS_ENV: str(repeats)})]
        print(f"{label}: {len(moved)} of {len(want)} report their repeats, from {replaced.root}: {moved}")
    status = {}
    for cwd, run_base, name, run_env in runs:
        report = out / f"{name}.jsonl"
        cmd = run_base + ["--jobs", str(jobs), "--json", str(report)]
        p = subprocess.run(cmd, cwd=cwd, env=run_env, capture_output=True, text=True, timeout=2700 * TIMEOUT_SCALE)
        (out / f"{name}.log").write_text(f"$ cd {cwd}; {shown} {' '.join(cmd)}\n{p.stdout}{p.stderr}")
        why += [] if p.returncode == 0 else [f"{name}: exit code {p.returncode}"]
        try:
            rows = [json.loads(l) for l in report.read_text().splitlines() if l.strip()]
        except (OSError, ValueError) as e:
            return [f"{label}: no report from {name}: {e}"]
        status.update({r["path"]: r["status"] for r in rows})
    if family:
        why += repeats_of(replaced, label, [m for m in family if status.get(m) == "PASS"], repeats)
    if sorted(status) != want:
        why.append(f"ran {len(status)}, listed {len(want)}: {sorted(set(status) ^ set(want))[:8]}")
    bad = {k: v for k, v in status.items() if v != "PASS"}
    if bad:
        why.append(f"not PASS: {dict(list(bad.items())[:12])}")
    print(f"{label}: {sum(v == 'PASS' for v in status.values())} of {len(want)} PASS")
    return [f"{label}: {w}" for w in why]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("prefix", type=Path)
    ap.add_argument("tree", type=Path)
    ap.add_argument("units", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--commit", required=True)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--sample", action="store_true", help="one test of each step: a rehearsal")
    ap.add_argument("--replace-saved-check", nargs=3, metavar=("PATCHED", "TIED_SHA256", "PATCHED_SHA256"))
    ap.add_argument("--saved-repeats", metavar="TREE_SHA256",
                    help="PR 1078: the tree's own check.py (pinned) reports the repeats; nothing is replaced")
    ap.add_argument("--steps", default=",".join(STEPS),
                    help="the steps to run (hosted runners: units,ctest in the build job, the rest in a shard)")
    a = ap.parse_args()
    steps = a.steps.split(",")
    assert steps and set(steps) <= set(STEPS), f"--steps from {STEPS}"
    start = time.monotonic()
    cases, names, alone = SAMPLE if a.sample else (UNIT_CASES, PROJECT, None)
    assert not (a.replace_saved_check and a.saved_repeats), "one of --replace-saved-check, --saved-repeats"
    if a.sample and (a.replace_saved_check or a.saved_repeats):  # the rehearsal runs the family too
        names = (*names, "macro_saved_outputs")
    print(f"GTI_COMPILER_VALIDATION={os.environ.get('GTI_COMPILER_VALIDATION', '')}")
    if (why := clean(a.tree, a.commit)):
        print(f"FAIL: {why}")
        return 1
    a.out.mkdir(parents=True)
    replaced = None
    if a.replace_saved_check:
        patched, tied_sha, patched_sha = a.replace_saved_check
        replaced = Replacement(a.tree, Path(patched), tied_sha, patched_sha, a.out / "replaced-tests")
    elif a.saved_repeats:
        replaced = InTree(a.tree, a.saved_repeats)
    why = []
    if "units" in steps:
        why += units(a.units, cases, a.out, True) + units(a.units, cases, a.out, False)
    if "ctest" in steps:
        why += ctest(a.units.parent, CTEST[:1] if a.sample else CTEST, a.out, a.jobs)
    if "alone" in steps:
        alone = alone_tests(a.prefix, a.tree)
        if a.sample:  # a rehearsal: the first slow test only
            alone = dict(list(alone.items())[:1])
        print(f"ALONE from the tree: {len(alone)} slow macro tests (parity parts apart): {sorted(alone)}")
    alone = alone or {}
    if "project" in steps:
        moved = [n for n in names if not (a.tree / f"tests/project/{n}/test.transcript").is_file()
                 and (a.tree / f"tests/slow/project/{n}/test.transcript").is_file()]
        for n in moved:
            print(f"MOVED: PROJECT {n} is in the slow tier; step 5 runs it")
        names = tuple(n for n in names if n not in moved)
        why += gti_test(a.prefix, a.tree, [f"tests/project/{n}/test.transcript" for n in names], a.out, a.jobs, "project",
                        replaced=replaced)
    main_files = list(MAIN_MACRO_TESTS[:1] if a.sample else MAIN_MACRO_TESTS)
    for engine in ("interpreter", "aot") if "main" in steps else ():
        why += gti_test(a.prefix, a.tree, main_files, a.out, a.jobs, f"main-{engine}", {"GTI_MACRO_ENGINE": engine},
                        None if a.sample else len(main_files), replaced)
    if not a.sample and "corpus" in steps:
        for validation in ("1", None):
            why += gti_test(a.prefix, a.tree, list(CORPUS), a.out, a.jobs, f"corpus-validation-{validation or 'off'}",
                            {"GTI_COMPILER_VALIDATION": validation}, CORPUS_COUNT, replaced)
    for n, sel in alone.items() if "alone" in steps else ():  # after the parallel parts, each by itself
        why += gti_test(a.prefix, a.tree, sel, a.out, 1, f"alone-{n}",
                        {"GTI_TEST_TIME_SCALE": ALONE_SCALE}, 1, replaced)
    for w in why:
        print(f"FAIL: {w}"[:900])
    if replaced:
        print(f"REPEATS TOTAL {sum(int(r.split()[-1]) for r in REPEATED)}: {REPEATED}")
    ran = {"units": f"{len(cases)} unit cases twice", "ctest": f"{len(CTEST[:1] if a.sample else CTEST)} ctest",
           "project": f"{len(names)} project tests", "main": f"{len(main_files)} of main's twice",
           "corpus": "no corpus" if a.sample else "the corpus twice", "alone": f"{len(alone)} alone"}
    print(f"phase 5 tests (steps {','.join(steps)}): {', '.join(ran[s] for s in STEPS if s in steps)}, {time.monotonic() - start:.0f}s: "
          f"{'FAILS' if why else 'pass'}{f' after {total} repeats' if (total := sum(int(r.split()[-1]) for r in REPEATED)) else ''}")
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main())
