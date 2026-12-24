#!/usr/bin/env python3
"""Native macro isolation check.

A macro's native trace tuple (steps, failure, function, block,
instruction) must not depend on what ran before it in the same compiler.
For a seeded sample of cases this builds, with the native engine, each case
alone and then after each precedent: a macro whose execution fails at run
time, one the native engine refuses, one that runs out of the largest
step budget, the same one with its worker killed from outside (SIGKILL,
only ever to this build's own worker; then the case in the same build and
in a new one; the compiler must report it, not hang, and not run it on the
interpreter), a different
successful case, and the same case once more. Every tuple must equal the
case's tuple alone. The report also records whether the case ran in the
same worker process as its precedent (`macro-worker ... pid=`), since a
worker kept alive between calls must not carry state from one to the next.

    isolation.py --gti GTI --out DIR --from SUMMARY.json... [--sample N]
"""
from __future__ import annotations
import argparse, concurrent.futures, json, os, random, re, signal
import subprocess, sys, threading, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lifetimes as L  # noqa: E402

WORKER = re.compile(r"macro-worker request=(\d+) pid=(\d+)")
WORKER_PARENT = re.compile(r"macro-worker request=(\d+) pid=(\d+) parent=(\d+)")
REQ = re.compile(r"macro-request request=(\d+) .*?name=m_(\d+)")

# Precedent helpers, by id. Each is a whole helper `h_<id>`.
PRECEDENTS = {
    # Signed overflow: both engines stop with failure 6.
    "fail": (900001, [], "constexpr int h_900001() {\n"
             "  mut int x = 2147483646;\n  x = x + 2;\n  return x;\n}"),
    # Runs out of the largest step budget (built with EXHAUST_STEPS).
    # It replaces the earlier "crash" precedent, a mut range-for that
    # 864fd3a80's worker answered with an invalid response: no source
    # program is known to end a worker on 39ac92ea6 (a failed allocation
    # is failure 12, deep recursion failure 4, and 2^32 steps take about
    # 6 s, inside the worker's 30 s deadline).
    "exhaust": (900004, [], "constexpr int h_900004() {\n"
                "  mut uint64_t i = 0u64;\n  mut int x = 0;\n"
                "  while (i < 1000000000000u64) {\n    i = i + 1u64;\n"
                "    x = x ^ int(i % 7u64);\n  }\n  return x;\n}"),
}


EXHAUST_STEPS = 4294967295


def missing_tuples(alone, after: dict) -> list[str]:
    """Where the sampled case has no execution tuple (verifier V40): alone
    or after a precedent. Any one blocks; two None tuples are not equal."""
    return [n for n, v in [("alone", alone)] + list(after.items()) if v is None]


def native(gti, where, unit, ids, log, steps=None):
    unit.write(where, only=ids)
    rc, err = L.compile_unit(gti, where, "aot", steps, False, log)
    info = L.parse(err, unit)
    for i in ids:
        # Verifier V33, V37: every comparison here is native against
        # native, so a run of another engine would agree with itself.
        o = L.outcome(info.get(i), rc, err)
        if (o["exec"] is not None or o.get("host_unavailable")) \
                and (why := L.not_run(o, engine="aot")):
            raise RuntimeError(f"isolation: case {i} not run under aot: {why}")
    # A's 864d3ad0e: no request here is killed from outside, so a native
    # host that could not run one, owned by a case or not, is not a run.
    if hu := L.host_unavailable(err):
        again = L.RERUN.search(err)
        raise RuntimeError(f"isolation: {hu} native macro host unavailable record(s) in {where}"
                           + ("; native did not finish (host unavailable again when rerun alone)"
                              if again and again.group(1) == "1" else ""))
    pid_of = dict(WORKER.findall(err))
    req = {int(n): r for r, n in REQ.findall(err)}
    return ({i: (info.get(i) or {}).get("exec") for i in ids},
            {i: pid_of.get(req.get(i)) for i in ids})


