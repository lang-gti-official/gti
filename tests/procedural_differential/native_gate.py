#!/usr/bin/env python3
"""PROFILE=native parts on the charge corpus (owner decision 2026-12-20:
native is the only engine; criterion.py is the comparator).

    native_gate.py --mode full|limits|determinism|ibasefull --gti GTI --out DIR
                   [--main-gti IBASE_GTI] [--seed N] [--part I/N] [--jobs J]
                   [--only NAME...]

full         every program at the build's default budget under the
             interpreter and native, compared by criterion.compare. A native
             completion over an interpreter failure 1 or 2 is an improvement,
             and native's value must equal the ordinary program's where that
             program builds and runs.
limits       native only: budgets 1, S/2, S-1, S and 4 seeded in [1, S], S
             native's own full-budget steps; each the full result or a clean
             ResourceLimit (criterion.limit_clean).
determinism  native's full-budget run twice in two directories, and the
             limits budgets twice for a seeded 10% of programs:
             byte-identical rc, stderr, MIR (criterion.determinism_equal).
ibasefull    the head's interpreter against main's build (--main-gti) at the
             default budget: exit code, messages and the built program's
             output.
--part I/N runs the programs whose index is I modulo N. Exit 1 if anything
blocks; every program is run first (KEEP_GOING)."""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import random
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import charge_sweep as C  # noqa: E402
import criterion as K  # noqa: E402
import lifetimes as L  # noqa: E402
import verifier_corpus as VC  # noqa: E402

TRACE_PREFIXES = ("macro-", "pd-host-rerun")
# The excused probes outside the charge corpus (criterion.EXCUSED; verifier
# condition 3: excused rows go through limits and determinism too): each
# probe's pinned helper file (inputs.sha256) defines helper(), called from
# the unit's own helper. The charge corpus itself is unchanged.
PROBES = Path(__import__("os").environ["PD_PROBES"])  # CI: ci/inputs/probes
EXTRA = {name: ([(PROBES / f"{name}.helper").read_text()], "return helper();")
         for name in sorted(K.EXCUSED) if name not in C.PROGRAMS}  # a missing file fails
# PROFILE=native's own programs (verifier V58 G5): the verifier's v57v and
# v57vb sets, apart from the charge corpus.
NATIVE = VC.load_native()
# The coordinator, 2026-12-20: record_budgets' rec_r9_vec_fall, so limits
# checks the native k = S property on it. Exactly CASES['rec_r9_vec_fall'][0]
# of tests/slow/project/procedural_record_budgets/run.py at 08b068ab8 (the final H)
# (criterion_test checks the copy against that file).
RECORD = {"rec_r9_vec_fall": (
    ["import std.vector; export class Tw { public: mut int x = 1; mut int y = 2; constexpr Tw() {} }; "
     "export class Vw { public: mut std::vector<int> v{}; mut int y = 2; constexpr Vw() {} };"],
    "mut int t = 40; unsafe { mut int* q = &t; { mut Vw s{}; q = &s.y; } return *q + 40; }")}
NATIVE = {**NATIVE, **RECORD}
assert not set(NATIVE) & (set(C.PROGRAMS) | set(EXTRA)), "a PROFILE=native program name collides"
PROGRAMS = {**C.PROGRAMS, **EXTRA, **NATIVE}


def write(name: str, n: int, where: Path, macros: bool = True) -> L.Unit:
    decls, body = PROGRAMS[name]
    unit = L.Unit([n], {n: decls}, {n: f"constexpr int h_{n}() {{\n  {body}\n}}"})
    # Not bare: the macro expands to the helper's value, so the MIR holds it.
    unit.write(where, only=[n], macros=macros, runtime=not macros)
    return unit


