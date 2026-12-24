#!/usr/bin/env python3
"""RFC 0020 final validation on GitHub's hosted runners: final.py's plan for
both machines, split into shards, and the proof that the shards together are
the plan once, on one commit, with one compiler per platform.

    final_ci.py matrix                       the workflow's shard matrix (JSON)
    final_ci.py table                        every part: platform, shard, estimate
    final_ci.py run SHARD --report FILE      one shard's parts; FILE says what it covered
    final_ci.py cover REPORT...              every part of the plan exactly once,
                                             passed, one commit, one compiler a platform

The plan is final.py's (rfc-0020/phase7/b/final-tools/final.py, approved
with tools e4b6b5682, C-F4 added) for the two machines: the parts common to
both run on each platform; the Mac mini's own parts (its gate parts,
off-refusals-sweep, depthfull) on macos-26; the VM's own (off-sweep) on
ubuntu-24.04. LEFT_OUT names every final.py part this run does not have, with
the reason; `table` prints it.

`run` needs, from the workflow (never defaults):
  CI_PLATFORM      linux | macos
  CI_COMMIT        the product commit (full SHA): the source the compiler was built from
  CI_TREE          a clean checkout of CI_COMMIT
  CI_PREFIX        the product's installed prefix (bin/gti, bin/gti-test, bin/gti_lsp), read-only
  CI_GTI_SHA256    bin/gti's SHA-256 from the build job; checked before and after every part
  CI_BASE_PREFIX   macos: main's build at CI_BASE_COMMIT (ibasefull, depthfull)
  CI_BASE_COMMIT   macos: that commit
  CI_BASE_SHA256   macos: its bin/gti's SHA-256
  CI_OUT           where the parts write
  CI_JOBS          the runner's job count (3 macos, 4 linux)
  CI_UNITS         build job only: the build's gti_unit_tests

Each part's commands run under capped.py with CAP_MINUTES (final.py's tools
use 45 on the mini; hosted runners need up to 3.6 times its CPU time, so 165
here). The cap only stops a hung command and judges nothing: a command it
stops exits 124 with a CAPPED line, and its part is a REPORTED FAILURE that
goes to the verifier (verifier 2026-12-24), never "never reported", and no
re-run heals it. A transcript's own gti-test timeout is a failure too. A
shard that is lost (its job's 340 minutes) leaves its parts missing in
`cover`: never a pass. No part is retried.

Re-runs (verifier RULING, C-H1): every report records the run id and the
attempt (GITHUB_RUN_ID, GITHUB_RUN_ATTEMPT), and every attempt's evidence is
kept. `cover` lists every attempt of every shard; a part that reported a
failure in ANY attempt makes the run NOT A PASS unless ci/ruled-failures.json
names that failure (run, attempt, part: the verifier's ruling); it starts
empty. A later attempt counts by itself only for a part that never reported
(a lost runner or a timeout).
"""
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

HERE = Path(__file__).resolve().parent
TD = HERE.parent  # tests/procedural_differential
INPUTS = HERE / "inputs"
# CI_PINS names another pins file for a local rehearsal only: every report
# records the pins' SHA-256, and `cover` requires the branch's ci/pins.json.
PINS_FILE = Path(os.environ.get("CI_PINS") or HERE / "pins.json")
PINS = json.loads(PINS_FILE.read_text())
CAP_MINUTES = 165  # 45 on the mini x 3.6 (coordinator 2026-12-24): a hung command only
# gti-test's own per-test CPU limits, for every part that runs gti-test on
# transcripts without a scale of its own (phase5_tests' four parts; parity):
# hosted runners are slower per core than the machines the limits were set
# on (coordinator 2026-12-24: on the VM at 8 jobs, 48 timeouts and no other
# failure at scale 1; 10,298 of 10,298 passed at 3).
TEST_TIME_SCALE = "3"
TIMEOUT_SCALE = "2"  # phase5_tests' whole-step timeouts (PD_TIMEOUT_SCALE)
SCALED_PARTS = ("on-phase5-units", "on-phase5-tests", "on-phase5-corpus", "on-parity")
# The slow tier (parity, phase5's ALONE) at twice the scale: its heaviest test
# took 101 CPU-s on the mini and up to 3.6 times that on a hosted runner, over
# the 120 s x 3 it would have (coordinator 2026-12-24).
SLOW_SCALE = f"{2 * float(TEST_TIME_SCALE):g}"
LIMITS = {
    "capped.py per command": f"{CAP_MINUTES} min (45 on the mini x 3.6; a stopped command is a reported failure)",
    "GTI_TEST_TIME_SCALE": f"{TEST_TIME_SCALE} in {', '.join(SCALED_PARTS[:3])}; {SLOW_SCALE} (twice) for phase5's ALONE tests and on-parity",
    "PD_TIMEOUT_SCALE": f"{TIMEOUT_SCALE} (phase5_tests' whole steps)",
    "unscaled": "the compiler's own limits (steps, depth, memory, the native engine's named limits); v90 and v91's "
                "10 s of native wall time a row (an overrun fails the part and goes to the verifier); forced_native.py's "
                "untraced runs (its own scales); every other tool's fixed timeouts",
}
RULED = json.loads((HERE / "ruled-failures.json").read_text())  # [{"run", "attempt", "part", "ruling"}]
PLATFORMS = ("linux", "macos")
# Estimates (Part.est) are Mac mini minutes; a hosted runner needs up to 3.6
# times the mini's CPU time (coordinator, 2026-12-24: macro_engine_switch 9.7 s
# on the mini, 34.8 s on hosted Linux; 2.3 was the typical case).
# The matrix and the table print hosted minutes; every shard must stay well
# inside the shard job's timeout (SHARD_TIMEOUT, the workflow's timeout-minutes).
HOSTED_FACTOR = 3.6
# A single small transcript that starts many processes took up to 6.9 times
# the mini's CPU time on hosted Linux (coordinator 2026-12-24), so the longest
# transcript of every part that runs gti-test needs about 7 times its mini time
# under its scaled limit. gti-test's limits (tests/runner/execute.h): check 2 s,
# run 5, lsp 3, project 20, slow 120, each times the part's scale.
# part: (longest transcript, its mini CPU-s, its limit in s, the part's scale, source)
HEADROOM = {
    "on-phase5-tests": [("step 5 (slow, alone): the heaviest slow macro test", 101.0, 120, SLOW_SCALE,
                         "coordinator, 1cb2f22bf's build on the mini"),
                        ("project step: tests/project/procedural_pointer_calls", 7.604, 20, TEST_TIME_SCALE,
                         "B, h-0957af80f on 4cf93bee0's tree (measure-4cf93)")],
    "on-phase5-corpus": [("tests/project/procedural_pointer_calls", 7.604, 20, TEST_TIME_SCALE,
                          "B, h-0957af80f on 4cf93bee0's tree (measure-4cf93); every other mode had 9x or more")],
    "on-parity": [("the heaviest slow test (parity_6: 79.1 s on d25bf8862's tree)", 101.0, 120, SLOW_SCALE,
                   "bounded by the slow tier's heaviest, coordinator")],
}
HEADROOM_NEEDED = 7
# Measured mini minutes behind the estimates (h-0957af80f on 4cf93bee0's tree,
# 4 jobs, rfc-0020/phase7/b/measure-4cf93): on-phase5-corpus 3.4 (both runs),
# off-refusals-sweep 6.1 (45 of 954 programs swept, 1818 step limits),
# gate-forcednative 0.7 (233 tests); on-parity 671 CPU-s at 6 jobs; each
# estimate is about twice its measurement or more.
SHARD_TIMEOUT = 340


