#!/usr/bin/env python3
"""The verifier's v68: a macro whose library is ill-formed, called from 20
places (RFC 0020 Phase 6, findings G31-1 and G31-2).

    callsites.py GTI OUT --set v68_callsite.py

The set is named by sha256 in refusals.json (call_places). It compiles its
120 programs itself, storage off, on both engines, and leaves what each
printed; this judges that. In every program both engines must fail, on the
engine asked for, with the same messages. One difference is ruled (gc_opt
under G3): the interpreter also says that the macro "requires the verified
MIR execution profile", with two notes. It is accepted in the gc_opt library
only and in exactly that text; everything else must still be equal, and it
must appear in all 20 gc_opt programs.

In the 20 programs of the value_or library an error in the library stops the
build before the macro call, on both engines: neither makes a request. They
are STOPPED, by name, and must stay so. Every other program must run the
macro on both engines, and none may fail to parse. Where the two take other
steps the program is listed, not judged. Exit 1 on any failure."""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import artifacts as A  # noqa: E402
import native_texts as NT  # noqa: E402
import project as P  # noqa: E402

LIBRARIES = {"value_or", "gc_opt", "assign", "undeclared", "other_fn", "callee"}
STOPPED = {"value_or"}  # libraries whose own error comes before the call
PROGRAMS = 120
OWN = re.compile(r"\S*main\.gti:\d+:\d+: error\[GTI-S2124\]: This constexpr call requires the verified MIR execution profile\. "
                 r"This operation is outside the procedural constant-execution profile\.")
NOTES = (r"\S*library\.gti:\d+:\d+: note: The procedural macro is declared here\.",
         r"\S*library\.gti:\d+:\d+: note: Evaluation stopped here\.")


def printed(log: str) -> list[str]:
    return [re.sub(r" \(\d+\.\d+s\)", "", l) for l in A.messages(log)]


def without_own(lines: list[str]) -> tuple[list[str], int]:
    """Without the interpreter's own error, its two notes and the source each
    of the three shows; and how many there were."""
    left, taken, i = [], 0, 0
    while i < len(lines):
        if not OWN.fullmatch(lines[i]):
            left.append(lines[i])
            i += 1
            continue
        i += 1
        for note in (None, *NOTES):
            if note:
                if i >= len(lines) or not re.fullmatch(note, lines[i]):
                    return lines, 0
                i += 1
            while i < len(lines) and re.match(r"\s*\d* \|", lines[i]):
                i += 1
        taken += 1
    return left, taken


def judge(name: str, interpreter: str, native: str) -> tuple[str, list[str]]:
    """(same, ruled, stopped or block; why) from what both printed."""
    library = name.split(".")[0]
    a, b, why = printed(interpreter), printed(native), []
    for log, engine in ((interpreter, "interpreter"), (native, "aot")):
        if set(re.findall(r"(?m)^macro-(?:request|execution) .*?\bengine=(\w+)", log)) - {engine}:
            why.append(f"{engine}: another engine ran")
        if not any(": error[" in l for l in printed(log)):
            why.append(f"{engine}: no error")
        shown = "\n".join(printed(log))
        if re.search(r"internal compiler|invalid procedural", shown, re.I) or NT.ANY.search(shown):
            why.append(f"{engine}: a refusal or an internal error is shown")
        if "error[GTI-P" in log:
            why.append(f"{engine}: it does not parse")
        ran = "macro-execution " in log
        if ran == (library in STOPPED):
            why.append(f"{engine}: the macro ran" if ran else f"{engine}: the macro did not run")
    ruled = 0
    if a != b and library == "gc_opt":
        a, ruled = without_own(a)
    if a != b:
        why.append(f"messages: {A.unlike(b, a)}")
    if library == "gc_opt" and not ruled and not why:
        why.append("the ruled difference is gone: remove its rule")
    return "block" if why else "stopped" if library in STOPPED else "ruled" if ruled else "same", why


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("gti", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--set", type=Path, required=True)
    ap.add_argument("--only", nargs="*", default=[], help="libraries")
    a = ap.parse_args()
    named = json.loads(Path(__file__).with_name("refusals.json").read_text())["call_places"]
    if {a.set.name: P.sha(a.set)} != named:
        print(f"BLOCK: not the named set: {a.set}")
        return 2
    out = a.out.resolve()
    out.mkdir(parents=True)
    watch = P.Watch()
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_") or k == "GTI_COMPILER_VALIDATION"}
    p = subprocess.run([sys.executable, str(a.set.resolve()), str(a.gti.resolve()), str(out / "w"), *a.only], env=env,
                       capture_output=True, text=True)
    (out / "set.log").write_text(p.stdout + p.stderr)
    report = {}
    for d in sorted((out / "w").iterdir()):
        logs = [(d / f"{e}.err").read_text() for e in ("interpreter", "aot")]
        verdict, why = judge(d.name, *logs)
        rc = re.search(rf"(?m)^\w+ {re.escape(d.name)} rc (-?\d+) (-?\d+) ", p.stdout)
        if not rc or rc[1] != rc[2] or rc[1] == "0":
            verdict, why = "block", [*why, f"exit codes: {rc and rc.groups()}"]
        report[d.name] = {"verdict": verdict, "why": why}
        steps = [re.findall(r"(?m)^macro-execution .*?(steps=\d+)", l) for l in logs]
        if steps[0] != steps[1] and verdict != "ruled":  # the ruled refusal comes before native's first step
            report[d.name]["steps"] = steps
            print(f"STEPS {d.name}: interpreter {steps[0]} native {steps[1]}")
    counts = {}
    for n, r in report.items():
        counts[r["verdict"]] = counts.get(r["verdict"], 0) + 1
        if r["why"]:
            print(f"BLOCK {n}: {'; '.join(r['why'])[:700]}")
    want = PROGRAMS // len(LIBRARIES) * len(a.only or LIBRARIES)
    w = watch.finish()
    bad = counts.get("block", 0) + (len(report) != want or p.returncode != 0) + bool(w["default_changed"] or w["not_moved"])
    (out / "report.json").write_text(json.dumps({"gti_sha256": P.sha(a.gti), "counts": counts, "report": report, **w}, indent=1))
    print(f"call places: {len(report)} of {want} programs, {counts}: {'BLOCKS' if bad else 'clean'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
