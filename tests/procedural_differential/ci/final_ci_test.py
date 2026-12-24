#!/usr/bin/env python3
"""Self-test of final_ci.py's `cover` on synthetic reports (no compiler):
re-runs never hide a failure (verifier RULING C-H1), and the other cover
rules. The workflow's source job runs it before any build.

    final_ci_test.py
"""
from __future__ import annotations

import copy
import hashlib
import io
import contextlib
import sys
import tempfile
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import final_ci as F  # noqa: E402

PINS_SHA = hashlib.sha256((HERE / "pins.json").read_bytes()).hexdigest()
GTI = {"linux": "l" * 64, "macos": "m" * 64}
BASE = "b" * 64
wrong = 0


def reports(attempt=1, run="7"):
    out = {}
    for p in F.PLAN:
        r = out.setdefault(p.shard, {
            "shard": p.shard, "platform": p.platform, "commit": F.PINS["product_commit"], "gti_sha256": GTI[p.platform],
            # As the workflow sets them: CI_BASE_* in the macOS shards and covers, not in the build jobs.
            "base_commit": F.PINS["base_commit"] if p.platform == "macos" and p.group != "build" else "",
            "base_sha256": BASE if p.platform == "macos" and p.group != "build" else "", "tools": "t", "pins_sha256": PINS_SHA,
            "sample": False, "require_prefix": True, "run_id": run, "attempt": attempt, "parts": {}})
        lr = {"interpreter": {"ran": 3, "not-run": 1}, "aot": {"ran": 3, "not-run": 0}} if p.name == "gate-syntax" else None
        r["parts"][p.key] = {"rc": 0, "last": "ok", "limit_runs": lr,
                             **({"repeats": 0, "repeat_lines": ["REPEATS TOTAL 0: []"]} if p.name in F.SAVED_PARTS else {})}
    return out


def cover(rs: list[dict], ruled=None) -> tuple[int, str]:
    with tempfile.TemporaryDirectory() as d:
        files = []
        for i, r in enumerate(rs):
            f = Path(d) / f"report-{i}.json"
            f.write_text(json.dumps(r))
            files.append(str(f))
        old = F.RULED
        F.RULED = ruled or []
        a = type("A", (), {"reports": files, "gti": GTI, "tools": "t", "base_gti": BASE})()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = F.cmd_cover(a)
        F.RULED = old
        return rc, buf.getvalue()


def check(what, rc, out, want_rc, needle=None):
    global wrong
    ok = rc == want_rc and (needle is None or needle in out)
    if not ok:
        wrong += 1
        print(f"WRONG: {what}: rc {rc}, wanted {want_rc}{', missing ' + repr(needle) if needle else ''}\n"
              + "\n".join(l for l in out.splitlines() if l.startswith(("FAIL", "cover")))[:1500])


base = list(reports().values())
check("every part passed once", *cover(base), 0, ": PASS")
check("limit runs printed (C-H4)", *cover(base), 0, "macos:gate-syntax: interpreter 3 aot 3 (not run: interpreter 1 aot 0)")
check("none recorded printed (C-H4)", *cover(base), 0, "macos:gate-full-0: none recorded")
check("limits printed", *cover(base), 0, "GTI_TEST_TIME_SCALE: 3")
check("left-out list printed", *cover(base), 0, "arm64 Linux and x86-64 macOS")

# C-H1: failed in attempt 1, passed in attempt 2: NOT A PASS.
a1 = copy.deepcopy(reports(1))
a1["linux-z"]["parts"]["linux:on-lsp"].update(rc=1, last="lsp: 1 failing")
a2 = copy.deepcopy(reports(2))["linux-z"]
rs = [r for s, r in a1.items()] + [a2]
check("failed, then passed on attempt 2", *cover(rs), 1, "linux:on-lsp FAILED in attempt 1")
# ... unless the verifier ruled on exactly that failure.
check("the same with a ruling", *cover(rs, [{"run": "7", "attempt": 1, "part": "linux:on-lsp", "ruling": "x"}]), 0, "RULED FAILURE")
check("a ruling of another attempt does not count",
      *cover(rs, [{"run": "7", "attempt": 2, "part": "linux:on-lsp", "ruling": "x"}]), 1, "FAILED in attempt 1")