class Part:
    def __init__(self, name, platform, shard, est, jobs, run, group="part", base=False):
        self.name, self.platform, self.shard, self.est, self.jobs, self.run, self.group = \
            name, platform, shard, est, jobs, run, group
        self.base = base  # the part reads main's build (ctx.gi, CI_BASE_PREFIX)

    @property
    def key(self):
        return f"{self.platform}:{self.name}"


PLAN: list[Part] = []


def part(name, platforms, shard, est, jobs=1, group="part", base=False):
    """Register one part on each platform; SHARD is a format string with {p};
    BASE: the part reads main's build (final_ci_test checks it against the code)."""
    def wrap(fn):
        for p in platforms:
            PLAN.append(Part(name, p, shard.format(p=p), est, jobs, fn, group, base))
        return fn
    return wrap


# ---------------------------------------------------------------- context

class Ctx:
    def __init__(self, env=os.environ):
        need = ["CI_PLATFORM", "CI_COMMIT", "CI_TREE", "CI_PREFIX", "CI_GTI_SHA256", "CI_OUT", "CI_JOBS"]
        missing = [k for k in need if not env.get(k)]
        assert not missing, f"missing {missing}"
        self.platform = env["CI_PLATFORM"]
        assert self.platform in PLATFORMS, self.platform
        self.commit = env["CI_COMMIT"]
        assert re.fullmatch(r"[0-9a-f]{40}", self.commit), self.commit
        self.h = self.commit[:9]
        self.tree = Path(env["CI_TREE"]).resolve()
        self.prefix = Path(env["CI_PREFIX"]).resolve()
        self.g = self.prefix / "bin/gti"
        self.gti_sha = env["CI_GTI_SHA256"]
        self.out = Path(env["CI_OUT"]).resolve()
        self.jobs = int(env["CI_JOBS"])
        self.units = Path(env["CI_UNITS"]) if env.get("CI_UNITS") else None
        self.base = Path(env["CI_BASE_PREFIX"]).resolve() if env.get("CI_BASE_PREFIX") else None
        self.base_commit = env.get("CI_BASE_COMMIT", "")
        self.base_sha = env.get("CI_BASE_SHA256", "")
        self.gi = self.base / "bin/gti" if self.base else None
        # final.py's environment: no GTI_ variable from outside, the compiler's
        # self-checks on in every part.
        self.env = {k: v for k, v in env.items() if not k.startswith("GTI_")}
        self.env["GTI_COMPILER_VALIDATION"] = "1"
        self.env["P6_REMOVED"] = str(self.out / "removed")
        self.env["PD_TIMEOUT_SCALE"] = TIMEOUT_SCALE
        self.env["PD_PROBES"] = str(INPUTS / "probes")
        (self.out / "removed").mkdir(parents=True, exist_ok=True)
        # A rehearsal (--sample): a few programs of each part, as final.py --sample.
        self.sample = False
        # Hosted runners: the prefixes are read-only installed prefixes, as the
        # final gate requires (prefix_pin.py --require-prefix). A local
        # rehearsal on shared prefixes sets CI_REQUIRE_PREFIX=0; reports record it.
        self.require_prefix = env.get("CI_REQUIRE_PREFIX", "1") == "1"
        # C-H1: which run and attempt this is ("local" outside Actions).
        self.run_id = env.get("GITHUB_RUN_ID", "local")
        self.attempt = int(env.get("GITHUB_RUN_ATTEMPT") or 1)

    def j(self, n):
        return min(n, self.jobs)


def sha(path: Path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def S(ctx, *args):
    """ARGS in a rehearsal (--sample) only."""
    return list(args) if ctx.sample else []


SOME = ["--only", "v61_textprod/opt_value", "v62a_refuse/a_2d", "v64_addrconst/ptr_scalar", "v69_cleanup/three_0",
        "v70_drop/same_pad_P", "v71_reuse/ended_P"]  # final.py's rehearsal programs


def sh(ctx, name, cmd, cwd=None, extra=None, log=None):
    """One command of part NAME under capped.py, its output appended to the
    part's log. Returns its exit code."""
    cmd = [str(c) for c in cmd]
    full = [sys.executable, str(TD / "gate/capped.py"), str(CAP_MINUTES), "--", *cmd]
    log = log or ctx.out / f"{name}.log"
    with open(log, "a") as f:
        f.write(f"$ (cd {cwd or TD}) {' '.join(cmd)}\n")
        f.flush()
        return subprocess.run(full, cwd=cwd or TD, env={**ctx.env, **(extra or {})},
                              stdout=f, stderr=subprocess.STDOUT).returncode


def say(ctx, name, text):
    with open(ctx.out / f"{name}.log", "a") as f:
        f.write(text.rstrip("\n") + "\n")


def last_lines(ctx, name, n=1):
    p = ctx.out / f"{name}.log"
    return p.read_text(errors="replace").splitlines()[-n:] if p.exists() else []


# ------------------------------------------------- final.py's common parts

SETS = sorted(INPUTS.glob("sets/*.py"))
NAMED = json.loads((TD / "phase6/refusals.json").read_text())


def call_set():
    return INPUTS / "sets" / next(iter(NAMED["call_places"]))


@part("on-refusals", PLATFORMS, "{p}-a", 70, 6)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/refusals.py", ctx.g, ctx.out / n, "--sets",
                       *[s for s in SETS if s.name in NAMED["sets"]], "--jobs", ctx.j(6), *S(ctx, *SOME)])


@part("on-refusals-resident", PLATFORMS, "{p}-b", 70, 6)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/refusals.py", ctx.g, ctx.out / n, "--resident", "--sets",
                       *[s for s in SETS if s.name in NAMED["sets"]], "--jobs", ctx.j(6), *S(ctx, *SOME)])


@part("off-callsites", PLATFORMS, "{p}-c", 20)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/callsites.py", ctx.g, ctx.out / n, "--set", call_set(), *S(ctx, "--only", "gc_opt")])


def fixtures():
    sys.path.insert(0, str(TD / "phase6"))
    from artifacts import FIXTURES  # noqa: E402
    return list(FIXTURES)


for _i in range(3):
    def _art(ctx, n, i=_i):
        return sh(ctx, n, [sys.executable, "phase6/artifacts.py", ctx.g, ctx.out / f"on-artifacts/{i}", "--jobs", ctx.j(4),
                           "--only", "one" if ctx.sample else ",".join(fixtures()[i::3])])
    part(f"on-artifacts-{_i}", PLATFORMS, "{p}-c" if _i == 0 else ("{p}-d" if _i == 1 else "{p}-e"), 45, 4)(_art)


def matrix_path(ctx):
    return ctx.tree / "tests/slow/project/procedural_value_carriers/run.py"