def killed(gti, where, unit, ids, log):
    """Build IDS natively at EXHAUST_STEPS and SIGKILL the worker of the
    first one (the exhaust precedent) as soon as the trace names it.

    Only a process that the trace names as the worker of that request, whose
    trace parent is the compiler this function started, and whose parent
    pid (checked with ps just before the signal) is that compiler, is ever
    signalled. Returns the tuples, the kill record and the compiler's own
    messages about the killed request."""
    unit.write(where, only=ids)
    env = dict(os.environ, GTI_MACRO_ENGINE="aot",
               GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1")
    cmd = [str(gti), "--progress=never", "--color=never", "--error-limit",
           "0", "main.gti", "--emit-mir", "-o", "/dev/null",
           "--constexpr-steps", str(EXHAUST_STEPS)]
    t0 = time.monotonic()
    p = subprocess.Popen(cmd, cwd=where, env=env, stdout=subprocess.DEVNULL,
                         stderr=subprocess.PIPE, text=True, bufsize=1)
    hung = threading.Event()

    def stop():
        hung.set()
        p.kill()  # the compiler this function started, and nothing else
    timer = threading.Timer(600, stop)
    timer.start()
    lines, names, kill = [], {}, None
    try:
        for line in p.stderr:
            lines.append(line)
            m = REQ.match(line)
            if m:
                names[m.group(1)] = int(m.group(2))
            m = WORKER_PARENT.match(line)
            if (kill is None and m and names.get(m.group(1)) == ids[0]
                    and int(m.group(3)) == p.pid):
                wpid = int(m.group(2))
                ppid = subprocess.run(["ps", "-o", "ppid=", "-p", str(wpid)],
                                      capture_output=True, text=True
                                      ).stdout.strip()
                if ppid == str(p.pid):
                    os.kill(wpid, signal.SIGKILL)
                    kill = {"pid": wpid, "after_s": round(
                        time.monotonic() - t0, 2)}
                else:
                    kill = {"pid": wpid, "skipped": f"ppid {ppid!r}"}
        p.wait()
    finally:
        timer.cancel()
    err = "".join(lines)
    with log.open("a") as f:
        f.write(f"$ killed {' '.join(cmd)}\nrc={p.returncode}\n{err}\n")
    info = L.parse(err, unit)
    req = {n: r for r, n in names.items()}
    first = req.get(ids[0])
    # The killed precedent's request is the one a worker killed from
    # outside is expected to leave unrun (A's 864d3ad0e reports it as
    # macro-host-unavailable); any other such record in this build is not.
    killed_hu = (info.get(ids[0]) or {}).get("host_unavailable")
    other_hu = L.host_unavailable(err) - (1 if killed_hu else 0)
    L.HOST_SEEN.extend(["killed-build"] * other_hu)
    report = {
        "killed_request_host_unavailable": killed_hu,
        "other_host_unavailable": other_hu,
        "rc": p.returncode, "hung": hung.is_set(), "kill": kill,
        "seconds": round(time.monotonic() - t0, 2),
        # The killed request must not quietly run on the interpreter.
        "interpreter_ran": any(l.startswith("macro-execution engine="
                                            "interpreter") for l in lines),
        "killed_request_executed": any(
            l.startswith("macro-native request=" + str(first) + " ")
            for l in lines) if first else None,
        "messages": [l.strip()[-240:] for l in lines
                     if "error[" in l or "procedural worker" in l][:4],
    }
    return {i: (info.get(i) or {}).get("exec") for i in ids}, report


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--from", dest="src", type=Path, nargs="+", required=True,
                    help="summary.json files; cases are drawn from their "
                    "matching rows, the refused precedent from a "
                    "native-refuses row")
    ap.add_argument("--sample", type=int, default=40)
    ap.add_argument("--seed", type=int, default=20261217)
    ap.add_argument("--jobs", type=int, default=6)
    a = ap.parse_args()
    gti = a.gti.resolve()
    rows = {}
    for f in a.src:
        rows.update(json.loads(f.read_text())["results"])
    universe = {c.key: c for c in (
        L.all_cases() + L.pair_cases() + L.ordinary_cases() + L.heap_cases()
        + L.loop_cases() + L.b_cases() + L.pi_cases() + L.br_cases()
        + L.pl_cases() + L.pe_cases() + L.pa_cases() + L.li_cases()
        + L.so_cases() + L.in_cases() + L.tr_cases() + L.dr_cases()
        + L.vi_cases())}
    match = sorted(k for k, r in rows.items()
                   if r["class"] == "match" and k in universe)
    refused = sorted(k for k, r in rows.items()
                     if r["class"] == "native-refuses" and k in universe)
    rng = random.Random(a.seed)
    sample = rng.sample(match, min(a.sample, len(match)))
    other = rng.choice([k for k in match if k not in sample])
    ref_key = rng.choice(refused)
    a.out.mkdir(parents=True, exist_ok=True)
    log = a.out / "compile.log"

    def check(n_k):
        n, k = n_k
        x, x2, o, r = 1000 + n, 2000 + n, 3000 + n, 4000 + n
        decls, helpers = {}, {}
        for i, key in ((x, k), (x2, k), (o, other), (r, ref_key)):
            decls[i], helpers[i] = L.render(universe[key], i)
        for name, (i, d, h) in PRECEDENTS.items():
            decls[i], helpers[i] = d, h
        unit = L.Unit([], decls, helpers)
        where = a.out / f"c{n:03d}"
        alone, pid0 = native(gti, where / "alone", unit, [x], log)
        row = {"key": k, "alone": alone[x], "after": {}, "same_worker": {}}
        for name, first in (("fail", PRECEDENTS["fail"][0]),
                            ("refused", r),
                            ("exhaust", PRECEDENTS["exhaust"][0]),
                            ("other", o), ("twice", x2)):
            ids = [first, x] if name != "twice" else [x, x2]
            t, pid = native(gti, where / name, unit, ids, log,
                            EXHAUST_STEPS if name == "exhaust" else None)
            got = t[x2] if name == "twice" else t[x]
            row["after"][name] = got
            row["precedent"] = row.get("precedent", {})
            row["precedent"][name] = t[ids[0]]
            row["same_worker"][name] = (pid[ids[0]] is not None
                                        and pid[ids[0]] == pid[ids[1]])
        # A worker killed from outside while running the exhaust precedent;
        # then the case in the same build and in a new build.
        t, rep_ = killed(gti, where / "killed", unit,
                         [PRECEDENTS["exhaust"][0], x], log)
        row["after"]["killed"] = t[x]
        row["killed"] = rep_
        t2, _ = native(gti, where / "killed_next", unit, [x], log)
        row["after"]["killed_next_build"] = t2[x]
        # Verifier V40: the sampled case needs its execution tuple alone and
        # after every precedent; two missing tuples are never equal.
        row["missing"] = missing_tuples(alone[x], row["after"])
        row["ok"] = (not row["missing"]
                     and all(v == alone[x] for v in row["after"].values())
                     and not rep_["hung"] and not rep_["interpreter_ran"]
                     and bool(rep_["kill"]) and "skipped" not in rep_["kill"]
                     and bool(rep_["messages"])
                     and not rep_["other_host_unavailable"])
        return row

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        result = list(pool.map(check, enumerate(sample)))
    bad = [r for r in result if not r["ok"]]
    by = {name: sum(1 for r in result if r["after"][name] != r["alone"])
          for name in ("fail", "refused", "exhaust", "other", "twice",
                       "killed", "killed_next_build")}
    same = {name: sum(1 for r in result if r["same_worker"].get(name))
            for name in by if name not in ("killed", "killed_next_build")}
    kills = {"killed": sum(1 for r in result if r["killed"]["kill"]
                           and "skipped" not in r["killed"]["kill"]),
             "hung": sum(1 for r in result if r["killed"]["hung"]),
             "interpreter_ran": sum(1 for r in result
                                    if r["killed"]["interpreter_ran"]),
             "no_message": sum(1 for r in result
                               if not r["killed"]["messages"]),
             "example": result[0]["killed"] if result else None}
    summary = {"sample": len(result), "differ": len(bad),
               "differ_by_precedent": by, "same_worker": same,
               "other": other, "refused": ref_key, "kills": kills,
               "precedent_tuples": result[0]["precedent"] if result else {},
               # Native requests the host could not run, apart from each
               # killed precedent's own (A's 864d3ad0e): the gate needs 0.
               "host_unavailable": len(L.HOST_SEEN),
               "native_did_not_finish": len(L.HOST_AGAIN),
               "killed_precedent_host_unavailable": sum(
                   1 for r in result if r["killed"]["killed_request_host_unavailable"]),
               "rows": result}
    (a.out / "summary.json").write_text(json.dumps(summary, indent=1))
    print(f"isolation: {len(result)} cases, {len(bad)} differ; by "
          f"precedent {by}; same worker {same}")
    print("precedent tuples:", summary["precedent_tuples"])
    print("killed worker:", {k: v for k, v in kills.items()
                             if k != "example"})
    print("killed example:", json.dumps(kills["example"]))
    print(f"{L.H.counts()} (killed precedents reported as "
          f"host unavailable: {summary['killed_precedent_host_unavailable']} of {len(result)})")
    return 0 if not bad and not L.HOST_SEEN else 1


if __name__ == "__main__":
    raise SystemExit(main())