def run(gti: Path, where: Path, unit: L.Unit, n: int, engine: str, flag: int | None,
        tag: str, binary: bool = False, traced: bool = True, storage: dict | None = None) -> dict:
    """One compile; the MIR (or the binary) goes to a file named by tag."""
    out = where / (f"prog-{tag}" if binary else f"mir-{tag}.txt")
    env = dict(__import__("os").environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1")
    # Persistent macro storage (RFC 0020 Phase 6): off unless a caller
    # names a private namespace, so a gate run never reads or writes the
    # owner's default cache. storage maps variables to set (None unsets).
    env["GTI_MACRO_DISABLE_CACHE"] = "1"
    env.pop("GTI_MACRO_CACHE_NAMESPACE", None)
    for k, v in (storage or {}).items():
        if v is None:
            env.pop(k, None)
        else:
            env[k] = v
    if traced:
        env["GTI_TRACE_MACRO_UNITS"] = "1"
    cmd = [str(gti), "--progress=never", "--color=never", "--error-limit", "0", "main.gti"]
    cmd += ["-o", str(out)] if binary else ["--emit-mir", "-o", str(out)]
    if flag is not None:
        cmd += ["--constexpr-steps", str(flag)]
    try:
        p, again = L.H.run(cmd, cwd=where, env=env, timeout=600, label=f"{where} {engine} {tag}")
        rc, err = p.returncode, p.stderr
        if again is not None:
            err += f"\npd-host-rerun again={int(again)}\n"
    except subprocess.TimeoutExpired:
        rc, err = -999, ""
    info = L.parse(err, unit).get(n) or {}
    if storage and info:
        # A replayed native result has no worker; its record is the evidence
        # that a saved native result was used (verifier V37's rule stays for
        # every run without persistent storage).
        replays = len(__import__("re").findall(r"^macro-replay request=\d+ engine=aot ", err, 8))
        info["workers"] = info.get("workers", 0) + replays
    o = L.outcome(info, rc, err)
    mir = out.read_text(errors="replace").replace(str(where), "<prog>") \
        if not binary and rc == 0 and out.exists() else None
    return {"rc": rc, "exec": o["exec"], "budget": o["budget"], "terminated": o["terminated"],
            "messages": C.full_messages(err, where), "mir": mir, "binary": out if binary else None,
            "fault_text": K.fault_text(err),
            "not_run": (L.not_run(o, engine=engine) if traced and (o["exec"] or o["host_unavailable"]
                                                                   or info.get("budget") is not None)
                        else (L.host_why(o) if o["host_unavailable"] else None)),
            "raw": err,
            "stderr": "\n".join(x.replace(str(where), "<prog>") for x in err.splitlines()
                                if not x.startswith(TRACE_PREFIXES))}


def value_check(gti: Path, where: Path, name: str, n: int) -> tuple[list[str], dict]:
    """Verifier condition 2 for an excused program: native's built program
    and the ordinary compiled program both build, run and return 0, and
    print the same value. Anything else blocks. (blocks, record)."""
    why, rec = [], {}
    nw, ow = where / "excused-native", where / "excused-ordinary"
    nu = write(name, n, nw)
    nb = run(gti, nw, nu, n, "aot", None, "native-bin", binary=True)
    ou = write(name, n, ow, macros=False)
    ob = run(gti, ow, ou, n, "interpreter", None, "ordinary", binary=True, traced=False)
    for tag, b in (("native", nb), ("ordinary", ob)):
        if b["rc"] != 0:
            why.append(f"the {tag} program does not build (exit {b['rc']})")
            continue
        rc, out = execute_rc(b["binary"])
        rec[f"{tag}_value"], rec[f"{tag}_exit"] = out, rc
        if rc != 0 or not out:
            why.append(f"the {tag} program does not run and return (exit {rc}, output {out!r})")
    if not why and rec["native_value"] != rec["ordinary_value"]:
        why.append(f"native value {rec['native_value']} != ordinary value {rec['ordinary_value']}")
    return why, rec


def execute_rc(path: Path | None) -> tuple[int | None, str | None]:
    if path is None or not path.exists():
        return None, None
    try:
        q = subprocess.run([str(path)], capture_output=True, text=True, timeout=60)
        return q.returncode, q.stdout.strip()
    except subprocess.TimeoutExpired:
        return None, None


def execute(path: Path | None) -> str | None:
    if path is None or not path.exists():
        return None
    try:
        return subprocess.run([str(path)], capture_output=True, text=True, timeout=60).stdout.strip()
    except subprocess.TimeoutExpired:
        return None


def full(a, name: str, n: int, where: Path) -> dict:
    unit = write(name, n, where)
    i = run(a.gti, where, unit, n, "interpreter", None, "interpreter")
    v = run(a.gti, where, unit, n, "aot", None, "native")
    verdict, why = K.compare(i, v, program=name)
    rec = {"verdict": verdict, "why": why, "interpreter": i["exec"], "native": v["exec"]}
    if verdict == "excused":
        blocks, vals = value_check(a.gti, where, name, n)
        rec.update(vals)
        if blocks:
            rec.update(verdict="block", why=why + blocks)
        return rec
    if verdict == "improvement":
        # The value native computed against the ordinary compiled program's,
        # as strictly as an excused row (value_check). G4 (verifier V58):
        # an improvement whose ordinary program does not build is
        # UNCHECKED, listed on its own, and blocks (it is not excused).
        blocks, vals = value_check(a.gti, where, name, n)
        rec.update(vals)
        if any("the ordinary program does not build" in b for b in blocks):
            rec.update(verdict="unchecked", why=why + blocks)
        elif blocks:
            rec.update(verdict="block", why=why + blocks)
    return rec


def budgets(name: str, steps: int, seed: int) -> list[int]:
    rng = random.Random(f"{seed}:{name}")
    ks = {1, max(steps // 2, 1), max(steps - 1, 1), steps}
    ks |= {rng.randint(1, steps) for _ in range(4)}
    return sorted(k for k in ks if k >= 1)


def limits(a, name: str, n: int, where: Path, again: bool = False) -> dict:
    unit = write(name, n, where)
    f = run(a.gti, where, unit, n, "aot", None, "full")
    if w := K.fault("native at full budget", f) or K.silent("native at full budget", f):
        return {"verdict": "block", "why": [w]}
    if f["budget"] is None or not f["exec"] or not f["exec"][0]:
        return {"verdict": "same", "why": ["no request or no steps: no limit to sample"], "budgets": []}
    steps, off = f["exec"][0], L.request_offset(a.gti, f["budget"])
    why, notes, runs = [], [], {}
    for k in budgets(name, steps, a.seed):
        r = run(a.gti, where, unit, n, "aot", off + k, f"k{k}")
        runs[k] = r
        b, nt = K.limit_clean(r, f, k, steps)
        why, notes = why + b, notes + nt
    rec = {"verdict": "block" if why else "known" if notes else "same", "why": why or notes, "steps": steps,
           "budgets": sorted(runs), "outcomes": {k: r["exec"] for k, r in runs.items()}}
    if again:
        rec["runs"], rec["full"], rec["offset"] = runs, f, off
    return rec


def determinism(a, name: str, n: int, where: Path) -> dict:
    why = []
    xs, units = [], {}
    for d in ("a", "b"):
        w = where / d
        unit = units[d] = write(name, n, w)
        r = run(a.gti, w, unit, n, "aot", None, "native")
        why += [x for x in [K.fault(f"native run {d}", r) or K.silent(f"native run {d}", r)] if x]
        xs.append(r)
    why += K.determinism_equal(*xs)
    sampled = random.Random(f"{a.seed}:{name}:det").random() < 0.10
    if sampled and not why and xs[0]["budget"] is not None and xs[0]["exec"] and xs[0]["exec"][0]:
        steps, off = xs[0]["exec"][0], L.request_offset(a.gti, xs[0]["budget"])
        for k in budgets(name, steps, a.seed):
            pair = []
            for d in ("a", "b"):
                pair.append(run(a.gti, where / d, units[d], n, "aot", off + k, f"k{k}"))
            why += [f"k={k}: {x}" for x in K.determinism_equal(*pair)]
    return {"verdict": "block" if why else "same", "why": why, "limits_sampled": sampled}


def ibasefull(a, name: str, n: int, where: Path) -> dict:
    """Main's build prints no macro trace: exit code, messages and the
    built program's output, both builds untraced."""
    xs = {}
    for tag, gti in (("head", a.gti), ("main", a.main_gti)):
        w = where / tag
        unit = write(name, n, w)
        r = run(gti, w, unit, n, "interpreter", None, tag, binary=True, traced=False)
        r["value"] = execute(r["binary"]) if r["rc"] == 0 else None
        xs[tag] = r
    h, m = xs["head"], xs["main"]
    why = [w for w in (K.fault("head interpreter", h), K.fault("main interpreter", m)) if w]
    # Untraced: a build that neither produced a program that runs nor
    # reported an error ran nothing.
    for tag, x in (("head", h), ("main", m)):
        if x["value"] is None and not any("error[" in y for y in x["messages"]):
            why.append(f"{tag} build neither runs nor reports an error (exit {x['rc']})")
    if h["rc"] != m["rc"]:
        why.append(f"exit codes head {h['rc']} main {m['rc']}")
    if h["messages"] != m["messages"]:
        why.append(f"messages differ: head {[x for x in h['messages'] if x not in m['messages']][:2]} "
                   f"main {[x for x in m['messages'] if x not in h['messages']][:2]}")
    if h["value"] != m["value"]:
        why.append(f"values differ: head {h['value']} main {m['value']}")
    return {"verdict": "block" if why else "same", "why": why}


MODES = {"full": full, "limits": limits, "determinism": determinism, "ibasefull": ibasefull}


def cover(mode: str, gti_sha: str, seed: int, dirs: list[Path]) -> list[str]:
    """Why the shards' reports are not the whole corpus exactly once, for
    this mode, compiler and seed, with every shard clean (else [])."""
    why, seen = [], {}
    for d in dirs:
        f = d / "report.json"
        if not f.exists():
            why.append(f"{d}: no report")
            continue
        r = json.loads(f.read_text())
        for k, want in (("mode", mode), ("gti_sha256", gti_sha), ("seed", seed)):
            if r.get(k) != want:
                why.append(f"{d}: {k} {r.get(k)!r}, not {want!r}")
        if r["counts"]["block"] or r["counts"].get("unchecked"):
            why.append(f"{d}: {r['counts']['block']} blocking, {r['counts'].get('unchecked', 0)} unchecked programs")
        for name in r["report"]:
            if name in seen:
                why.append(f"{name} in {seen[name]} and {d}")
            seen[name] = d
    missing = sorted(set(PROGRAMS) - set(seen))
    extra = sorted(set(seen) - set(PROGRAMS))
    if missing:
        why.append(f"{len(missing)} programs in no shard, e.g. {missing[:3]}")
    if extra:
        why.append(f"{len(extra)} programs not in the corpus, e.g. {extra[:3]}")
    return why


def main() -> int:
    if len(sys.argv) > 1 and sys.argv[1] == "--cover":
        # native_gate.py --cover MODE GTI SEED DIR...
        mode, gti, seed, dirs = sys.argv[2], Path(sys.argv[3]), int(sys.argv[4]), [Path(x) for x in sys.argv[5:]]
        why = cover(mode, C.S.file_sha(gti), seed, dirs)
        counts = {}
        for d in dirs:
            if (d / "report.json").exists():
                for v, c in json.loads((d / "report.json").read_text())["counts"].items():
                    counts[v] = counts.get(v, 0) + c
        for w in why:
            print(f"native gate {mode} cover: {w}")
        print(f"native gate {mode}: {len(PROGRAMS)} corpus programs, {len(dirs)} shards, seed {seed}, "
              f"counts {counts}{': blocks' if why else ': whole corpus exactly once'}")
        return 1 if why else 0
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=sorted(MODES), required=True)
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--main-gti", type=Path)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--part", default="0/1")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--only", nargs="*")
    a = ap.parse_args()
    if a.mode == "ibasefull" and not a.main_gti:
        print("native gate: ibasefull needs --main-gti: blocks")
        return 1
    if a.only and (unknown := sorted(set(a.only) - set(PROGRAMS))):
        print(f"native gate: unknown programs {unknown[:5]}: blocks")
        return 1
    pi, pn = (int(x) for x in a.part.split("/"))
    items = [(name, n) for n, name in enumerate(PROGRAMS, 1)
             if (n - 1) % pn == pi and (a.only is None or name in a.only)]  # --only with no names: none
    a.out.mkdir(parents=True, exist_ok=True)

    def one(item):
        name, n = item
        where = a.out / name
        if where.exists():
            shutil.rmtree(where)
        where.mkdir(parents=True)
        try:
            return name, MODES[a.mode](a, name, n, where)
        except Exception as e:  # a tool failure is never a pass
            return name, {"verdict": "block", "why": [f"tool error: {type(e).__name__}: {e}"]}

    report = {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for name, rec in pool.map(one, items):
            report[name] = rec
            if rec["verdict"] != "same":
                print(f"{name}: {rec['verdict'].upper()}: {'; '.join(rec['why'])[:600]}", flush=True)
    counts = {v: sum(r["verdict"] == v for r in report.values())
              for v in ("same", "improvement", "excused", "known", "unchecked", "block")}
    (a.out / "report.json").write_text(json.dumps(
        {"mode": a.mode, "gti_sha256": C.S.file_sha(a.gti), "part": a.part, "seed": a.seed,
         "programs": len(items), "counts": counts, "report": report}, indent=1, default=str))
    print(f"native gate {a.mode} part {a.part}: {len(items)} programs, {counts['same']} same, "
          f"{counts['improvement']} improvements, {counts['excused']} excused, {counts['known']} known, "
          f"{counts['unchecked']} unchecked, {counts['block']} block"
          f"{': blocks' if counts['block'] or counts['unchecked'] or not items else ''}")
    return 1 if counts["block"] or counts["unchecked"] or not items else 0


if __name__ == "__main__":
    sys.exit(main())