@part("off-carriers", PLATFORMS, "{p}-d", 30, 6)
def _(ctx, n):
    cells = ctx.out / "carriers/cells"
    cells.mkdir(parents=True, exist_ok=True)
    rc = sh(ctx, n, [sys.executable, matrix_path(ctx), ctx.g, "--all", "--jobs", ctx.j(6), "--work", cells, *S(ctx, "--shard", "1/200")],
            cwd=ctx.out / "carriers")
    known = re.search(r"\bKNOWN=([1-9]\d*)", (last_lines(ctx, n) or [""])[0])
    if known:  # final.py run(): refusals of the final product are a failure
        say(ctx, n, f"{known[0]}: refusals of the final product are a failure")
        rc = rc or 1
    return rc


@part("on-table", PLATFORMS, "{p}-e", 30)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/table.py", ctx.g, ctx.out / n, "--json", ctx.out / n / "table.json", *S(ctx, "--rows", "1")])


@part("on-resident", PLATFORMS, "{p}-z", 30)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/resident.py", ctx.g, ctx.out / n, "--json", ctx.out / n / "resident.json", *S(ctx, "--cases", "1")])


SAVED_PARTS = ("on-phase5-units", "on-phase5-tests", "on-phase5-corpus")  # C-F4: each must print REPEATS TOTAL
# PR 1078 carries the repeats in the tree's own check.py (patches 1 to 3):
# nothing is replaced, the family reports its repeats (C-F2).
SAVED = ["--saved-repeats", PINS["saved_check_tree_sha256"]]


@part("on-phase5-units", PLATFORMS, "{p}-build", 30, 6, group="build")
def _(ctx, n):
    """phase5_tests' steps 1 (unit cases, the ctest set): they need the build
    tree, so they run in the build job, on the build it packaged."""
    assert ctx.units and ctx.units.is_file(), "CI_UNITS"
    return sh(ctx, n, [sys.executable, "phase6/phase5_tests.py", ctx.prefix, ctx.tree, ctx.units, ctx.out / n,
                       "--commit", ctx.h, "--jobs", ctx.j(6), "--steps", "units,ctest", *SAVED, *S(ctx, "--sample")],
              extra={"GTI_TEST_TIME_SCALE": TEST_TIME_SCALE})


# final.py's on-phase5-tests is one part; here its steps 2 to 5 run as two
# parts in two shards (a 3-core runner would need most of its 6 hours for
# all four). Together with on-phase5-units they run every step once: the
# cover requires all three parts.
for _name, _steps, _shard, _est in (("on-phase5-tests", "project,main,alone", "{p}-f", 45),
                                    ("on-phase5-corpus", "corpus", "{p}-x", 10)):
    def _p5(ctx, n, steps=_steps):
        """phase5_tests' later steps (project tests, main's tests, the slow
        tests alone; or the corpus twice), the patched check.py of
        macro_saved_outputs in place (C-F4)."""
        return sh(ctx, n, [sys.executable, "phase6/phase5_tests.py", ctx.prefix, ctx.tree, ctx.prefix / "bin/gti", ctx.out / n,
                           "--commit", ctx.h, "--jobs", ctx.j(6), "--steps", steps, *SAVED, *S(ctx, "--sample")],
                  extra={"GTI_TEST_TIME_SCALE": TEST_TIME_SCALE})
    part(_name, PLATFORMS, _shard, _est, 6)(_p5)


@part("on-mutations", PLATFORMS, "{p}-g", 30)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/mutations.py", ctx.g, ctx.out / n, "--json", ctx.out / n / "mutations.json"])


@part("on-isolation", PLATFORMS, "{p}-g2", 30)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/isolation_warm.py", ctx.g, ctx.out / n])


@part("on-parity", PLATFORMS, "{p}-h", 15, 6)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase7/parity.py", ctx.prefix, ctx.tree, ctx.out / n, "--jobs", ctx.j(6), *S(ctx, "--sample")],
              extra={"GTI_TEST_TIME_SCALE": SLOW_SCALE})


FIRST = {"v89_deadassign": "tok_local_destroy_assign", "v90_size": "deep_s8_n1000", "v91_frame": "k20_s1000000_d14"}
for _s, _shard, _est in (("v89_deadassign", "{p}-g", 20), ("v90_size", "{p}-y", 30), ("v91_frame", "{p}-y", 40)):
    def _counted(ctx, n, s=_s):
        return sh(ctx, n, [sys.executable, "phase7/counted_sets.py", s, ctx.g, ctx.out / f"on-{s}", "--tree", ctx.tree,
                           *S(ctx, "--cases", FIRST[s])])
    part(f"on-{_s.split('_')[0]}", PLATFORMS, _shard, _est, 2 if _s == "v91_frame" else 1)(_counted)


@part("on-switch", PLATFORMS, "{p}-z", 15)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase7/switch.py", ctx.g, ctx.tree / "tests/project/macro_engine_switch/check.py",
                       ctx.out / n, *S(ctx, "--cases", "switched")])


@part("on-lsp", PLATFORMS, "{p}-z", 30, 2)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase7/lsp_counted.py", ctx.prefix, ctx.out / n,
                       *(["--rounds", "1", "--cases", "exit,refusal"] if ctx.sample else ["--rounds", "5"])])


# One storage-gate shard (about an hour on the mini at 6 jobs) a job.
GATE_SHARDS = {m: tuple(f"{{p}}-{m}-{i}" for i in range(4)) for m in ("full", "limits", "determinism")}
for _mode, _shards in GATE_SHARDS.items():
    for _i, _sh in enumerate(_shards):
        def _gate(ctx, n, mode=_mode, i=_i):
            return sh(ctx, n, [sys.executable, "phase6/storage_gate.py", "--mode", mode, "--gti", ctx.g,
                               "--out", ctx.out / f"on-{mode}/{i}", "--part", "0/300" if ctx.sample else f"{i}/4", "--jobs", ctx.j(6)])
        part(f"on-{_mode}-{_i}", PLATFORMS, _sh, 60, 6)(_gate)


# ------------------------------------------------- the Mac mini's own parts

def gate_env(ctx):
    """decision.sh's environment for its parts (env.sh): storage off, the
    native profile's criterion and its excused list."""
    sys.path.insert(0, str(TD))
    import criterion as K  # noqa: E402
    return {"GTI_MACRO_DISABLE_CACHE": "1", "PD_CRITERION": "1", "PD_EXCUSED": json.dumps(K.EXCUSED)}


def native_seed(ctx):
    sys.path.insert(0, str(TD))
    import step_trace as ST  # noqa: E402
    return ST.part_seed(ctx.h, "native")


NATIVE_SHARDS = {"full": 2, "limits": 6, "determinism": 2, "ibasefull": 2}
NATIVE_CI_SHARD = {("full", 0): "macos-o", ("full", 1): "macos-o", ("ibasefull", 0): "macos-o2", ("ibasefull", 1): "macos-o2",
                   **{("limits", i): "macos-p" if i < 3 else "macos-p2" for i in range(6)},
                   ("determinism", 0): "macos-q", ("determinism", 1): "macos-q2"}
