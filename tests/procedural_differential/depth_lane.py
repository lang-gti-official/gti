#!/usr/bin/env python3
"""Call-depth lane (verifier V17, coordinator): every charge_sweep program
and procedural_depth's programs at every --constexpr-depth from 1 up to the
first depth at which all three runs complete without a depth stop, under
the head's interpreter, the head's forced native and main's own build.

At every depth the three must give the same exit code and the same full
messages (every error and note with file, line and column; the program
directory written as <prog>, each build's stdlib root as <stdlib>), and the
head's two engines the same execution tuples. Engine-against-engine alone
misses a regression both share, and the step-budget lanes never stop at the
call-depth limit (V17: native named a line inside the callee it had not
entered, where main names the call).

    depth_lane.py --gti HEAD_GTI --main-gti MAIN_GTI --out OUT
                  [--depth-dir DIR] [--only NAME...] [--max-depth N]

--program-dir adds each subdirectory holding a main.gti (F's V17 programs).
--depth-dir is the head's tests/project/procedural_depth (its main.gti and
conditional.gti, the latter also with its call taken). Exit 1 on any
difference, on a program that made no macro request at any depth (a
compiler that runs nothing), or on one that still stops at --max-depth."""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import charge_sweep as C  # noqa: E402
import criterion as K  # noqa: E402
import lifetimes as L  # noqa: E402

# --criterion (PROFILE=native, owner decision 2026-12-20): compare by the
# exit criterion (criterion.py) instead of exact execution tuples.
CRITERION = False

# --storage-cold (RFC 0020 Phase 6): the head's native runs use persistent
# macro storage, each compile in its own empty namespace, so every one is
# cold; a run that did not use storage, or used a saved record, is a problem.
STORAGE = None  # phase6/project.py when on

DEPTH_STOP = "The constexpr call depth exceeded the compiler limit."
RULINGS = C.RULINGS
EXEC = re.compile(r"^macro-execution engine=\w+ steps=(\d+) failure=(\d+) function=(\d+) "
                  r"block=(\d+) instruction=(\d+)", re.M)
# The engine each request and execution record names (verifier V33).
ENGINES = re.compile(r"^macro-(?:request|execution) .*?\bengine=(\w+)", re.M)


def run(gti: Path, where: Path, entry: str, engine: str, depth: int) -> dict:
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    env.pop("GTI_TRACE_MACRO_CHARGES", None)
    env["GTI_MACRO_DISABLE_CACHE"] = "1"  # never the owner's default cache
    ns = STORAGE.new_namespace(f"depth-{where.name}-{depth}") if STORAGE and engine == "aot" else None
    if ns:
        del env["GTI_MACRO_DISABLE_CACHE"], env["GTI_MACRO_DISABLE_REPLAY"]
        env["GTI_TRACE_MACRO_LIBRARY_KEYS"] = "1"
        env["GTI_MACRO_CACHE_NAMESPACE"] = ns
    mir = where / f"mir-{engine}-{zlib.crc32(str(gti).encode())}-{depth}.txt"
    cmd = [str(gti), "--progress=never", "--color=never", "--error-limit", "0", entry,
           "--emit-mir", "-o", str(mir) if CRITERION else os.devnull, "--constexpr-depth", str(depth)]
    try:
        p, again = L.H.run(cmd, cwd=where, env=env, timeout=600,
                           label=f"{where} {entry} {engine} depth={depth}")
        rc, err = p.returncode, p.stderr
    except subprocess.TimeoutExpired:
        rc, err, again = -999, "", None
    storage, replays = None, 0
    if ns:
        try:
            STORAGE.require_storage(err, ns)
            # The namespace was empty, so a later request may only reuse
            # what this compile saved: the first use of each library misses.
            first = {}
            for r in STORAGE.T.requests(err).values():
                replays += r.replayed
                if r.key:
                    first.setdefault(r.key, "replay" if r.replayed else r.library)
            if any(s not in ("miss", None) for s in first.values()):
                storage = f"not a cold run: {first}"
        except STORAGE.StorageOff as e:
            storage = str(e)
        STORAGE.retire(ns)
    hu = L.HOST_UNAVAILABLE.findall(err)
    text = None
    if CRITERION and rc == 0 and mir.exists():
        text = mir.read_text(errors="replace").replace(str(where), "<prog>")
    if CRITERION and mir.exists():
        mir.unlink()
    return {"rc": rc, "mir": text, "fault_text": K.fault_text(err), "storage": storage,
            "terminated": rc == -999 or bool(L.TERMINATED.search(err)), "host_unavailable": len(hu), "host_again": bool(again), "messages": C.full_messages(err, where),
            "exec": [tuple(map(int, m)) for m in EXEC.findall(err)],
            "requested": "macro-request " in err,
            "engines": sorted(set(ENGINES.findall(err))),
            "runs": len(re.findall(r"^macro-run ", err, re.M)), "engine": engine,
            "missing_workers": max(0, L.missing_workers(err) - replays)}


