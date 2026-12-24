#!/usr/bin/env python3
"""RFC 0020 Phase 5 (resident libraries) as counted cases, B's own (phase5/tools-B.md section 3).

    resident.py GTI WORKDIR [--cases 1,2,...] [--json OUT]

Each case compiles a small user-defined fixture (table.py's library: the
producers shift, ident and theme) in fresh compiler processes and checks the
counts the trace reports (p6trace: compiled, loaded, resident, executed,
evicted, workers_started, retries) against phase5/design-L.md. Every native
compile is also compared with the interpreter: compile rc, user diagnostics,
the program's exit code and output, and every macro execution's steps,
failure and position in order. Exit 1 if any case fails.

Cases (design-L.md section 7 and the RFC's Phase 5 exit, lines 490-503):
 1 compile once      one producer, 5 distinct inputs, caching off: compiled 1, loaded 1, resident 4, executed 5,
                     one worker; with GTI_MACRO_RESIDENT=off: 5/5/0/5
 2 two workers       GTI_MACRO_RESIDENT_WORKERS=2: still one compilation; loads + resident hits = executions
 3 fresh state       inputs repeated and permuted in one compile: every execution equals the interpreter's
 4 expansion hit     a valid expansion hit starts no worker and executes no macro
 5 validation mode   GTI_MACRO_RESIDENT=compare with --no-cache: the first request compiles and loads, every
                     result equals the interpreter
 6 eviction          GTI_MACRO_RESIDENT_LIBRARIES=1: three producers alternating are each compiled and loaded
                     again (6/6/0) with evictions counted; the same producer three times in a row shares
 7 worker death      GTI_TEST_PROCEDURAL_RESIDENT_KILL=2:between and 2:reply (needs GTI_COMPILER_VALIDATION=1):
                     a death and a fresh worker counted, every result equals the interpreter
 8 caching off       no persistent reads or writes while resident code is shared (the namespace stays absent)
 9 gti_lsp           starts no worker: no child process, no resident or library trace
10 no orphans        SIGKILL the compiler while it has children: none remains after 2 s

Every counted case also requires zero resident retries (D-4), the per-process summary line to equal
the per-request lines, and runs with GTI_MACRO_RESIDENT_IDLE=0 (D-8). Trace names are L's, as
committed in codex/phase5-resident (ff62bd193, in the tied commit 8454f0e81). D-1 (two images, one
fd number, one entry symbol) is L's unit case procedural_resident, run by exact name by
phase5_tests.py in final.py, not here."""
from __future__ import annotations

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import project as P  # noqa: E402
import table  # noqa: E402

T = P.T
OFF = {"GTI_MACRO_DISABLE_CACHE": "1", "GTI_MACRO_DISABLE_REPLAY": "1"}  # caching off, single-file compile


def main_with(*calls: str) -> str:
    return 'import "library.gti";\nimport std.io;\nint main() {\n' + "".join(
        f"  std::println({c});\n" for c in calls) + "  return 0;\n}\n"


FIVE = [f"shift!({{{' '.join('abcde'[:n])}}})" for n in range(1, 6)]  # one producer, five token counts
MIXED = ["shift!({a b})", "shift!({a})", "shift!({a b})", "shift!({a b c d})", "shift!({a})", "shift!({a b})"]
ALTERNATE = ["shift!({a})", "ident!({1 + 1})", "theme!({})"] * 2
ROW = ["shift!({a})", "shift!({a b})", "shift!({a b c})"]


class Case:
    def __init__(self, n: int, title: str):
        self.n, self.title, self.problems, self.facts = n, title, [], []

    def need(self, ok: bool, what: str) -> None:
        if not ok:
            self.problems.append(what)

    def fact(self, what: str) -> None:
        self.facts.append(what)


def fresh(a, label: str, calls: list[str], project: bool = False) -> P.Project:
    """project: a gti.toml package, built with gti build (--no-cache belongs to gti build)."""
    files = {"library.gti": table.LIBRARY, "main.gti": main_with(*calls), "theme.txt": "red"}
    if project:
        files["gti.toml"] = table.MANIFEST
    pr = P.Project(a.gti, a.work / label, files, P.new_namespace(label))
    pr.must_build = True
    return pr