for (_mode, _i), _sh in NATIVE_CI_SHARD.items():
    def _native(ctx, n, mode=_mode, i=_i):
        """decision.sh parts full, limits, determinism and ibasefull: one
        native_gate.py shard (the cover is in the cover job)."""
        main = ["--main-gti", ctx.gi] if ctx.gi else []
        assert mode != "ibasefull" or ctx.gi, "ibasefull needs main's build"
        return sh(ctx, n, [sys.executable, "native_gate.py", "--mode", mode, "--gti", ctx.g, *main,
                           "--out", ctx.out / f"gate-{mode}/{i}", "--part", "0/300" if ctx.sample else f"{i}/{NATIVE_SHARDS[mode]}",
                           "--seed", native_seed(ctx), "--jobs", ctx.j(6)],
                  extra=gate_env(ctx))
    part(f"gate-{_mode}-{_i}", ("macos",), _sh, {"full": 25, "limits": 20, "determinism": 45, "ibasefull": 25}[_mode], 6,
         base=True)(_native)


@part("gate-p38", ("macos",), "macos-r", 5, 1)
def _(ctx, n):
    names = ["f31_mvref_temp", "f32_mvref_named", "f33_mvref_two_temp", "f34_mvref_two_named", "f35_mvref_vector",
             "f36_mvref_noop", "f37_mvref_control"]
    work = ctx.out / "p38-probes"
    shutil.copytree(INPUTS / "probes", work)
    log = ctx.out / "p38.run2.log"
    rc = sh(ctx, n, [sys.executable, "run2.py", ctx.g, *names], cwd=work, extra=gate_env(ctx), log=log)
    say(ctx, n, log.read_text(errors="replace"))
    if rc:
        say(ctx, n, f"BLOCKER in p38: run2.py exited {rc}")
        return rc
    cases = ctx.out / "p38.cases"
    cases.write_text("\n".join(names) + "\n")
    rc = sh(ctx, n, [sys.executable, "gate/requests.py", "--run2", log, "--expect", cases])
    rc = rc or sh(ctx, n, [sys.executable, "check_rulings.py", "--final", "--no-interpreter-bugs", "--probes", log])
    excused = [l for l in log.read_text().splitlines() if l.startswith("EXCUSED ")]
    say(ctx, n, f"p38: {len(excused)} EXCUSED (criterion.EXCUSED)\n" + "\n".join(f"p38: {l}" for l in excused))
    return rc


# decision.sh part repros, without f285/tv: its two cases are lifted from
# Glazier's tailwind package, which is not public (LEFT_OUT).
REPRO_DIRS = ("48ca/vecelem6", "f285", "checkfirst", "checkfirst/plain", "heapfm", "48ca", "4dd", "ab9/ordgroups",
              "loopsyntax", "paren")


@part("gate-repros", ("macos",), "macos-r", 15, 1)
def _(ctx, n):
    work = ctx.out / "repros"
    shutil.copytree(INPUTS / "repros", work)
    txt, cases = ctx.out / "repros.txt", ctx.out / "repros.cases"
    with open(txt, "w") as t, open(cases, "w") as c:
        for d in REPRO_DIRS:
            for h in sorted((work / d).glob("*.helper")):
                c.write(f"repros/{d}/{h.stem}\n")
            t.flush(), c.flush()
            log = ctx.out / f"repros-{d.replace('/', '_')}.log"
            rc = sh(ctx, n, [sys.executable, work / "f285/run.py", ctx.g], cwd=work / d, extra=gate_env(ctx), log=log)
            for l in log.read_text(errors="replace").splitlines():
                if not l.startswith("$ "):
                    t.write(f"repros/{d}: {l}\n")
            if rc:
                say(ctx, n, f"BLOCKER in repros: the runner exited {rc} in {d}")
                return rc
    say(ctx, n, f"repros SAME {sum(': SAME' in l for l in txt.read_text().splitlines())}")
    rc = sh(ctx, n, [sys.executable, "gate/requests.py", "--repros", txt, "--expect", cases])
    diffs = sorted(l for l in txt.read_text().splitlines() if re.search(r": (DIFF|NONDET)", l))
    if diffs:  # PROFILE=native: no DIFF at all
        say(ctx, n, "BLOCKER in repros:\n" + "\n".join(diffs))
        rc = rc or 1
    return rc


@part("gate-syntax", ("macos",), "macos-r", 10, 4)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "syntax_diff.py", "--gti", ctx.g, "--out", ctx.out / "syntax", "--jobs", ctx.j(4),
                       "--criterion"], extra=gate_env(ctx))


@part("gate-syntaxops", ("macos",), "macos-r", 10, 4)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "syntax_ops.py", "--gti", ctx.g, "--out", ctx.out / "syntaxops", "--jobs", ctx.j(4),
                       "--criterion"], extra=gate_env(ctx))


@part("gate-forcednative", ("macos",), "macos-s", 5, 6)
def _(ctx, n):
    rc = sh(ctx, n, [sys.executable, "gate/build_record.py", ctx.prefix, ctx.h, "--repo", ctx.tree,
                     *(["--require-prefix"] if ctx.require_prefix else [])],
            extra=gate_env(ctx))
    if rc:
        return rc
    src = ctx.out / "forcednative-src"
    (src / "tests/ui").mkdir(parents=True)
    if ctx.sample:  # a rehearsal: the top-level tests, procedural_step_limits and standard_concat_1 only
        (src / "tests/ui/macros").mkdir()
        for t in sorted((ctx.tree / "tests/ui/macros").glob("*.gti")):
            shutil.copyfile(t, src / "tests/ui/macros" / t.name)
        shutil.copytree(ctx.tree / "tests/ui/macros/procedural_step_limits", src / "tests/ui/macros/procedural_step_limits")
        (src / "tests/ui/macros/procedural_syntax").mkdir()  # forced_native.py's EXCEPTION test
        shutil.copyfile(ctx.tree / "tests/ui/macros/procedural_syntax/standard_concat_1.gti",
                        src / "tests/ui/macros/procedural_syntax/standard_concat_1.gti")
    else:
        shutil.copytree(ctx.tree / "tests/ui/macros", src / "tests/ui/macros")
    return sh(ctx, n, [sys.executable, "gate/forced_native.py", "--gti", ctx.g, "--gti-test", ctx.prefix / "bin/gti-test",
                       "--tests", src / "tests/ui/macros", "--out", ctx.out / "forcednative", "--jobs", ctx.j(6),
                       "--criterion"], extra=gate_env(ctx))


@part("gate-isolation", ("macos",), "macos-r2", 40, 6)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "isolation.py", "--gti", ctx.g, "--out", ctx.out / "isolation", "--sample", "4" if ctx.sample else "60",
                       "--jobs", ctx.j(6), "--from", TD / "gate/isolation-from.json"], extra=gate_env(ctx))


@part("off-refusals-sweep", ("macos",), "macos-t", 15, 6)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/refusals.py", ctx.g, ctx.out / n, "--sets",
                       *[s for s in SETS if s.name in NAMED["sets"]], "--jobs", ctx.j(6), "--sweep", *S(ctx, "--only", "v67_dflt2/arr_class")])


