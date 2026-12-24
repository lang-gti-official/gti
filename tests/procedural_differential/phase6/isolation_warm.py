#!/usr/bin/env python3
"""Isolation with saved libraries (goal-combined Addenda 1 and 3).

    isolation_warm.py GTI WORKDIR

A cold compile saves a library in a private namespace. Then, with expansion
replay off so the saved library must be loaded, the worker of a long macro
is stopped by a signal, just after it has loaded the library ("start") or
while it executes ("run"):

  killed from outside (SIGKILL): the compile reports the host unavailable
    and no result; nothing in the namespace changes; the next compile loads
    the same library without compiling and is right.
  the worker dies by itself (SIGSEGV, sent by this test: to the compiler it
    is the same as a fault in library code): the compile fails with an
    error; the library record is removed; the second call finds no record,
    compiles once and is right; the third loads that. So a saved library
    whose code faults cannot fail the same way for ever: the next call gets
    newly compiled code. (If newly compiled code faults too, that is a
    compiler fault, reported on every call, and nothing is saved.)

Only the worker of this script's own compiler is signalled: its parent
process is checked."""
from __future__ import annotations

import re
import os
import signal
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import project as P  # noqa: E402

LIBRARY = """export module table;
import std.string_view;
import std.syntax;

// std::to_string is not constexpr: one digit is enough to see a change.
constexpr std::string_view digit(int value) {
  int v = value % 10;
  if (v == 0) return "0";
  if (v == 1) return "1";
  if (v == 2) return "2";
  if (v == 3) return "3";
  if (v == 4) return "4";
  if (v == 5) return "5";
  if (v == 6) return "6";
  if (v == 7) return "7";
  if (v == 8) return "8";
  return "9";
}

export #macro(proc) std::syntax::expr spin(std::syntax::tokens input) {
  auto at = std::syntax::location(input, 0u64, 1u64);
  mut int s = 0;
  for (mut int i = 0; i < 100000000; i++) { s = (s + i) % 1000; }
  return std::syntax::parse(std::syntax::literal(digit(s), at));
}
"""
MAIN = """import "library.gti";
import std.io;
int main() { std::println(spin!({})); return 0; }
"""
FILES = {"library.gti": LIBRARY, "main.gti": MAIN}
STEPS = ("--constexpr-steps", "4000000000")
RUN_DELAY = 0.1  # seconds into the execution


def signalled(pr: P.Project, when: str, sig: int) -> dict:
    p = pr.start(*STEPS, out="stopped", GTI_MACRO_DISABLE_REPLAY="1")
    lines, sent, request = [], None, None
    for line in p.stderr:
        lines.append(line)
        if m := re.match(r"macro-request request=(\d+) .*?name=\S*spin", line):
            request = m.group(1)
        m = re.match(r"macro-worker request=(\d+) pid=(\d+) parent=(\d+)", line)
        if sent is None and m and m.group(1) == request:
            pid, parent = int(m.group(2)), int(m.group(3))
            if parent != p.pid:
                sent = {"skipped": f"worker parent {parent} is not our compiler {p.pid}"}
                continue
            if when == "run":
                time.sleep(RUN_DELAY)
            try:
                os.kill(pid, sig)
                sent = {"pid": pid}
            except ProcessLookupError:
                sent = {"missed": pid}
    p.wait(timeout=600)
    return {"rc": p.returncode, "log": "".join(lines), "sent": sent}


def case(gti: Path, work: Path, when: str, sig: int) -> tuple[list[str], str]:
    problems = []

    def need(ok: bool, what: str) -> None:
        if not ok:
            problems.append(what)

    pr = P.Project(gti, work / f"iso-{when}-{int(sig)}", FILES, P.new_namespace(f"iso-{when}-{int(sig)}"))
    base = pr.compile(*STEPS, GTI_MACRO_DISABLE_CACHE="1", GTI_MACRO_DISABLE_REPLAY="1")
    cold = pr.compile(*STEPS)
    need(base.rc == 0 and cold.outcome == base.outcome, f"cold differs from caching disabled: rc {base.rc}/{cold.rc}")
    before = P.snapshot(pr.namespace)
    libs = {f for f in before if "macro-libraries" in f}
    need(len(libs) == 1, f"{len(libs)} library records, expected 1")
    k = signalled(pr, when, sig)
    after = P.snapshot(pr.namespace)
    # A missed worker (it ended first) is a failure of the test, not a pass.
    need(bool(k["sent"]) and "pid" in k["sent"], f"no worker was signalled: {k['sent']}")
    need(k["rc"] not in (0, None) and k["rc"] > 0, f"the stopped compile exited {k['rc']}")
    need("macro-library request=" not in k["log"], "the stopped compile reports a finished library run")
    name = f"signal {int(sig)} ({signal.Signals(sig).name})"
    need(name in k["log"], f"the compile does not name {name}")
    again = pr.compile(*STEPS, GTI_MACRO_DISABLE_REPLAY="1")
    third = pr.compile(*STEPS, GTI_MACRO_DISABLE_REPLAY="1")
    states = [r.library for x in (again, third) for r in x.requests.values() if r.name]
    if sig == signal.SIGKILL:
        need("macro-host-unavailable" in k["log"], "the host was not reported unavailable")
        need(after == before, "the killed compile changed the records")
        need(states == ["hit", "hit"], f"library states of the next two calls {states}, expected hit, hit")
        need(again.counts["compiled"] == 0, f"the next call compiled: {again.counts}")
    else:
        need("macro-host-unavailable" not in k["log"], "a fault was reported as host unavailable")
        need(not libs & set(after), "the library record is still there after the fault")
        need({f: v for f, v in before.items() if f not in libs} == after, "the fault changed other records")
        need(states == ["miss", "hit"], f"library states of the next two calls {states}, expected miss, hit")
        need(again.counts["compiled"] == 1, f"the second call did not compile once: {again.counts}")
    need(again.outcome == third.outcome == base.outcome, "a later call's outcome differs from caching disabled")
    return problems, f"sent {k['sent']}, rc {k['rc']}, next two calls {states}, macro compile {base.seconds:.1f}s"


def main() -> int:
    gti, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    watch, bad = P.Watch(), 0
    for sig in (signal.SIGKILL, signal.SIGSEGV):
        for when in ("start", "run"):
            try:
                problems, fact = case(gti, work, when, sig)
            except Exception as e:
                problems, fact = [f"{type(e).__name__}: {e}"], ""
            finally:
                P.retire_mine()
            bad += bool(problems)
            print("; ".join([f"{'FAIL' if problems else 'PASS'}: {signal.Signals(sig).name} at {when}: {fact}",
                             *problems]), flush=True)
    w = watch.finish()
    bad += w["default_changed"] or bool(w["not_moved"])
    print(f"isolation warm: {bad} failing")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