def wrong_engine(r: dict) -> str | None:
    """Why a traced run's records are not the requested engine's, or None
    (verifier V33: a compiler that ran the interpreter for aot)."""
    if r.get("host_again"):
        # Verifier V44: host-unavailable again when rerun alone, a fault.
        return "native did not finish (host unavailable again when rerun alone)"
    if r.get("host_unavailable"):
        # A's 864d3ad0e: requests the native host could not run.
        return f"{r['host_unavailable']} native macro host unavailable record(s)"
    if not r.get("requested"):
        return None
    if r.get("engines") != [r["engine"]]:
        return f"records name engines {r.get('engines')}, not {r['engine']}"
    if r["engine"] != "interpreter" and r.get("runs"):
        return f"{r['runs']} interpreter run(s) under {r['engine']}"
    if r["engine"] == "aot" and r.get("missing_workers", 1):
        return f"{r.get('missing_workers', 'unknown')} aot run(s) with steps and no macro-worker record"
    return None


def ruled_depth(ruling: dict | None, i: dict) -> bool:
    """A charge ruling (rulings.json "charges": known-moved-from, R5
    known-provenance-loan-after-move) applies at this depth only when the
    interpreter stopped exactly at the ruled stop."""
    return bool(ruling) and [list(e) for e in i["exec"]] == [ruling["interpreter_stop"]]


def compare(depth: int, i: dict, n: dict, m: dict, ruling: dict | None = None) -> list[str]:
    """Differences at one depth between the head's interpreter (i), the
    head's native (n) and main's build (m, which prints no trace). Where a
    charge ruling applies (the interpreter's ruled bug, shared with main),
    the head interpreter must still equal main, and native must complete
    (failure 0, exit 0) or stop at the depth limit; it is not compared with
    main there."""
    bad = [f"depth {depth}: {name} not run: {why}"
           for name, r in (("interpreter", i), ("native", n))
           if "engine" in r and (why := wrong_engine(r))]
    # Verifier V40: a head run that made a request but has no execution
    # record is never equal to another.
    bad += [f"depth {depth}: {name} made a request but has no execution record"
            for name, r in (("interpreter", i), ("native", n))
            if r.get("requested") and not r["exec"]]
    if bad:
        return bad
    if ruled_depth(ruling, i):
        if i["rc"] != m["rc"] or i["messages"] != m["messages"]:
            bad.append(f"depth {depth}: ruled program: the head interpreter differs from main "
                       f"(exit {i['rc']}/{m['rc']}, {i['messages'][:1]} / {m['messages'][:1]})")
        done = n["rc"] == 0 and n["exec"] and all(e[1] == 0 for e in n["exec"])
        if not done and not stopped(n):
            bad.append(f"depth {depth}: ruled program: native neither completes nor stops at the "
                       f"depth limit: exit {n['rc']} {n['exec']} {n['messages'][:1]}")
        return bad
    if not (i["rc"] == n["rc"] == m["rc"]):
        bad.append(f"depth {depth}: exit codes interpreter {i['rc']} native {n['rc']} main {m['rc']}")
    for name, r in (("interpreter", i), ("native", n)):
        if r["messages"] != m["messages"]:
            diff = [x for x in r["messages"] if x not in m["messages"]][:2]
            miss = [x for x in m["messages"] if x not in r["messages"]][:2]
            bad.append(f"depth {depth}: {name}'s messages differ from main's: {name} has {diff}, main has {miss}")
    if i["exec"] != n["exec"]:
        bad.append(f"depth {depth}: execution tuples interpreter {i['exec']} native {n['exec']}")
    return bad