DEPTHS = 8
for _i in range(DEPTHS):
    def _depth(ctx, n, i=_i):
        assert ctx.gi, "depthfull needs main's build"
        v17 = INPUTS / "v17"
        return sh(ctx, n, [sys.executable, "depth_lane.py", "--criterion", "--storage-cold",
                           "--part", "0/400" if ctx.sample else f"{i}/{DEPTHS}",
                           "--gti", ctx.g, "--main-gti", ctx.gi, "--out", ctx.out / f"on-depthfull/{i}", "--jobs", 1,
                           "--depth-dir", ctx.tree / "tests/project/procedural_depth",
                           "--program-dir", v17 / "v17_flow", "--program-dir", v17 / "v17_dtor"])
    part(f"on-depthfull-{_i}", ("macos",), f"macos-u{_i // 2}", 35, 1, base=True)(_depth)


# ------------------------------------------------------ the VM's own parts

SWEEPS = 6
for _i in range(SWEEPS):
    def _sweep(ctx, n, i=_i):
        return sh(ctx, n, [sys.executable, "phase6/sweep.py", ctx.g, ctx.out / f"off-sweep/{i}", "--matrix", matrix_path(ctx),
                           "--shard", "1/400" if ctx.sample else f"{i + 1}/{SWEEPS}", "--jobs", ctx.j(6)])
    part(f"off-sweep-{_i}", ("linux",), f"linux-o{_i}", 45, 6)(_sweep)


# ------------------------------------------------------------------ covers
# Every program exactly once across a part's shards: final.py's covers and
# decision.sh's limits/determinism/full/ibasefull covers. They read the
# shards' report.json files, which every shard job uploads.

def dirs(ctx, sub, count):
    return [ctx.out / f"{sub}/{i}" for i in range(count)]


for _m in ("full", "limits", "determinism"):
    def _gcover(ctx, n, m=_m):
        return sh(ctx, n, [sys.executable, "phase6/storage_gate.py", "--cover", m, ctx.g, *dirs(ctx, f"on-{m}", 4)])
    part(f"on-{_m}-cover", PLATFORMS, "{p}-cover", 2, group="cover")(_gcover)


@part("macro-cases-cover", PLATFORMS, "{p}-cover", 2, group="cover")
def _(ctx, n):
    """Every fast or slow gti-test macro test of the product in exactly one
    part (coordinator, PR 1078 at b0380b459): ci/cases_cover.py."""
    return sh(ctx, n, [sys.executable, HERE / "cases_cover.py", ctx.prefix, ctx.tree, ctx.out / "on-phase5-corpus",
                       ctx.out / "on-phase5-tests", ctx.out / "on-parity"])


@part("on-artifacts-cover", PLATFORMS, "{p}-cover", 2, group="cover")
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/artifacts.py", "--cover", ctx.g, *dirs(ctx, "on-artifacts", 3)])


@part("on-depthfull-cover", ("macos",), "macos-cover", 2, group="cover", base=True)
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "depth_lane.py", "--cover", ctx.g, ctx.gi, *dirs(ctx, "on-depthfull", DEPTHS)])


@part("off-sweep-cover", ("linux",), "linux-cover", 2, group="cover")
def _(ctx, n):
    return sh(ctx, n, [sys.executable, "phase6/sweep.py", "--cover", ctx.g, matrix_path(ctx), *dirs(ctx, "off-sweep", SWEEPS)])


for _m, _count in NATIVE_SHARDS.items():
    def _ncover(ctx, n, m=_m, count=_count):
        return sh(ctx, n, [sys.executable, "native_gate.py", "--cover", m, ctx.g, native_seed(ctx),
                           *dirs(ctx, f"gate-{m}", count)])
    part(f"gate-{_m}-cover", ("macos",), "macos-cover", 2, group="cover")(_ncover)


# decision.sh's native summary (verifier RULING C-H2, C-H3): native_lists.py's
# counts and complete IMPROVEMENT, PREEXISTING and KNOWN lists over the gate
# parts this plan has, and the EXCUSED lists of full, depthfull and p38 on
# their own. The verdict prints them (PRINTED_PARTS).
LIST_PARTS = ("full", "limits", "determinism", "ibasefull", "depthfull", "p38", "repros", "syntax", "syntaxops",
              "forcednative", "isolation")
LIST_LAYOUT = {"full": "gate-full", "limits": "gate-limits", "determinism": "gate-determinism",
               "ibasefull": "gate-ibasefull", "depthfull": "on-depthfull", "p38.log": "p38.run2.log",
               "repros.txt": "repros.txt", "syntax": "syntax", "syntaxops": "syntaxops",
               "forcednative.log": "gate-forcednative.log", "isolation.log": "gate-isolation.log"}
PRINTED_PARTS = ("gate-lists",)


def excused_lists(ctx) -> list[str]:
    """decision.sh summary's EXCUSED lists, from the same lines: full's
    ': EXCUSED: ' findings in its shards' logs, depthfull's 'EXCUSED at'
    lines, p38's 'EXCUSED ' lines of run2.py. Every shard's log must be there
    (verifier C-H8: no log is never "0 EXCUSED"): a missing one raises."""
    def logs(names):
        missing = [n for n in names if not (ctx.out / n).is_file()]
        if missing:
            raise FileNotFoundError(f"no log of {missing}: the EXCUSED list would be incomplete")
        return [ctx.out / n for n in names]

    def grep(pattern, files, start=False):
        return [l for f in files for l in f.read_text(errors="replace").splitlines()
                if (l.startswith(pattern) if start else pattern in l)]
    out = []
    for q, rows in (("full", grep(": EXCUSED: ", logs([f"gate-full-{i}.log" for i in range(NATIVE_SHARDS["full"])]))),
                    ("depthfull", grep("EXCUSED at", logs([f"on-depthfull-{i}.log" for i in range(DEPTHS)]))),
                    ("p38", grep("EXCUSED ", logs(["p38.run2.log"]), start=True))):
        out.append(f"summary: EXCUSED in {q}: {len(rows)}")
        out += [f"summary: EXCUSED {q}: {l}" for l in rows]
    return out


@part("gate-lists", ("macos",), "macos-cover", 2, group="cover")
def _(ctx, n):
    o = ctx.out / "lists"
    o.mkdir(exist_ok=True)
    for k, v in LIST_LAYOUT.items():
        if (ctx.out / v).exists() and not (o / k).exists():
            (o / k).symlink_to(ctx.out / v)
    rc = sh(ctx, n, [sys.executable, "gate/native_lists.py", o, o / "no-parse", "--parts", ",".join(LIST_PARTS)])
    try:
        say(ctx, n, "\n".join(excused_lists(ctx)))
    except (OSError, KeyError, ValueError) as e:
        say(ctx, n, f"BLOCKER: the EXCUSED lists: {type(e).__name__}: {e}")
        rc = rc or 1
    return rc


