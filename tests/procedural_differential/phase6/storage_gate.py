#!/usr/bin/env python3
"""Caching must not change outcomes (goal-combined B2, Addenda 1 and 2).

    storage_gate.py --mode MODE --gti GTI --out DIR [--part I/N] [--jobs J] [--only ...]

The Phase 4 native gate programs (native_gate.PROGRAMS) with persistent
macro storage. Every program gets its own random namespace(s), moved aside
as soon as the program is done, so no program can use or remove another's
records and the internal disk holds only the running programs' records.

  full         interpreter (storage off) -> criterion verdict against native
               COLD, exactly as on H; then native WARM in the same namespace.
               Same rc, every diagnostic (stop positions too), MIR, failure
               kind and steps; the warm run is replay only.
  determinism  two namespaces, each cold then warm: equal native outcomes
               (G3 steps included) AND equal library keys. Whether the two
               images of one key are equal bytes is recorded.
  limits       S is the full run's steps. In one namespace, in this order:
                 S     cold: compiles; the full result
                 S-1   first: only a saved SUCCESS exists; must load the
                       library, execute, and stop at the limit
                 S-1   again: replays the limit
                 S     again: replays the success
               then the saved results are taken away, the library stays:
                 S-1   loads, executes, stops at the limit
                 S     loads, executes (only a saved LIMIT exists), completes
               Trace counts must show each run did what its name says.
(Cross-engine reuse is out of scope by owner decision 2026-12-21.)

Writes DIR/report.json with per-program verdicts, counts and namespaces;
exits 1 on any block, and stops at once if storage was refused or off."""
from __future__ import annotations

import argparse
import json
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import criterion as K  # noqa: E402
import native_gate as N  # noqa: E402
import p6trace as T  # noqa: E402
import project as P  # noqa: E402

WORK = ("compiled", "linked", "loaded", "executed", "staged")


def storage(ns: str) -> dict:
    """Storage on in namespace ns, expansion replay allowed."""
    return {"GTI_MACRO_DISABLE_CACHE": None, "GTI_MACRO_DISABLE_REPLAY": None,
            "GTI_MACRO_CACHE_NAMESPACE": ns, "GTI_TRACE_MACRO_LIBRARY_KEYS": "1"}


def outcome(r: dict) -> dict:
    """What caching must not change, from one native run. No worker runs in a
    replay: its failure kind and steps are those of the saved response
    (procedural_replay.h, Entry::lookup), checked and turned into a result by
    the same InputBroker::finish as a live response, and printed after it in
    macro-execution and macro-outcome (semantic_constexpr.cpp). The messages
    are the diagnostics the compiler then writes."""
    reqs = [q for q in T.requests(r["raw"]).values() if q.name]
    return {"rc": r["rc"], "messages": r["messages"], "mir": r["mir"],
            "outcome": [(q.name, q.outcome.get("steps"), q.outcome.get("failure")) for q in reqs]}


def warm_work(r: dict) -> tuple[dict, list[str]]:
    """Counts of a warm run and the requests that did work, with reasons."""
    c = T.counts(r["raw"])
    why = []
    for q in T.requests(r["raw"]).values():
        if q.name and not q.replayed:
            why.append(f"{q.name}: {q.work} (proof {q.proof}, library {q.library}, observations {q.observations})")
    return c, why


def native(a, where: Path, unit, n: int, flag, tag: str, ns: str) -> dict:
    """One native run that must have used persistent storage in ns."""
    r = N.run(a.gti, where, unit, n, "aot", flag, tag, storage=storage(ns))
    P.require_storage(r["raw"], ns)
    return r


def cold_warm(a, name: str, n: int, where: Path, ns: str, tag: str):
    unit = N.write(name, n, where)
    return unit, native(a, where, unit, n, None, f"{tag}-cold", ns), native(a, where, unit, n, None, f"{tag}-warm", ns)


def did(r: dict, want: str, label: str) -> list[str]:
    """Why a run's trace counts are not what its label claims. cold: some
    library compiled, nothing replayed. load: every request loaded a saved
    library and executed it, none compiled or replayed (staging again is
    allowed: a limit is part of the proof's key). replay: nothing but
    replays."""
    c = T.counts(r["raw"])
    n = c["requests"]
    if not n:
        return []
    ok = {"cold": c["compiled"] > 0 and not c["replayed"],
          # Phase 5: a second request on a key a worker holds is a resident hit, not a load.
          "load": c["loaded"] + c["resident"] == c["executed"] == n and not (c["compiled"] or c["linked"] or c["replayed"])
          and not c["retries"] and not T.resident_order(r["raw"]),
          "replay": c["replayed"] == n and not any(c[k] for k in WORK)}[want]
    return [] if ok else [f"{label}: not a {want} run: {c}; {warm_work(r)[1][:3]}"]