def criterion_run(r: dict) -> dict:
    """A depth run as criterion.compare reads it (one request per program)."""
    why = wrong_engine(r) if "engine" in r else None
    if not why and r.get("requested") and not r["exec"]:
        why = "made a request but has no execution record"
    return {"rc": r["rc"], "exec": r["exec"][-1] if r["exec"] else None, "messages": r["messages"],
            "mir": r.get("mir"), "terminated": r.get("terminated"), "not_run": why,
            "fault_text": r.get("fault_text")}


def compare_criterion(depth: int, i: dict, n: dict, m: dict,
                      program: str | None = None) -> tuple[list[str], list[str]]:
    """(blocks, notes) at one depth: the head's interpreter against native by
    criterion.compare (a depth stop is the limit there: its position is
    recorded, not compared), and the head's interpreter against main's build
    (no trace, another compiler's MIR): exit code and messages, without the
    stop position where the interpreter stopped at the depth limit. A
    native depth stop must name the depth limit."""
    ri, rn = criterion_run(i), criterion_run(n)
    if stopped(i) and stopped(n):
        # Both at the depth limit: only the limit failure is compared.
        ri = dict(ri, messages=K.without_stop(ri["messages"]))
        rn = dict(rn, messages=K.without_stop(rn["messages"]))
    verdict, why = K.compare(ri, rn, program=program)
    if (verdict == "block" and (ruling := K.excuse(program, ri["exec"], ri["messages"]))
            and stopped(n) and K.kind(rn) == K.RESOURCE_LIMIT and not K.fault("native", rn)):
        # The interpreter stops at its ruled failure before this depth;
        # native stops cleanly at the depth limit (it completes deeper):
        # excused like a completion (the old lane's "ruled: native stops at
        # the depth limit").
        verdict, why = "excused", [f"native stops at the depth limit over the interpreter's ruled "
                                   f"failure {tuple(ri['exec'][1:5])}: {ruling}"]
    blocks = [f"depth {depth}: {w}" for w in why] if verdict == "block" else []
    notes = [f"depth {depth}: {w}" for w in why] if verdict in ("known", "improvement") else []
    # EXCUSED (criterion.EXCUSED): its own line, never a note; the lane
    # proves the value once (native_gate.value_check).
    notes += [f"depth {depth}: EXCUSED: {w}" for w in why] if verdict == "excused" else []
    if stopped(i) and stopped(n) and K.stop_of(i["messages"]) != K.stop_of(n["messages"]):
        notes.append(f"depth {depth}: stop position at the depth limit: interpreter "
                     f"{K.stop_of(i['messages'])} native {K.stop_of(n['messages'])}")
    if w := K.fault("main", {"rc": m["rc"], "terminated": m.get("terminated"), "fault_text": m.get("fault_text")}):
        blocks.append(f"depth {depth}: {w}")
    mi, mm = i["messages"], m["messages"]
    if stopped(i) or stopped(m):
        mi, mm = K.without_stop(mi), K.without_stop(mm)
    if i["rc"] != m["rc"]:
        blocks.append(f"depth {depth}: exit codes head interpreter {i['rc']} main {m['rc']}")
    if mi != mm:
        blocks.append(f"depth {depth}: head interpreter's messages differ from main's: head has "
                      f"{[x for x in mi if x not in mm][:2]}, main has {[x for x in mm if x not in mi][:2]}")
    return blocks, notes


def stopped(r: dict) -> bool:
    return any(DEPTH_STOP in x for x in r["messages"])