# What final.py runs and this run does not, and why (printed by `table`).
LEFT_OUT = {
    "on-glazier-* and on-glazier-cover (both machines)": "Glazier is not public; the coordinator runs it locally (owner)",
    "real (mini gate)": "real-macro snapshots of Agency and Glazier, neither public (owner: Agency not at all)",
    "lifted (mini gate)": "its probes l*.helper/.tok are lifted from Glazier's tailwind and gsx packages",
    "parse (mini gate) and on-parse (mini)": "tailwind::parse, a verbatim copy of Glazier's tailwind package",
    "repros f285/tv (part of the mini gate's repros)": "its two cases are lifted from Glazier's tailwind package",
    "steps (mini)": "not a verdict; it reads the outputs of real, which is left out",
    "off-across-* and off-across-cover (VM)": "its base compiler f9140eb53 is not a public commit",
    "on-table-codex (VM)": "its other compiler bfcff17e4 is not a public commit",
}
# Not covered beyond final.py's parts (verifier RULING (5)).
NOT_COVERED = {
    "arm64 Linux and x86-64 macOS": "the hosted runners are x86-64 Linux (ubuntu-24.04) and arm64 macOS (macos-26)",
    "the tied builds (d25bf8862 on the Mac mini and the VM)": "this run builds the merged commit anew, with another "
                                                               "toolchain, on other machines",
    "Agency": "not public; no part of this run reads it (owner)",
}


# --------------------------------------------------------------- commands

def shards():
    s: dict[str, list[Part]] = {}
    for p in PLAN:
        s.setdefault(p.shard, []).append(p)
    return s


def base_plan_errors(plan) -> list[str]:
    """C-H6 (verifier 2026-12-24 21:59, d): the build jobs have no main's build
    (CI_BASE_PREFIX is unset there), and the verdict lets the macos-build report
    name no base; so no build-group part may read main's build."""
    return [f"{p.key} is in the build group but reads main's build" for p in plan if p.group == "build" and p.base]


if (_bad := base_plan_errors(PLAN)):
    raise SystemExit("final_ci.py: the plan is refused: " + "; ".join(_bad))


def cmd_matrix(_a):
    rows = []
    for name, parts in sorted(shards().items()):
        group = parts[0].group
        if group != "part":
            continue
        rows.append({"shard": name, "platform": parts[0].platform,
                     "os": "ubuntu-24.04" if parts[0].platform == "linux" else "macos-26",
                     "parts": len(parts), "estimate": round(sum(p.est for p in parts) * HOSTED_FACTOR)})
    print(json.dumps({"include": rows}))
    return 0


def cmd_table(_a):
    for name, parts in sorted(shards().items()):
        print(f"{name:13} {parts[0].platform:5} {round(sum(p.est for p in parts) * HOSTED_FACTOR):4} hosted min  "
              + ", ".join(p.name for p in parts))
    per = {pl: round(sum(p.est for p in PLAN if p.platform == pl) * HOSTED_FACTOR) for pl in PLATFORMS}
    print(f"{len(PLAN)} parts in {len(shards())} shards; estimated hosted part minutes ({HOSTED_FACTOR} x the mini's): {per}")
    print(f"headroom of the longest transcript (limit x scale / mini CPU; needed about {HEADROOM_NEEDED}x):")
    for part, rows in HEADROOM.items():
        for what, cpu, limit, scale, src in rows:
            room = limit * float(scale) / cpu
            print(f"  {part}: {what}: {cpu} s of {limit} s x {scale} = {room:.1f}x"
                  f"{'' if room >= HEADROOM_NEEDED else '  TOO LITTLE'} ({src})")
    print_left_out()
    return 0


def print_left_out():
    print("Left out of final.py's plan:")
    for k, v in LEFT_OUT.items():
        print(f"  {k}: {v}")
    print("Not covered either:")
    for k, v in NOT_COVERED.items():
        print(f"  {k}: {v}")


def pin_line(ctx) -> str:
    out = subprocess.run([sys.executable, str(TD / "gate/prefix_pin.py"), *(["--require-prefix"] if ctx.require_prefix else []),
                          str(ctx.g),
                          *([str(ctx.gi)] if ctx.gi else [])], capture_output=True, text=True)
    return out.stdout.strip() if out.returncode == 0 else f"BLOCKER {out.stdout.strip()} {out.stderr.strip()}"


def ledger_counts(path: Path) -> dict | None:
    """A part's step-limit ledger (PD_LIMIT_LEDGER, verifier V38, C-H4): the
    runs whose records were verified as each engine's, and those that were
    not. None when nothing was recorded."""
    lines = path.read_text().split("\n") if path.exists() else []
    c: dict = {}
    for l in filter(None, lines):
        _, engine, state = l.split()
        c.setdefault(engine, {"ran": 0, "not-run": 0})[state] += 1
    return c or None


def first_parent_check(tree: Path, commit: str) -> list[str]:
    """C-H5: main's build is the product's first parent, read from git. The
    workflow checks the product out with fetch-depth 2 so the parent is
    there; --verify makes a parent git cannot read a BLOCKER with git's own
    error, never the echoed revision name (run 51574381700 attempt 1)."""
    parent = subprocess.run(["git", "-C", str(tree), "rev-parse", "--verify", f"{commit}^1"],
                            capture_output=True, text=True)
    if parent.returncode:
        return [f"the product's first parent ({commit}^1) cannot be read from git: "
                f"{parent.stderr.strip()[:200] or 'exit ' + str(parent.returncode)}"]
    if parent.stdout.strip() != PINS["base_commit"]:
        return [f"the pinned base {PINS['base_commit']} is not the product's first parent {parent.stdout.strip()}"]
    return []