def check_pair(c: dict, w: dict, label: str) -> list[str]:
    why = []
    for r, tag in ((c, "cold"), (w, "warm")):
        if x := K.fault(f"{label} {tag}", r):
            why.append(x)
        if T.counts(r["raw"])["interpreted"]:
            why.append(f"{label} {tag}: the interpreter ran (silent fallback)")
    oc, ow = outcome(c), outcome(w)
    for k in oc:
        if oc[k] != ow[k]:
            why.append(f"{label}: cold and warm differ in {k}: {str(oc[k])[:160]} / {str(ow[k])[:160]}")
    return why


def full(a, name: str, n: int, where: Path) -> dict:
    unit = N.write(name, n, where)
    i = N.run(a.gti, where, unit, n, "interpreter", None, "interp")
    _, c, w = cold_warm(a, name, n, where, P.new_namespace(f"full-{name}"), "native")
    verdict, why = K.compare(i, c, program=name)
    if verdict == "excused":
        vb, vr = N.value_check(a.gti, where, name, n)  # verifier condition 2, as on H
        if vb:
            verdict, why = "block", list(why) + vb
    rec = {"verdict": verdict, "why": list(why), "cold": T.counts(c["raw"]), "warm": T.counts(w["raw"])}
    pair = check_pair(c, w, "native")
    _, work = warm_work(w)
    if work:
        rec["warm_work"] = work
    if pair:
        rec["verdict"], rec["why"] = "block", rec["why"] + pair
    # Coordinator: an unexplained warm load is a finding, not a pass.
    if x := did(c, "cold", "cold") + did(w, "replay", "warm"):
        rec["verdict"], rec["why"] = "block", rec["why"] + x
    return rec


def determinism(a, name: str, n: int, where: Path) -> dict:
    outs, why = [], []
    for s in ("a", "b"):
        # One directory: the library key holds the source path. (The two
        # directories of the Phase 4 determinism part are its own check.)
        _, c, w = cold_warm(a, name, n, where, P.new_namespace(f"determinism-{name}-{s}"), s)
        why += check_pair(c, w, s) + did(c, "cold", f"{s} cold") + did(w, "replay", f"{s} warm")
        outs += [c, w]
    why += [f"cold a vs cold b: {x}" for x in K.determinism_equal(outs[0], outs[2])]
    ka, kb = T.keys(outs[0]["raw"]), T.keys(outs[2]["raw"])
    if ka != kb:
        why.append(f"library keys differ between two empty namespaces: {ka[:2]} / {kb[:2]}")
    if T.counts(outs[0]["raw"])["requests"] and not ka:
        why.append("no library key in the trace")
    ia, ib = T.image_of(outs[0]["raw"]), T.image_of(outs[2]["raw"])
    return {"verdict": "block" if why else "same", "why": why, "keys": len(ka), "images_equal": ia == ib}


def limits(a, name: str, n: int, where: Path) -> dict:
    unit = N.write(name, n, where)
    f = N.run(a.gti, where, unit, n, "aot", None, "full")  # storage off: the reference
    if w := K.fault("native at full budget", f) or K.silent("native at full budget", f):
        return {"verdict": "block", "why": [w]}
    if f["budget"] is None or not f["exec"] or not f["exec"][0]:
        return {"verdict": "same", "why": ["no request or no steps"], "budgets": []}
    steps, off = f["exec"][0], N.L.request_offset(a.gti, f["budget"])
    if steps < 2:
        return {"verdict": "same", "why": [f"{steps} step: no budget below it"], "budgets": []}
    ns = P.new_namespace(f"limits-{name}")
    why, notes, runs = [], [], {}
    plan = (("S cold", 0, "cold"), ("S-1 after a saved success", 1, "load"), ("S-1 replayed", 1, "replay"),
            ("S replayed", 0, "replay"), None,
            ("S-1 loaded library", 1, "load"), ("S loaded library, after a saved limit", 0, "load"))
    for i, step in enumerate(plan):
        if step is None:
            P.drop_expansions(ns)
            continue
        tag, less, want = step
        k = steps - less
        r = runs[tag] = native(a, where, unit, n, off + k, f"run{i}", ns)
        why += did(r, want, tag)
        b, nt = K.limit_clean(r, f, k, steps)
        why += [f"{tag}: {x}" for x in b]
        notes += [f"{tag}: {x}" for x in nt]
    for x, y in (("S cold", "S replayed"), ("S cold", "S loaded library, after a saved limit"),
                 ("S-1 after a saved success", "S-1 replayed"), ("S-1 after a saved success", "S-1 loaded library")):
        why += check_pair(runs[x], runs[y], f"{x} / {y}")
    return {"verdict": "block" if why else "known" if notes else "same", "why": why or notes, "steps": steps}


MODES = {"full": full, "determinism": determinism, "limits": limits}