def lane(head: Path, main: Path, where: Path, entry: str, max_depth: int, jobs: int,
         ruling: dict | None = None, program: str | None = None) -> dict:
    """Depths 1.. in batches until a depth where none of the three stops at
    the depth limit; every depth below it is compared."""
    rows, problems, notes, d, done = {}, [], [], 1, None
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        while done is None and d <= max_depth:
            batch = list(range(d, min(d + jobs, max_depth + 1)))
            res = list(pool.map(lambda k: (k, run(head, where, entry, "interpreter", k),
                                           run(head, where, entry, "aot", k),
                                           run(main, where, entry, "interpreter", k)), batch))
            for k, i, n, m in res:
                if n.get("storage"):
                    problems.append(f"depth {k}: persistent storage: {n['storage']}")
                rows[k] = {"interpreter": i, "native": n, "main": m}
                if CRITERION:
                    b, nt = compare_criterion(k, i, n, m, program)
                    problems += b
                    notes += nt
                else:
                    problems += compare(k, i, n, m, ruling)
                if done is None and not (stopped(i) or stopped(n) or stopped(m)):
                    done = k
            d = batch[-1] + 1
    requested = any(r["interpreter"]["requested"] for r in rows.values())
    if done is None:
        problems.append(f"still stops at the depth limit at --max-depth {max_depth}")
    return {"completes_at": done, "depths": len(rows), "problems": problems, "notes": notes,
            "requested": requested, "excused": [x for x in notes if ": EXCUSED: " in x],
            "stops": {k: v["main"]["messages"][-1:] for k, v in rows.items() if stopped(v["main"])}}


def cover(dirs: list[Path], gti: Path, main_gti: Path) -> list[str]:
    """Why criterion shards are not the whole lane exactly once, on these
    two compilers, every shard clean (else [])."""
    why, seen, alls = [], {}, set()
    for d in dirs:
        f = d / "report.json"
        if not f.exists():
            why.append(f"{d}: no report")
            continue
        r = json.loads(f.read_text())
        if not r.get("criterion"):
            why.append(f"{d}: not a --criterion report")
            continue
        alls.add(tuple(r["all"]))
        for k, x in (("gti_sha256", gti), ("main_sha256", main_gti)):
            if r[k] != C.S.file_sha(x):
                why.append(f"{d}: {k} is not {x}'s")
        if r["blocking"]:
            why.append(f"{d}: {r['blocking']} programs with differences")
        for name in r["report"]:
            if name in seen:
                why.append(f"{name} in {seen[name]} and {d}")
            seen[name] = d
    if len(alls) != 1:
        why.append(f"the shards list {len(alls)} different program sets")
    elif missing := sorted(set(next(iter(alls))) - set(seen)):
        why.append(f"{len(missing)} programs in no shard, e.g. {missing[:3]}")
    return why