def runs(log: str) -> list[str]:
    """Each macro execution without its engine: steps, failure and position."""
    return [re.sub(r"\bengine=\S+\s*", "", e) for e in T.executions(log)]


def same_as_interpreter(c: Case, pr: P.Project, r: P.Result, label: str) -> None:
    ref = pr.compile(GTI_MACRO_ENGINE="interpreter", **OFF)
    c.need(r.outcome == ref.outcome, f"{label}: outcome {r.outcome} differs from the interpreter's {ref.outcome}")
    c.need(runs(r.log) == runs(ref.log) and runs(r.log),
           f"{label}: executions {runs(r.log)[:3]} differ from the interpreter's {runs(ref.log)[:3]}")


def counted(c: Case, r: P.Result, label: str, **want: int) -> dict:
    k = r.counts
    c.need(T.resident(r.log), f"{label}: the compiler prints no resident counts (not a Phase 5 build)")
    for name, n in want.items():
        c.need(k[name] == n, f"{label}: {name} {k[name]}, not {n}")
    c.need(not T.resident_order(r.log), f"{label}: {T.resident_order(r.log)[:3]}")
    # D-4 (verifier, adopted): a retry that succeeds is itself a defect; a counted run has none.
    c.need(k["retries"] == 0, f"{label}: {k['retries']} resident retries")
    c.need(not T.summary_agrees(r.log), f"{label}: {T.summary_agrees(r.log)[:3]}")
    c.fact(f"{label}: " + " ".join(f"{x}={k[x]}" for x in ("compiled", "loaded", "resident", "executed", "evicted",
                                                           "workers_started", "retries")))
    return k


def absent(c: Case, pr: P.Project, label: str) -> None:
    c.need(not any(x.exists() for x in P.roots(pr.namespace)), f"{label}: caching off wrote persistent records")


def case1(a, c: Case) -> None:
    pr = fresh(a, "c1", FIVE)
    r = pr.compile(**OFF)
    counted(c, r, "on", compiled=1, loaded=1, resident=4, executed=5, workers_started=1, evicted=0)
    absent(c, pr, "on")
    same_as_interpreter(c, pr, r, "on")
    off = pr.compile(GTI_MACRO_RESIDENT="off", **OFF)
    k = off.counts
    c.need((k["compiled"], k["loaded"], k["resident"], k["executed"]) == (5, 5, 0, 5),
           f"off: {k['compiled']}/{k['loaded']}/{k['resident']}/{k['executed']}, not 5/5/0/5")
    c.need(off.outcome == r.outcome and runs(off.log) == runs(r.log), "off: results differ from resident")


def case2(a, c: Case) -> None:
    pr = fresh(a, "c2", FIVE)
    r = pr.compile(GTI_MACRO_RESIDENT_WORKERS="2", **OFF)
    k = counted(c, r, "two workers", compiled=1, executed=5)
    c.need(k["loaded"] + k["resident"] == 5 and 1 <= k["workers_started"] <= 2, f"two workers: {k}")
    same_as_interpreter(c, pr, r, "two workers")


def case3(a, c: Case) -> None:
    pr = fresh(a, "c3", MIXED)
    r = pr.compile(**OFF)
    counted(c, r, "repeated", compiled=1, loaded=1, resident=5, executed=6)
    same_as_interpreter(c, pr, r, "repeated")


def case4(a, c: Case) -> None:
    pr = fresh(a, "c4", FIVE)
    first = pr.compile(GTI_MACRO_DISABLE_REPLAY=None)
    hit = pr.compile(GTI_MACRO_DISABLE_REPLAY=None)
    k = hit.counts
    c.fact(f"hit: replayed={k['replayed']} of {k['requests']}, executed={k['executed']}, workers_started={k['workers_started']}")
    c.need(k["requests"] > 0 and k["replayed"] == k["requests"], f"not every request was an expansion hit: {k}")
    c.need(k["executed"] == k["loaded"] == k["resident"] == k["workers_started"] == 0, f"an expansion hit did work: {k}")
    c.need("macro-resident worker" not in hit.log, "an expansion hit started a worker")
    c.need(hit.outcome == first.outcome, "the hit's outcome differs")