# C-H1: never reported in attempt 1 (lost runner, or cut mid-part), passed in attempt 2: counts.
b1 = copy.deepcopy(reports(1))
b1["macos-t"]["parts"] = {}  # lost before any part
b1["linux-h"]["parts"]["linux:on-parity"].update(rc=None, last="started, never finished")  # cut
b2 = copy.deepcopy(reports(2))
rs = list(b1.values()) + [b2["macos-t"], b2["linux-h"]]
check("missing, then passed on attempt 2", *cover(rs), 0, ": PASS")
check("missing and never re-run", *cover(list(b1.values())), 1, "parts with no result")

# Other rules.
c = copy.deepcopy(reports())
c["linux-a"]["gti_sha256"] = "x"
check("a second compiler", *cover(list(c.values())), 1, "linux: 2 compilers")
c = copy.deepcopy(reports())
c["macos-u0"]["base_sha256"] = "y"
check("another base compiler (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
# C-H6's one exception (verifier 2026-12-24 21:59, e): the macos-build report.
c = copy.deepcopy(reports())
assert (c["macos-build"]["base_commit"], c["macos-build"]["base_sha256"]) == ("", "")
check("macos-build with no base, as its job runs (C-H6)", *cover(list(c.values())), 0, ": PASS")
c["macos-build"].update(base_commit=F.PINS["base_commit"], base_sha256=BASE)
check("macos-build with the pinned base (C-H6)", *cover(list(c.values())), 0, ": PASS")
for bad in ((F.PINS["base_commit"], "y"), ("0" * 40, BASE), (F.PINS["base_commit"], ""), ("", BASE)):
    c["macos-build"].update(base_commit=bad[0], base_sha256=bad[1])
    check(f"macos-build with base {bad} (C-H6)", *cover(list(c.values())), 1, "macos-build: the base")
c = copy.deepcopy(reports())
c["macos-u0"].update(base_commit="", base_sha256="")
check("a macOS shard with no base (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
c = copy.deepcopy(reports())
c["macos-cover"].update(base_commit=F.PINS["base_commit"], base_sha256="")
check("a macOS cover with an empty base SHA-256 (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
for who, bad in (("macos-cover", ("0" * 40, BASE)), ("macos-cover", (F.PINS["base_commit"], "y")),
                 ("macos-u0", ("0" * 40, BASE))):
    c = copy.deepcopy(reports())
    c[who].update(base_commit=bad[0], base_sha256=bad[1])
    check(f"{who} with the wrong base {bad} (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
c = copy.deepcopy(reports())
c["macos-build"]["parts"]["macos:gate-full-0"] = c["macos-u0"]["parts"].get("macos:gate-full-0") or {"rc": 0, "last": "ok"}
check("a macos-build report with another part is not exempt (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
c = copy.deepcopy(reports())
del c["macos-build"]["parts"][next(iter(c["macos-build"]["parts"]))]
check("a macos-build report missing its part is not exempt (C-H6)", *cover(list(c.values())), 1, "macos: the base compilers")
c = copy.deepcopy(reports())
c["linux-build"].update(base_commit="x", base_sha256="y")
check("a linux report's base is not C-H6's (C-H6)", 0 if "base compilers" not in cover(list(c.values()))[1] else 1, "", 0)
# (d) No build-group part reads main's build: the tool refuses such a plan, and
# each part's base flag agrees with its code.
import inspect  # noqa: E402
import types as _t  # noqa: E402
check("base_plan_errors passes the plan", len(F.base_plan_errors(F.PLAN)), "", 0)
check("base_plan_errors refuses a build part that reads main's build",
      0 if F.base_plan_errors([F.Part("x", "macos", "macos-build", 1, 1, None, "build", True)]) else 1, "", 0)
for _p in F.PLAN:
    _src = inspect.getsource(_p.run)
    _reads = any(w in _src for w in ("ctx.gi", "ctx.base", "CI_BASE"))
    check(f"{_p.key}: base={_p.base} but its code {'reads' if _reads else 'does not read'} main's build",
          0 if _reads == _p.base else 1, "", 0)
c = copy.deepcopy(reports())
c["linux-a"]["sample"] = True
check("a rehearsal report", *cover(list(c.values())), 1, "is a rehearsal")
c = copy.deepcopy(reports())
c["linux-b"]["parts"]["linux:on-refusals"] = {"rc": 0, "last": ""}
check("a part in another shard", *cover(list(c.values())), 1, "reported by shard linux-b")
c = copy.deepcopy(reports())
c["linux-a"]["run_id"] = "8"
check("reports of two runs", *cover(list(c.values())), 1, "more than one run")
check("two reports of one attempt", *cover(base + [copy.deepcopy(reports())["linux-a"]]), 1, "two reports of shard linux-a")

# Verifier 2026-12-24 (1): a command the cap stops is a REPORTED FAILURE
# (exit 124, a CAPPED line), never "never reported"; a re-run does not heal it.
import os, stat, subprocess, time, types  # noqa: E401,E402
with tempfile.TemporaryDirectory() as d:
    ctx = types.SimpleNamespace(out=Path(d), env=dict(os.environ))
    old, F.CAP_MINUTES = F.CAP_MINUTES, 0.01  # 0.6 s
    try:
        rc = F.sh(ctx, "p", ["sleep", "30"])
    finally:
        F.CAP_MINUTES = old
    log = (Path(d) / "p.log").read_text()
    check(f"the cap stops a command: rc {rc}", 0 if rc == 124 and "CAPPED: stopped" in log else 1, "", 0)
    part = types.SimpleNamespace(name="p", group="part", key="linux:p")
    (Path(d) / "led").write_text("")
    rec = F.part_record(ctx, part, rc, time.time() - 1, Path(d) / "led")
    check(f"the capped part is a failure with its CAPPED line: {rec}", 0 if rec["rc"] == 124 and rec["capped"] else 1, "", 0)
c1 = copy.deepcopy(reports(1))
c1["linux-x"]["parts"]["linux:on-phase5-corpus"].update(rc=124, last="x", capped=["CAPPED: stopped after 165.0 min (limit 165): y"])
rs = list(c1.values()) + [copy.deepcopy(reports(2))["linux-x"]]
check("capped, then passed on attempt 2", *cover(rs), 1, "stopped by the 165-minute cap")
check("capped alone", *cover(list(c1.values())), 1, "FAILED rc 124 CAPPED")

# A transcript's own gti-test timeout is a failure of gti_test (phase5_tests,
# parity): a stub gti-test that lists one test and reports it TIMEOUT.
sys.path.insert(0, str(HERE.parent / "phase6"))
import phase5_tests as T  # noqa: E402
with tempfile.TemporaryDirectory() as d:
    (Path(d) / "bin").mkdir()
    stub = Path(d) / "bin/gti-test"
    stub.write_text("#!/bin/sh\nfor a; do [ \"$a\" = --list ] && { echo tests/x/test.transcript; exit 0; }; done\n"
                    "while [ $# -gt 0 ]; do [ \"$1\" = --json ] && printf '%s\\n' "
                    "'{\"path\":\"tests/x/test.transcript\",\"mode\":\"project\",\"status\":\"TIMEOUT\",\"cpu\":60}' > \"$2\"; shift; done\nexit 1\n")
    stub.chmod(stub.stat().st_mode | stat.S_IEXEC)
    with contextlib.redirect_stdout(io.StringIO()):
        why = T.gti_test(Path(d), Path(d), ["x"], Path(d), 1, "t")
    check(f"a transcript's timeout fails: {why}", 0 if any("TIMEOUT" in w for w in why) else 1, "", 0)

# Verifier 2026-12-24 (2): a part that ran a macro_saved_outputs transcript
# fails without exactly one REPEATS TOTAL line, whatever part it is.
with tempfile.TemporaryDirectory() as d:
    ctx = types.SimpleNamespace(out=Path(d), env={})
    part = types.SimpleNamespace(name="on-lsp", group="part", key="linux:on-lsp")
    (Path(d) / "led").write_text("")
    (Path(d) / "on-lsp").mkdir()
    (Path(d) / "on-lsp/run.jsonl").write_text(json.dumps({"path": "tests/slow/project/macro_saved_outputs_project/test.transcript",
                                                          "status": "PASS"}) + "\n")
    (Path(d) / "on-lsp.log").write_text("ok\n")
    rec = F.part_record(ctx, part, 0, time.time() - 5, Path(d) / "led")
    check(f"family run, no REPEATS TOTAL: {rec['rc']} {rec['family']}", 0 if rec["rc"] == 1 and rec["family"] else 1, "", 0)
    (Path(d) / "on-lsp.log").write_text("REPEATS TOTAL 4: [a]\n")
    rec = F.part_record(ctx, part, 0, time.time() - 5, Path(d) / "led")
    check(f"family run with REPEATS TOTAL: {rec['rc']}", 0 if rec["rc"] == 0 and rec["repeats"] == 4 else 1, "", 0)
    for n in ("macro_saved_outputs", "macro_saved_outputs_clean"):
        check(f"FAMILY matches tests/project/{n}", 0 if F.FAMILY.match(f"tests/project/{n}/test.transcript") else 1, "", 0)
    for n in ("macro_saved_outputs", "macro_saved_outputs_project", "macro_saved_outputs_stores", "macro_saved_outputs_resident",
              "macro_saved_outputs_resident_builds", "macro_saved_outputs_resident_records", "macro_saved_outputs_resident_seeded"):
        check(f"FAMILY matches tests/slow/project/{n}", 0 if F.FAMILY.match(f"tests/slow/project/{n}/test.transcript") else 1, "", 0)
    check("FAMILY skips another test", 0 if not F.FAMILY.match("tests/project/macro_saved_failure_sites/test.transcript") else 1, "", 0)

for part, rows in F.HEADROOM.items():
    for what, cpu, limit, scale, _ in rows:
        check(f"headroom {part} {what}: {limit * float(scale) / cpu:.1f}x", 0 if limit * float(scale) / cpu >= F.HEADROOM_NEEDED else 1, "", 0)

# C-H8: the EXCUSED lists need the log of every shard (full 2, depthfull 8, p38).
with tempfile.TemporaryDirectory() as d:
    import types
    ctx = types.SimpleNamespace(out=Path(d))
    names = ([f"gate-full-{i}.log" for i in range(F.NATIVE_SHARDS["full"])]
             + [f"on-depthfull-{i}.log" for i in range(F.DEPTHS)] + ["p38.run2.log"])
    for n in names:
        (Path(d) / n).write_text("x: EXCUSED: a\n" if n.startswith("gate-full-0") else
                                 "EXCUSED at 3\n" if n == "on-depthfull-7.log" else "")
    got = F.excused_lists(ctx)
    check(f"C-H8: every log: {got}", 0 if got[0] == "summary: EXCUSED in full: 1"
          and "summary: EXCUSED in depthfull: 1" in got and "summary: EXCUSED in p38: 0" in got else 1, "", 0)
    for gone in ("gate-full-1.log", "on-depthfull-3.log", "p38.run2.log"):
        (Path(d) / gone).rename(Path(d) / (gone + ".x"))
        try:
            F.excused_lists(ctx)
            check(f"C-H8: no {gone} gave a list", 1, "", 0)
        except FileNotFoundError as e:
            check(f"C-H8: {e}", 0 if gone in str(e) else 1, "", 0)
        (Path(d) / (gone + ".x")).rename(Path(d) / gone)

# C-H5 at the workflow's depth (run 51574381700 attempt 1): a product checkout
# made as actions/checkout makes it (init, fetch --depth N of one commit,
# checkout) has no parent at depth 1, so preflight stops on git's error; at
# depth 2 the parent is read and must equal the pin.
import subprocess as sp  # noqa: E402
with tempfile.TemporaryDirectory() as d:
    def g(repo, *a):
        return sp.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t", *a],
                      capture_output=True, text=True, check=True).stdout.strip()
    src = Path(d) / "src"
    src.mkdir()
    g(src, "init", "-q")
    g(src, "commit", "-q", "--allow-empty", "-m", "base")
    g(src, "commit", "-q", "--allow-empty", "-m", "product")
    base_c, prod_c = g(src, "rev-parse", "HEAD^1"), g(src, "rev-parse", "HEAD")
    saved = dict(F.PINS)

    def parent_lines(depth, pin):
        tree = Path(d) / f"depth{depth}"
        if not tree.exists():
            tree.mkdir()
            g(tree, "init", "-q")
            g(tree, "remote", "add", "origin", src.as_uri())
            g(tree, "-c", "protocol.version=2", "fetch", "--no-tags", "--prune", "--no-recurse-submodules",
              f"--depth={depth}", "origin", prod_c)
            g(tree, "checkout", "-q", "--force", prod_c)
        F.PINS.update(product_commit=prod_c, base_commit=pin)
        try:
            return F.first_parent_check(tree, prod_c)
        finally:
            F.PINS.clear(); F.PINS.update(saved)

    got = parent_lines(1, base_c)
    check(f"C-H5 depth 1: {got}", 0 if len(got) == 1 and "cannot be read from git" in got[0]
          and f"{prod_c}^1 is not the pinned" not in got[0] else 1, "", 0)
    got = parent_lines(2, base_c)
    check(f"C-H5 depth 2 with the right pin: {got}", 0 if not got else 1, "", 0)
    got = parent_lines(2, "0" * 40)
    check(f"C-H5 depth 2 with a wrong pin: {got}", 0 if len(got) == 1 and base_c in got[0] else 1, "", 0)
# Every product checkout of the workflow brings the parent: fetch-depth 2
# (fetch-depth 0, the whole history, in the source job).
_wf = next(p for p in (HERE / "rfc0020-final-validation.yml",
                       HERE.parents[2] / ".github/workflows/rfc0020-final-validation.yml") if p.is_file()).read_text()
for _blk in _wf.split("uses: actions/checkout@")[1:]:
    _blk = _blk.split("\n      - ")[0]
    if "path: src" in _blk or "path: product" in _blk or "fetch-depth: 0" in _blk:
        check(f"a product checkout without its parent: {_blk.strip()[:160]}",
              0 if "fetch-depth: 2" in _blk or "fetch-depth: 0" in _blk else 1, "", 0)
check("not 4 product checkouts (source, build, shards, covers)",
      0 if sum(("path: src" in b or "path: product" in b or "fetch-depth: 0" in b)
               for b in _wf.split("uses: actions/checkout@")[1:]) == 4 else 1, "", 0)

longest = max((sum(p.est for p in ps) * F.HOSTED_FACTOR, n) for n, ps in F.shards().items() if ps[0].group == "part")
check(f"the longest shard {longest[1]} is about {longest[0]:.0f} hosted min, too near the {F.SHARD_TIMEOUT} min timeout",
      0 if longest[0] <= 0.8 * F.SHARD_TIMEOUT else 1, "", 0)
# The tools commit keeps the workflow in ci/; the exported branch in .github/workflows/.
wf = next(p for p in (HERE / "rfc0020-final-validation.yml",
                      HERE.parents[2] / ".github/workflows/rfc0020-final-validation.yml") if p.is_file()).read_text()
check("SHARD_TIMEOUT is not the shard job's timeout-minutes", 0 if f"timeout-minutes: {F.SHARD_TIMEOUT}" in wf else 1, "", 0)
print(f"final_ci_test: {'all right' if not wrong else f'{wrong} wrong'}")
sys.exit(1 if wrong else 0)