def preflight(ctx) -> list[str]:
    """final.py's pins before anything runs: the reviewed pins, the product
    tree at the pinned commit, its carrier matrix and saved_outputs check.py,
    the verifier's named sets and the CI inputs by SHA-256."""
    why = [f"pins.json {k} is a placeholder" for k, v in PINS.items() if str(v).startswith("PLACEHOLDER")]
    if PINS["product_commit"] != ctx.commit:
        why.append(f"CI_COMMIT {ctx.commit} is not the pinned product commit {PINS['product_commit']}")
    if ctx.base_commit and PINS["base_commit"] != ctx.base_commit:
        why.append(f"CI_BASE_COMMIT {ctx.base_commit} is not the pinned base {PINS['base_commit']}")
    why += first_parent_check(ctx.tree, ctx.commit)
    head = subprocess.run(["git", "-C", str(ctx.tree), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", str(ctx.tree), "status", "--porcelain"], capture_output=True, text=True).stdout
    if head != ctx.commit or dirty:
        why.append(f"the product tree is at {head or '?'}{' with changes' if dirty else ''}, not a clean {ctx.commit}")
    for f, k in ((matrix_path(ctx), "matrix_sha256"),
                 (ctx.tree / "tests/project/macro_saved_outputs/check.py", "saved_check_tree_sha256")):
        if not f.is_file() or sha(f) != PINS[k]:
            why.append(f"{f} is not the pinned {k} {PINS[k]}")
    found = {f.name: sha(f) for f in SETS}
    if found != NAMED["sets"] | NAMED["call_places"]:
        why.append("ci/inputs/sets are not the named sets of phase6/refusals.json")
    for line in (HERE / "inputs.sha256").read_text().splitlines():
        digest, rel = line.split("  ", 1)
        if not (TD / rel).is_file() or sha(TD / rel) != digest:
            why.append(f"input {rel} is not its pinned SHA-256")
    pinned = {l.split("  ", 1)[1] for l in (HERE / "inputs.sha256").read_text().splitlines()}
    have = {str(p.relative_to(TD)) for p in INPUTS.rglob("*") if p.is_file()}
    if have != pinned:
        why.append(f"ci/inputs holds files outside inputs.sha256: {sorted(have ^ pinned)[:5]}")
    return why


# The macro_saved_outputs family (nine transcripts at 4cf93bee0): a part that
# ran any of them must print exactly one REPEATS TOTAL line (verifier
# 2026-12-24), as SAVED_PARTS always must.
FAMILY = re.compile(r"^tests/(slow/)?project/macro_saved_outputs[^/]*/test\.transcript$")


def family_ran(ctx, started: float) -> list[str]:
    """The family transcripts in the gti-test reports (--json) this part wrote."""
    ran = set()
    for f in ctx.out.rglob("*.jsonl"):
        try:
            if f.stat().st_mtime < started:
                continue
            for l in f.read_text(errors="replace").splitlines():
                if l.strip() and FAMILY.match(str(json.loads(l).get("path", ""))):
                    ran.add(json.loads(l)["path"])
        except (OSError, ValueError, AttributeError):
            continue
    return sorted(ran)


def part_record(ctx, p, rc, started: float, ledger: Path) -> dict:
    """What the report keeps of one part; the REPEATS TOTAL rules can fail it."""
    lines = last_lines(ctx, p.name, 400)
    total = [int(m[1]) for l in lines if (m := re.match(r"REPEATS TOTAL (\d+)", l))]
    rec = {"rc": rc, "minutes": round((time.time() - started) / 60, 1), "group": p.group,
           "last": (lines or [""])[-1][:300],
           "capped": [l for l in lines if l.startswith("CAPPED")],
           "replaced": [l for l in lines if l.startswith("REPLACED ")],
           "repeat_lines": [l for l in lines if l.startswith(("REPEAT ", "REPEATS "))],
           "limit_runs": ledger_counts(ledger),
           "print": lines if p.name in PRINTED_PARTS else []}
    family = family_ran(ctx, started)
    rec["family"] = family
    if p.name in SAVED_PARTS or family:
        if rc == 0 and len(total) != 1:
            rec["rc"] = 1
            say(ctx, p.name, f"no REPEATS TOTAL line (family run: {family}): the replacement's repeats are unknown, so the part fails")
        rec["repeats"] = total[0] if total else None
    return rec


def cmd_run(a):
    ctx = Ctx()
    ctx.sample = a.sample
    ctx.out.mkdir(parents=True, exist_ok=True)
    mine = [p for p in PLAN if p.shard == a.shard]
    assert mine, f"no shard {a.shard}"
    assert all(p.platform == ctx.platform for p in mine), f"{a.shard} is not a {ctx.platform} shard"
    report = {"shard": a.shard, "platform": ctx.platform, "commit": ctx.commit, "gti_sha256": ctx.gti_sha,
              "base_commit": ctx.base_commit, "base_sha256": ctx.base_sha, "tools": a.tools,
              "pins_sha256": sha(PINS_FILE), "sample": ctx.sample, "require_prefix": ctx.require_prefix,
              "run_id": ctx.run_id, "attempt": ctx.attempt, "limits": LIMITS,
              "parts": {}, "started": time.time()}

    def write():
        report["ended"] = time.time()
        Path(a.report).write_text(json.dumps(report, indent=1))

    def check_compilers():
        why = []
        if sha(ctx.g) != ctx.gti_sha:
            why.append(f"{ctx.g} is not the build job's compiler {ctx.gti_sha}")
        if ctx.gi and sha(ctx.gi) != ctx.base_sha:
            why.append(f"{ctx.gi} is not main's build {ctx.base_sha}")
        return why

    write()  # a shard that dies early still says what it was
    if (why := preflight(ctx)):
        for w in why:
            print(f"BLOCKER: {w}")
        report["preflight"] = why
        write()
        return 1
    print("limits: " + "; ".join(f"{k}: {v}" for k, v in LIMITS.items()))
    for p in mine:
        started = time.time()
        # A part that started and never finished has rc None: it never reported (C-H1).
        report["parts"][p.key] = {"rc": None, "group": p.group, "last": "started, never finished"}
        write()
        ledger = ctx.out / "limitruns" / p.name  # C-H4: every part has its own ledger
        ledger.parent.mkdir(parents=True, exist_ok=True)
        ledger.write_text("")
        ctx.env["PD_LIMIT_LEDGER"] = str(ledger)
        why = check_compilers()
        pin0 = pin_line(ctx)
        if pin0.startswith("BLOCKER"):
            why.append(pin0)
        if why:
            rc = 1
            say(ctx, p.name, "BLOCKER: " + "; ".join(why))
        else:
            say(ctx, p.name, f"part {p.key} on {ctx.commit} gti {ctx.gti_sha}; pin {pin0}")
            try:
                rc = p.run(ctx, p.name)
            except Exception as e:  # a crashed part fails, it is never skipped
                say(ctx, p.name, f"BLOCKER: the part raised {type(e).__name__}: {e}")
                rc = 1
            pin1 = pin_line(ctx)
            if pin1 != pin0 or check_compilers():
                say(ctx, p.name, f"BLOCKER: the compiler or its trees changed during the part: {pin1}")
                rc = rc or 1
        rec = part_record(ctx, p, rc, started, ledger)
        report["parts"][p.key] = rec
        write()
        print(f"{p.key}: rc {rec['rc']}, {rec['minutes']} min: {rec['last'][:200]}", flush=True)
    bad = [k for k, r in report["parts"].items() if r["rc"] != 0]
    print(f"shard {a.shard}: {len(mine) - len(bad)} of {len(mine)} parts passed" + (f"; failed {bad}" if bad else ""))
    return 1 if bad else 0


def cmd_cover(a):
    """Every part of the plan passed, on one commit, with one compiler per
    platform (and the pinned base on macOS), from one tools commit, in one
    run. Every attempt of every shard is listed; a part that reported a
    failure in any attempt is NOT A PASS unless the verifier ruled on that
    failure (ruled-failures.json); a later attempt counts by itself only for
    a part that never reported. A missing report leaves its parts missing."""
    reports = [json.loads(Path(f).read_text()) for f in a.reports]
    why = []
    by_part: dict[str, list[tuple[dict, dict]]] = {}
    commits = {r["commit"] for r in reports}
    tools = {r["tools"] for r in reports}
    runs = {r.get("run_id") for r in reports}
    if len(commits) != 1:
        why.append(f"more than one product commit: {sorted(commits)}")
    if len(tools) != 1:
        why.append(f"more than one tools commit: {sorted(tools)}")
    if len(runs) != 1:
        why.append(f"reports of more than one run: {sorted(map(str, runs))}")
    if commits != {PINS["product_commit"]}:
        why.append(f"the shards' commit {sorted(commits)} is not the pinned product {PINS['product_commit']}")
    if a.tools and tools != {a.tools}:
        why.append(f"the shards' tools {sorted(tools)} are not this run's tools commit {a.tools}")
    for pl in PLATFORMS:
        g = {r["gti_sha256"] for r in reports if r["platform"] == pl}
        if len(g) != 1:
            why.append(f"{pl}: {len(g)} compilers, not 1: {sorted(g)}")
        if a.gti and a.gti.get(pl) and g != {a.gti[pl]}:
            why.append(f"{pl}: the shards' compiler {sorted(g)} is not the build job's {a.gti[pl]}")
    # C-H6: every macOS report names the pinned base and the build job's base
    # compiler, one pair for all. The one exception (verifier 2026-12-24 21:59):
    # the report of shard macos-build with exactly that shard's parts, which
    # never read main's build (base_plan_errors), may instead name no base.
    want_base = (PINS["base_commit"], a.base_gti) if a.base_gti else None
    build_keys = {p.key for p in PLAN if p.shard == "macos-build"}
    bases = set()
    for r in reports:
        if r["platform"] != "macos":
            continue
        pair = (r.get("base_commit") or "", r.get("base_sha256") or "")
        if r["shard"] == "macos-build" and set(r.get("parts") or {}) == build_keys:
            if pair != ("", "") and pair != want_base:
                why.append(f"macos-build: the base {pair} is neither none nor the pinned base "
                           f"{PINS['base_commit']} with the build job's {a.base_gti}")
            continue
        bases.add(pair)
    if (len(bases) != 1 or (want_base and bases != {want_base})
            or any(b[0] != PINS["base_commit"] or not b[1] for b in bases)):
        why.append(f"macos: the base compilers {sorted(map(str, bases))} are not the pinned base "
                   f"{PINS['base_commit']} with the build job's {a.base_gti}")
    seen_attempt = set()
    for r in reports:
        if r.get("pins_sha256") != sha(HERE / "pins.json"):
            why.append(f"shard {r['shard']} used other pins ({r.get('pins_sha256')}), not ci/pins.json")
        if r.get("sample") or not r.get("require_prefix"):
            why.append(f"shard {r['shard']} is a rehearsal (sample or writable prefixes): never a pass")
        if r.get("preflight"):
            why.append(f"shard {r['shard']} attempt {r.get('attempt')} stopped before its parts: {r['preflight'][:3]}")
        if (r["shard"], r.get("attempt")) in seen_attempt:
            why.append(f"two reports of shard {r['shard']} attempt {r.get('attempt')}")
        seen_attempt.add((r["shard"], r.get("attempt")))
        for k, rec in r["parts"].items():
            by_part.setdefault(k, []).append((r, rec))
    plan = {p.key: p for p in PLAN}
    print("attempts:")
    for r in sorted(reports, key=lambda r: (r["shard"], r.get("attempt") or 0)):
        st = {k: ("pass" if rec["rc"] == 0 else "never reported" if rec["rc"] is None else f"FAILED rc {rec['rc']}" + (" CAPPED" if rec.get("capped") else ""))
              for k, rec in r["parts"].items()}
        print(f"  {r['shard']} attempt {r.get('attempt')} (run {r.get('run_id')}): "
              + (", ".join(f"{k.split(':', 1)[1]} {v}" for k, v in st.items()) or "no part started"))
    ruled = {(str(x["run"]), int(x["attempt"]), x["part"]) for x in RULED}
    passed, failed_ruled = set(), []
    for k, recs in by_part.items():
        if k not in plan:
            why.append(f"{k} is not in the plan")
            continue
        for r, rec in recs:
            if r["shard"] != plan[k].shard:
                why.append(f"{k} reported by shard {r['shard']}, not its own {plan[k].shard}")
            if rec["rc"] not in (0, None):
                if (str(r.get("run_id")), int(r.get("attempt") or 1), k) in ruled:
                    failed_ruled.append(f"{k} attempt {r.get('attempt')}")
                else:
                    why.append(f"{k} FAILED in attempt {r.get('attempt')} (rc {rec['rc']}, shard {r['shard']}): "
                               + (f"stopped by the {CAP_MINUTES}-minute cap ({rec['capped'][0][:150]}), for the verifier; "
                                  if rec.get("capped") else "")
                               + f"{rec['last'][:200]}; a later pass does not hide it (C-H1)")
        if any(rec["rc"] == 0 for _, rec in recs):
            passed.add(k)
    missing = sorted(set(plan) - passed - {k for k, recs in by_part.items() if any(rec["rc"] not in (0, None) for _, rec in recs)})
    if missing:
        why.append(f"{len(missing)} parts with no result (a lost runner, a timeout or a shard not run): {missing}")
    # C-H4: the step-limit runs each part really executed, by engine, from
    # its own ledger (PD_LIMIT_LEDGER), as decision.sh's summary prints them.
    print("limit runs executed (verifier V38):")
    for k in sorted(plan):
        recs = [rec for _, rec in by_part.get(k, []) if rec["rc"] == 0]
        lr = recs[-1].get("limit_runs") if recs else None
        if not recs:
            continue
        if lr:
            g = lambda e, st: lr.get(e, {}).get(st, 0)  # noqa: E731
            print(f"  {k}: interpreter {g('interpreter', 'ran')} aot {g('aot', 'ran')} "
                  f"(not run: interpreter {g('interpreter', 'not-run')} aot {g('aot', 'not-run')})"
                  + "".join(f"; {e} {c['ran']} ({c['not-run']} not run)" for e, c in sorted(lr.items())
                            if e not in ("interpreter", "aot")))
        else:
            print(f"  {k}: none recorded")
    for k in sorted(by_part):
        for r, rec in by_part[k]:
            for l in rec.get("replaced", []) + rec.get("repeat_lines", []):
                print(f"{k} attempt {r.get('attempt')}: {l}")
            for l in rec.get("print", []):
                print(l)
            if rec.get("repeats"):
                print(f"{k} attempt {r.get('attempt')}: passed after {rec['repeats']} repeats of macro_saved_outputs's check (C-F2)")
    print("limits: " + "; ".join(f"{k}: {v}" for k, v in LIMITS.items()))
    print_left_out()
    for x in failed_ruled:
        print(f"RULED FAILURE (ruled-failures.json): {x}")
    for w in why:
        print(f"FAIL: {w}")
    print(f"cover: {len(passed)} of {len(plan)} parts passed, {len(reports)} reports, commit {sorted(commits)}, "
          f"tools {sorted(tools)}: " + ("PASS" if not why else "NOT A PASS"))
    return 1 if why else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("matrix")
    sub.add_parser("table")
    r = sub.add_parser("run")
    r.add_argument("shard")
    r.add_argument("--report", required=True)
    r.add_argument("--tools", required=True, help="the tools commit (the branch head)")
    r.add_argument("--sample", action="store_true", help="a rehearsal: a few programs of each part; never a pass")
    c = sub.add_parser("cover")
    c.add_argument("reports", nargs="+")
    c.add_argument("--gti", type=lambda s: dict(x.split("=", 1) for x in s.split(",")), help="linux=SHA,macos=SHA")
    c.add_argument("--tools", help="this run's tools commit (the branch head)")
    c.add_argument("--base-gti", help="the build job's SHA-256 of main's build (macOS base)")
    a = ap.parse_args()
    return {"matrix": cmd_matrix, "table": cmd_table, "run": cmd_run, "cover": cmd_cover}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