def main() -> int:
    if len(sys.argv) > 1 and sys.argv[1] == "--cover":
        # depth_lane.py --cover GTI MAIN_GTI DIR...
        why = cover([Path(x) for x in sys.argv[4:]], Path(sys.argv[2]), Path(sys.argv[3]))
        for w in why:
            print(f"depth lane cover: {w}")
        print(f"depth lane: {len(sys.argv) - 4} shards{': blocks' if why else ': whole lane exactly once'}")
        return 1 if why else 0
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--main-gti", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--depth-dir", type=Path)
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--program-dir", type=Path, action="append", default=[],
                    help="a directory of programs, each a subdirectory with main.gti and its "
                         "library.gti (copied, only the .gti files)")
    ap.add_argument("--max-depth", type=int, default=160)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--criterion", action="store_true",
                    help="PROFILE=native: compare by the exit criterion (criterion.py), not tuples")
    ap.add_argument("--storage-cold", action="store_true",
                    help="native runs with persistent macro storage, each in an empty namespace")
    ap.add_argument("--part", default="0/1", help="I/N: the programs whose index is I modulo N")
    a = ap.parse_args()
    global CRITERION
    CRITERION = a.criterion
    if a.storage_cold:
        global STORAGE
        sys.path.insert(0, str(Path(__file__).resolve().parent / "phase6"))
        import project as STORAGE_MODULE
        STORAGE = STORAGE_MODULE
        watch = STORAGE.Watch()
    pi, pn = (int(x) for x in a.part.split("/"))
    # --criterion: PROFILE=native's whole program set (native_gate.PROGRAMS:
    # the charge corpus, the excused probes and the verifier's v57v sets).
    if CRITERION:
        import native_gate as N
        programs = N.PROGRAMS
    else:
        programs = C.PROGRAMS
    if a.only and (unknown := sorted(set(a.only) - set(programs))):
        print(f"depth lane: unknown programs {unknown[:5]}: blocks")
        return 1
    a.out.mkdir(parents=True, exist_ok=True)
    work = []
    for n, (name, (decls, body)) in enumerate(programs.items(), 1):
        if a.only and name not in a.only:
            continue
        unit = L.Unit([n], {n: decls}, {n: f"constexpr int h_{n}() {{\n  {body}\n}}"})
        where = a.out / name
        unit.write(where, only=[n], bare=True)
        work.append((name, where, "main.gti", n))
    if a.depth_dir:
        for entry, taken in (("main.gti", False), ("conditional.gti", False), ("conditional.gti", True)):
            where = a.out / f"procedural_depth-{entry[:-4]}{'-taken' if taken else ''}"
            if where.exists():
                shutil.rmtree(where)
            shutil.copytree(a.depth_dir, where)
            if taken:
                src = where / entry
                text = src.read_text()
                if "{42}" not in text:
                    print(f"depth lane: {src} has no {{42}} to take the call: blocks")
                    return 1
                src.write_text(text.replace("{42}", "{42,0}"))
            work.append((where.name, where, entry, None))
    for pd in a.program_dir:
        subs = sorted(x for x in pd.iterdir() if (x / "main.gti").is_file())
        if not subs:
            print(f"depth lane: {pd} has no program: blocks")
            return 1
        for sub in subs:
            where = a.out / f"{pd.name}-{sub.name}"
            if where.exists():
                shutil.rmtree(where)
            where.mkdir(parents=True)
            for f in sub.glob("*.gti"):
                shutil.copy(f, where / f.name)
            work.append((where.name, where, "main.gti", None))
    every = [w[0] for w in work]
    work = [w for j, w in enumerate(work) if j % pn == pi]
    if not work:
        print("depth lane: no program: blocks")
        return 1
    report, bad = {}, 0
    for name, where, entry, n in work:
        r = lane(a.gti, a.main_gti, where, entry, a.max_depth, a.jobs,
                 None if CRITERION else RULINGS.get(name), name if CRITERION else None)
        if r.get("excused"):
            # Verifier condition 2: the ordinary compiled program builds,
            # runs and returns, and native's value equals it.
            import native_gate as N
            if n is None:
                r["problems"].append("excused, but not a corpus program: no value check")
            else:
                blocks, vals = N.value_check(a.gti, where, name, n)
                r["value_check"] = vals
                r["problems"] += [f"excused: {w}" for w in blocks]
        report[name] = r
        bad += bool(r["problems"])
        recorded = f", {len(r['notes'])} recorded" if r["notes"] else ""
        if r.get("excused"):
            recorded += f", EXCUSED at {len(r['excused'])} depths ({K.EXCUSED[name]['ruling'][:40]}...)"
        print(f"{name}: {r['depths']} depths, completes at {r['completes_at']}, "
              f"{len(r['problems'])} problems{recorded}", flush=True)
        for p in r["problems"][:6]:
            print("   ", p[:400], flush=True)
    # A program refused before any engine at every depth (equal in all
    # three) proves nothing about depth but is not a difference; a lane in
    # which no program made a request at all is a compiler that runs
    # nothing, and blocks.
    unrun = [n for n, r in report.items() if not r["requested"]]
    if unrun:
        print(f"refused before any engine at every depth (messages equal to main's): {unrun}")
    if len(unrun) == len(report):
        print("depth lane: no program made a macro request (the compiler ran nothing): blocks")
        bad += 1
    if STORAGE:
        w = watch.finish()
        (a.out / "namespaces.json").write_text(json.dumps(w, indent=1))
        bad += w["default_changed"] or bool(w["not_moved"])
    if CRITERION:
        # The shard's place in the whole lane, for --cover.
        report = {"criterion": True, "part": a.part, "all": every, "storage_cold": a.storage_cold,
                  "gti_sha256": C.S.file_sha(a.gti), "main_sha256": C.S.file_sha(a.main_gti),
                  "blocking": bad + bool(L.HOST_SEEN), "report": report}
    (a.out / "report.json").write_text(json.dumps(report, indent=1))
    print(f"depth lane: {L.H.counts()}{': blocks' if L.HOST_SEEN else ''}")
    print(f"depth lane: {len(work)} programs, {bad} with differences")
    return 1 if bad or L.HOST_SEEN else 0


if __name__ == "__main__":
    sys.exit(main())