def cover(mode: str, gti_sha: str, dirs: list[Path]) -> list[str]:
    """Why the parts' reports are not the whole corpus exactly once, clean,
    for this mode and compiler (else [])."""
    why, seen = [], {}
    for d in dirs:
        f = d / "report.json"
        if not f.exists():
            why.append(f"{d}: no report")
            continue
        r = json.loads(f.read_text())
        for k, want in (("mode", mode), ("gti_sha256", gti_sha), ("default_changed", False)):
            if r.get(k) != want:
                why.append(f"{d}: {k} {r.get(k)!r}, not {want!r}")
        if r.get("not_moved"):
            why.append(f"{d}: {len(r['not_moved'])} namespaces were not moved")
        for name, rec in r["report"].items():
            if rec["verdict"] in ("block", "unchecked"):
                why.append(f"{d}: {name}: {rec['verdict']}")
            if name in seen:
                why.append(f"{name} in {seen[name]} and {d}")
            seen[name] = d
    if missing := sorted(set(N.PROGRAMS) - set(seen)):
        why.append(f"{len(missing)} programs in no part, e.g. {missing[:3]}")
    if extra := sorted(set(seen) - set(N.PROGRAMS)):
        why.append(f"{len(extra)} unknown programs, e.g. {extra[:3]}")
    return why


def main() -> int:
    if sys.argv[1:2] == ["--cover"]:
        # storage_gate.py --cover MODE GTI DIR...
        mode, gti, dirs = sys.argv[2], Path(sys.argv[3]), [Path(x) for x in sys.argv[4:]]
        why = cover(mode, N.C.S.file_sha(gti), dirs)
        for w in why:
            print(f"storage gate {mode} cover: {w}")
        print(f"storage gate {mode}: {len(N.PROGRAMS)} programs, {len(dirs)} parts: "
              f"{'BLOCKS' if why else 'whole corpus exactly once'}")
        return 1 if why else 0
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=sorted(MODES), required=True)
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--part", default="0/1")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--only", nargs="*")
    a = ap.parse_args()
    if a.only and (unknown := sorted(set(a.only) - set(N.PROGRAMS))):
        ap.error(f"unknown programs {unknown[:5]}")
    a.gti, a.out = a.gti.resolve(), a.out.resolve()
    a.out.mkdir(parents=True, exist_ok=True)
    i, m = (int(x) for x in a.part.split("/"))
    # The numbering and the parts of native_gate.py.
    items = [(name, n) for n, name in enumerate(N.PROGRAMS, 1)
             if (n - 1) % m == i and (a.only is None or name in a.only)]
    watch, start, stop = P.Watch(), time.monotonic(), []

    def one(item):
        name, n = item
        if stop:
            return name, {"verdict": "unchecked", "why": ["the run was stopped"]}
        where, t = a.out / name, time.monotonic()
        if where.exists():
            P.set_aside(where)
        where.mkdir(parents=True)
        try:
            rec = MODES[a.mode](a, name, n, where)
        except (P.StorageOff, SystemExit) as e:
            # Storage refused, or the disk is nearly full: every later
            # program would be meaningless, so stop the run.
            stop.append(f"{name}: {e}")
            rec = {"verdict": "unchecked", "why": [str(e)]}
        except Exception as e:
            rec = {"verdict": "block", "why": [f"{type(e).__name__}: {e}"]}
        finally:
            P.retire_mine()
        return name, dict(rec, seconds=round(time.monotonic() - t, 2))

    with ThreadPoolExecutor(a.jobs) as ex:
        report = dict(ex.map(one, items))
    counts = {}
    for r in report.values():
        counts[r["verdict"]] = counts.get(r["verdict"], 0) + 1
    for name, r in sorted(report.items()):
        if r["verdict"] != "same" and not (stop and r["why"] == ["the run was stopped"]):
            print(f"{name}: {r['verdict'].upper()}: {'; '.join(r['why'])[:600]}")
    if stop:
        print(f"STOPPED: {stop[0]}")
    if a.mode == "determinism":
        differ = [k for k, r in report.items() if r.get("images_equal") is False]
        compared = sum("images_equal" in r for r in report.values())
        print(f"programs with two different images under one key: {len(differ)} of {compared} {differ[:3]}")
    w = watch.finish()
    (a.out / "report.json").write_text(json.dumps({
        "mode": a.mode, "part": a.part, "gti_sha256": N.C.S.file_sha(a.gti), "platform": sys.platform,
        "counts": counts, "seconds": round(time.monotonic() - start, 1), "stopped": stop, **w,
        "report": report}, indent=1))
    print(f"storage gate {a.mode} part {a.part}: {len(report)} programs, {counts}, "
          f"{time.monotonic() - start:.0f}s at {a.jobs} jobs")
    return 1 if (stop or w["default_changed"] or w["not_moved"] or not report
                 or any(v in counts for v in ("block", "unchecked"))) else 0


if __name__ == "__main__":
    sys.exit(main())