def case5(a, c: Case) -> None:
    pr = fresh(a, "c5", MIXED, project=True)
    r = pr.compile("--no-cache", GTI_MACRO_RESIDENT="compare", GTI_MACRO_DISABLE_REPLAY="1")
    c.need(r.rc == 0, f"compare mode failed: rc {r.rc} {T.diagnostics(r.log)[:3]}")
    reqs = [q for q in r.requests.values() if q.executions]
    c.need(bool(reqs) and reqs[0].compilations == 1 and reqs[0].loads == 1,
           f"validation mode did not start empty: first request {reqs[:1]}")
    counted(c, r, "compare")
    absent(c, pr, "compare")
    same_as_interpreter(c, pr, r, "compare")


def case6(a, c: Case) -> None:
    pr = fresh(a, "c6", ALTERNATE)
    r = pr.compile(GTI_MACRO_RESIDENT_LIBRARIES="1", **OFF)
    k = counted(c, r, "alternating", compiled=6, loaded=6, resident=0, executed=6)
    c.need(k["evicted"] > 0 and k["evict_lines"] > 0, f"alternating: no eviction counted: {k}")
    same_as_interpreter(c, pr, r, "alternating")
    pr = fresh(a, "c6-row", ROW + ["ident!({1 + 1})"])
    r = pr.compile(GTI_MACRO_RESIDENT_LIBRARIES="1", **OFF)
    counted(c, r, "in a row", compiled=2, loaded=2, resident=2, executed=4)
    same_as_interpreter(c, pr, r, "in a row")


def case7(a, c: Case) -> None:
    """GTI_TEST_PROCEDURAL_RESIDENT_KILL=<n>[:reply|query|between], read only under
    GTI_COMPILER_VALIDATION: a kill there is retried and counted (not a defect, unlike D-4's real retry)."""
    if os.environ.get("GTI_COMPILER_VALIDATION") != "1":
        c.need(False, "needs GTI_COMPILER_VALIDATION=1 (the kill hook is validation-only)")
        return
    for when in ("between", "reply"):
        pr = fresh(a, f"c7-{when}", FIVE)
        r = pr.compile(GTI_TEST_PROCEDURAL_RESIDENT_KILL=f"2:{when}", **OFF)
        s = T.summary(r.log)
        reqs = r.requests.values()
        c.fact(f"{when}: worker_deaths={s.get('worker_deaths')} workers_started={s.get('workers_started')} "
               f"retries={s.get('retries')}")
        c.need(s.get("worker_deaths", 0) >= 1, f"{when}: no worker death counted")
        c.need(s.get("workers_started", 0) >= 2, f"{when}: no fresh worker started after the kill")
        c.need(sum(q.retries for q in reqs) == sum(q.retry_lines for q in reqs),
               f"{when}: retries on macro-library lines differ from macro-resident retry lines")
        c.need(not T.summary_agrees(r.log), f"{when}: {T.summary_agrees(r.log)[:3]}")
        c.need(not T.resident_order(r.log), f"{when}: {T.resident_order(r.log)[:3]}")
        same_as_interpreter(c, pr, r, f"after a kill ({when})")


def case8(a, c: Case) -> None:
    for label, args, env in (("env", (), OFF), ("flag", ("--no-cache",), {"GTI_MACRO_DISABLE_REPLAY": "1"})):
        pr = fresh(a, f"c8-{label}", FIVE, project=bool(args))
        r = pr.compile(*args, **env)
        counted(c, r, label, compiled=1, resident=4)
        absent(c, pr, label)


def frame(body: dict) -> bytes:
    data = json.dumps(body).encode()
    return f"Content-Length: {len(data)}\r\n\r\n".encode() + data


def children(pid: int) -> list[int]:
    p = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True, text=True)
    return [int(x) for x in p.stdout.split()]


def case9(a, c: Case) -> None:
    lsp = a.gti.with_name("gti_lsp")
    if not lsp.exists():
        c.need(False, f"no gti_lsp next to {a.gti}")
        return
    pr = fresh(a, "c9", FIVE)
    uri = (pr.where / "main.gti").as_uri()
    err = (pr.where / "lsp.err").open("w")
    p = subprocess.Popen([str(lsp)], cwd=pr.where, env=pr.env(GTI_MACRO_DISABLE_REPLAY="1"),
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err)
    seen: set[int] = set()
    try:
        for msg in ({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"processId": os.getpid(), "rootUri": pr.where.as_uri(), "capabilities": {}}},
                    {"jsonrpc": "2.0", "method": "initialized", "params": {}},
                    {"jsonrpc": "2.0", "method": "textDocument/didOpen",
                     "params": {"textDocument": {"uri": uri, "languageId": "gti", "version": 1,
                                                 "text": pr.read("main.gti")}}}):
            p.stdin.write(frame(msg))
        p.stdin.flush()
        end = time.monotonic() + 20
        while time.monotonic() < end:  # analysis runs meanwhile; any child it starts is seen here
            seen.update(children(p.pid))
            time.sleep(0.05)
        p.stdin.write(frame({"jsonrpc": "2.0", "id": 2, "method": "shutdown"}))
        p.stdin.write(frame({"jsonrpc": "2.0", "method": "exit"}))
        p.stdin.flush()
        p.wait(timeout=20)
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
        err.close()
    log = (pr.where / "lsp.err").read_text(errors="replace")
    c.fact(f"children seen: {len(seen)}; trace lines: {len(re.findall(r'^macro-', log, re.M))}")
    c.need(not seen, f"gti_lsp started child processes: {sorted(seen)}")
    c.need(not re.search(r"^macro-(resident|library) ", log, re.M), "gti_lsp used the worker engine")


def case10(a, c: Case) -> None:
    pr = fresh(a, "c10", ALTERNATE * 4)
    p = subprocess.Popen(pr.command(), cwd=pr.where, env=pr.env(**OFF), stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    kids: list[int] = []
    end = time.monotonic() + 60
    while p.poll() is None and time.monotonic() < end and not kids:
        kids = children(p.pid)
        time.sleep(0.01)
    if not kids:
        p.kill()
        p.wait()
        c.need(False, "the compiler finished or timed out before any child was seen")
        return
    for k in list(kids):  # grandchildren too (a linker's own children)
        kids += children(k)
    os.kill(p.pid, signal.SIGKILL)
    p.wait()
    time.sleep(2.5)
    alive = [k for k in kids if subprocess.run(["kill", "-0", str(k)], capture_output=True).returncode == 0]
    c.fact(f"children when killed: {len(kids)}; alive after 2.5 s: {len(alive)}")
    c.need(not alive, f"orphans left: {alive}")


CASES = {1: ("compile once", case1), 2: ("two workers", case2), 3: ("fresh state", case3),
         4: ("expansion hit", case4), 5: ("validation mode", case5), 6: ("eviction", case6),
         7: ("worker death", case7), 8: ("caching off", case8), 9: ("gti_lsp", case9), 10: ("no orphans", case10)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("gti", type=Path)
    ap.add_argument("work", type=Path)
    ap.add_argument("--cases", default=",".join(map(str, CASES)))
    ap.add_argument("--json", type=Path)
    a = ap.parse_args()
    # D-8 (adopted): idle exits must not change counts; L's fixed setting for counted cases.
    os.environ["GTI_MACRO_RESIDENT_IDLE"] = "0"
    a.gti, a.work = a.gti.resolve(), a.work.resolve()
    a.work.mkdir(parents=True, exist_ok=True)
    P.guard(256 << 20)
    watch = P.Watch()
    report, bad = {}, 0
    for n in [int(x) for x in a.cases.split(",") if x]:
        title, fn = CASES[n]
        c = Case(n, title)
        try:
            fn(a, c)
        except Exception as e:  # a crash is a failure, with its reason
            c.problems.append(f"{type(e).__name__}: {e}")
        finally:
            P.retire_mine()
        ok = not c.problems
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'}: case {n} {title}: " + "; ".join(c.facts + c.problems))
        report[n] = {"title": title, "pass": ok, "facts": c.facts, "problems": c.problems}
    w = watch.finish()
    bad += w["default_changed"] or bool(w["not_moved"])
    if a.json:
        a.json.write_text(json.dumps({"cases": report, "gti_sha256": P.sha(a.gti), "platform": sys.platform,
                                      "compiler_validation": os.environ.get("GTI_COMPILER_VALIDATION"), **w}, indent=1))
    print(f"phase 5 resident: {len(report)} cases, {bad} failing")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
