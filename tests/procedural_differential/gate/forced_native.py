#!/usr/bin/env python3
"""Gate part `forcednative`: the head's UI macro tests under forced native,
with the one named time-limit exception (owner decision and verifier ruling
"standard_concat_1", 2026-12-17).

    forced_native.py --gti GTI --gti-test GTI_TEST --tests DIR --out OUT

1. gti-test runs every test under DIR (the head's tests/ui/macros) with
   GTI_MACRO_ENGINE=aot and replay off. Every test must pass, except that
   tests/ui/macros/procedural_syntax/standard_concat_1.gti may be over its
   time limit (TIMEOUT). Any other test over its limit, or this one with any
   other failure, blocks. No limit is raised.
2. standard_concat_1 under the default engine, with the normal limit, must
   pass. Since Phase 7 the default is native (aot), not the interpreter, so
   this now asks native to pass within the normal limit: stricter than the
   exception of 1 (verifier's ruling asked, phase7/b final-tools README).
3. standard_concat_1 under forced native without the CPU limit
   (GTI_TEST_TIME_SCALE=1000) must pass its own expectations, and its files
   compiled directly by both engines must give exit 0, byte-identical
   emitted MIR, equal macro executions (steps, failure, function, block,
   instruction, in order) and identical messages.
4. Its CPU time is printed (limited run, run without the limit, direct
   compile), so a large increase is visible; today about 2.6-2.8 CPU-s.
5. Engine evidence (verifier RESULT V40, fault 2): every test file again,
   traced, in its own gti-test process, under each engine; see
   engine_evidence() and the gate README, which also states the limit (a
   compiler honest only when traced, with equal results, is out of reach).
   These runs use one fixed time scale, TRACED_SCALE, for both engines
   (verifier ruling 2026-12-21): gti-test measures a slow cold test again
   in the same process, and the second attempt adds requests. Request
   counts must be equal exactly, and a run that could have been repeated
   blocks. The time limits are checked by the untraced run (1), unscaled.
Exit 1 on any blocker."""
import argparse, json, os, re, resource, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import real_macros as RM  # noqa: E402  (the shared trace reader, V37-V40)
import host_rerun as H  # noqa: E402  (rerun alone once, verifier V44)

RUN = re.compile(r"^macro-run ", re.M)

EXCEPTION = "macros/procedural_syntax/standard_concat_1.gti"
RULING = ("owner decision 2026-12-17 (\"just leave it until phase 5\"); verifier ruling "
          "standard_concat_1: its time limit only, under forced native only")
CRITERION = False
EXEC = re.compile(r"^macro-execution engine=\w+ (steps=\d+ failure=\d+ function=\d+ "
                  r"block=\d+ instruction=\d+)", re.M)


def is_exception(path: str) -> bool:
    return path.replace("\\", "/").endswith("/" + EXCEPTION) or path == EXCEPTION


# The traced runs' GTI_TEST_TIME_SCALE. gti-test repeats a test only when one
# attempt used more CPU than its limit times the scale times budgetFraction
# (tests/runner/execute.cpp, "The limit applies to warm execution"). Its
# smallest limit is 2 s (execute.h, Limits::check) and its smallest
# budgetFraction 0.5 (main.cpp, --changed). So a gti-test process that used
# less CPU in all, its children included, repeated nothing.
TRACED_SCALE = 1000
SMALLEST_LIMIT = 2.0
BUDGET_FRACTION = 0.5
REPEAT_CPU = SMALLEST_LIMIT * BUDGET_FRACTION * TRACED_SCALE

FAIL_RC = 1  # gti-test's exit code when a test did not pass


def judge(rows: list[dict], expected: list[str] | None = None, rc: int | None = None) -> list[str]:
    """Blockers in a forced-native gti-test report: exactly the expected
    test files ran, once each (verifier V20 finding 1: a runner that ran 2
    of 216 files and crashed passed); the runner exited normally (0, or
    FAIL_RC only when the named exception's timeout is the only non-pass);
    every test passes, except the named exception, which may only time
    out."""
    bad = []
    if not rows:
        bad.append("no test ran")
    if expected is not None:
        got = [r["path"] for r in rows]
        dup = sorted({x for x in got if got.count(x) > 1})
        miss = sorted(set(expected) - set(got))
        extra = sorted(set(got) - set(expected))
        for what, xs in (("missing", miss), ("unexpected", extra), ("repeated", dup)):
            if xs:
                bad.append(f"{len(xs)} test files {what} in the runner's report, e.g. {xs[:3]}")
    if rc is not None:
        nonpass = [r for r in rows if r["status"].upper() != "PASS"]
        excused = bool(nonpass) and all(r["status"].upper() == "TIMEOUT" and is_exception(r["path"])
                                         for r in nonpass)
        if not (rc == 0 and not nonpass) and not (rc == FAIL_RC and excused):
            bad.append(f"gti-test exited {rc} ({len(nonpass)} non-pass rows): not a normal exit for this report")
    for r in rows:
        st = r["status"].upper()
        if st == "PASS":
            continue
        if st == "TIMEOUT" and is_exception(r["path"]):
            continue
        bad.append(f"{r['path']}: {st}" + (" (only this test's time limit is excused)"
                                            if is_exception(r["path"]) else ""))
    if not any(is_exception(r["path"]) for r in rows):
        bad.append(f"{EXCEPTION} did not run")
    return bad


def split(source: str) -> dict[str, str]:
    """A UI test's `// --- name` sections as files."""
    files, cur = {}, None
    for line in source.splitlines(keepends=True):
        m = re.match(r"^// --- (\S+)\s*$", line)
        if m:
            cur = m.group(1)
            files[cur] = ""
        elif cur:
            files[cur] += line
    return files


def compare_direct(i: dict, n: dict) -> list[str]:
    """Each run: {"exit", "mir", "exec": [...], "messages": [...]}."""
    bad = []
    for name, r in (("interpreter", i), ("native", n)):
        if r.get("wrong_engine", "unchecked"):
            # Verifier V33, V37: records from another engine, an
            # interpreter run under aot, or a native run with no worker.
            bad.append(f"{name} not run: {r.get('wrong_engine', 'no engine check')}")
        if r["exit"] != 0:
            bad.append(f"{name} exited {r['exit']}")
        if not r["exec"]:
            bad.append(f"{name} ran no macro")
    if i["mir"] is None or i["mir"] != n["mir"]:
        bad.append("emitted MIR differs" if i["mir"] is not None else "no MIR")
    kinds = lambda r: [re.search(r"failure=(\d+)", e).group(1) for e in r["exec"]]
    if (kinds(i) != kinds(n)) if CRITERION else (i["exec"] != n["exec"]):
        # PROFILE=native (owner decision 2026-12-20): failure kinds, not steps.
        bad.append(f"macro executions differ: interpreter {i['exec']} native {n['exec']}")
    if i["messages"] != n["messages"]:
        bad.append(f"messages differ: interpreter {i['messages'][:3]} native {n['messages'][:3]}")
    return bad


def direct(gti: Path, where: Path, engine: str) -> dict:
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    env.pop("GTI_TEST_TIME_SCALE", None)
    mir = where / f"{engine}.mir"
    if mir.exists():
        mir.unlink()
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    p, again = H.run([str(gti), "--progress=never", "--color=never", "main.gti",
                      "--emit-mir", "-o", str(mir)], cwd=where, env=env,
                     label=f"{where} {engine} direct")
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
    msgs = [x.replace(str(where), "<case>") for x in p.stderr.splitlines()
            if "error[" in x or "warning[" in x or "note:" in x or x.startswith("help:")]
    engines = sorted(set(re.findall(r"^macro-(?:request|execution) .*?\bengine=(\w+)",
                                    p.stderr, re.M)))
    runs = len(re.findall(r"^macro-run ", p.stderr, re.M))
    workers = set(re.findall(r"^macro-worker request=(\d+) ", p.stderr, re.M))
    missing, cur = 0, None
    for line in p.stderr.splitlines():
        if m := re.match(r"macro-request request=(\d+) ", line):
            cur = m.group(1)
        elif m := re.match(r"macro-execution engine=aot steps=(\d+) ", line):
            missing += int(m.group(1)) > 0 and cur not in workers
            cur = None
    wrong = None
    hu = len(re.findall(r"^macro-host-unavailable ", p.stderr, re.M))
    if again:
        # Verifier V44: host-unavailable again when rerun alone, a fault.
        wrong = f"native did not finish ({hu} host unavailable record(s), again when rerun alone)"
    elif hu:
        # A's 864d3ad0e: the native host could not run a request.
        wrong = f"{hu} native macro host unavailable record(s)"
    elif engines and engines != [engine]:
        wrong = f"records name engines {engines}, not {engine}"
    elif engine != "interpreter" and runs:
        wrong = f"{runs} interpreter run(s) under {engine}"
    elif engine == "aot" and missing:
        wrong = f"{missing} aot run(s) with steps and no macro-worker record"
    return {"exit": p.returncode, "mir": mir.read_bytes() if mir.exists() else None,
            "exec": EXEC.findall(p.stderr), "messages": msgs, "cpu": round(cpu, 2),
            "wrong_engine": wrong, "host_unavailable": hu, "host_again": bool(again)}


def expected_files(tests: Path) -> list[str]:
    """Every test file under the head's tests/ui/macros, as gti-test names
    it (relative to the checkout root)."""
    root = tests.parents[2]
    return sorted(str(p.relative_to(root)) for p in tests.rglob("*.gti"))


def gti_test(a, paths, engine, report: Path, scale=None) -> tuple[list[dict], int]:
    env = dict(os.environ, GTI_MACRO_DISABLE_REPLAY="1")
    env.pop("GTI_TEST_TIME_SCALE", None)
    # Untraced, as users run the compiler (verifier V40, fault 2).
    env.pop("GTI_TRACE_MACRO_UNITS", None)
    if engine:
        env["GTI_MACRO_ENGINE"] = engine
    else:
        env.pop("GTI_MACRO_ENGINE", None)
    if scale:
        env["GTI_TEST_TIME_SCALE"] = scale
    if report.exists():
        report.unlink()
    log = report.with_suffix(".log")
    with log.open("w") as f:
        # Run from the checkout root that holds tests/ui/macros, with paths
        # relative to it, as gti-test expects.
        root = a.tests.parents[2]
        rel = [str(Path(x).resolve().relative_to(root.resolve())) for x in paths]
        rc = subprocess.run([str(a.gti_test), *rel, "--gti", str(a.gti), "--jobs", str(a.jobs),
                             "--json", str(report)],
                            env=env, stdout=f, stderr=subprocess.STDOUT, cwd=root).returncode
    rows = [json.loads(l) for l in report.read_text().splitlines() if l.strip()] if report.exists() else []
    print(f"gti-test {engine or 'default'}{' scale ' + scale if scale else ''}: rc {rc}, "
          f"{len(rows)} tests; {log}", flush=True)
    return rows, rc


def traced_one(a, path: str, engine: str, out: Path) -> dict:
    """One test file in its own gti-test process with GTI_TRACE_MACRO_UNITS
    set (verifier V40, fault 2): a fresh process, so nothing is reused
    from an earlier test, and its trace belongs to this test alone."""
    env = dict(os.environ, GTI_MACRO_DISABLE_REPLAY="1", GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_ENGINE=engine, GTI_TEST_TIME_SCALE=str(TRACED_SCALE))
    cpu = []
    root = a.tests.parents[2]
    rel = str(Path(path).resolve().relative_to(root.resolve())) if os.path.isabs(path) else path
    stem = re.sub(r"[^\w.]+", "_", rel)
    report, log = out / f"{stem}.{engine}.jsonl", out / f"{stem}.{engine}.log"
    def once(rep_: Path, log_: Path) -> int:
        if rep_.exists():
            rep_.unlink()
        with log_.open("w") as f:
            p = subprocess.Popen([str(a.gti_test), rel, "--gti", str(a.gti), "--jobs", "1",
                                  "--json", str(rep_)], env=env, stdout=f,
                                 stderr=subprocess.STDOUT, cwd=root)
            _, status, used = os.wait4(p.pid, 0)  # this process and the children it waited for
            p.returncode = os.waitstatus_to_exitcode(status)
            cpu.append(used.ru_utime + used.ru_stime)
            return p.returncode
    with H.shared():
        rc = once(report, log)
    rows = [json.loads(l) for l in report.read_text().splitlines() if l.strip()] if report.exists() else []
    text = log.read_text(errors="replace")
    again = None
    if H.host_records(with_sub(text)):
        # Verifier V44: once more alone; host-unavailable again is a fault.
        alone_rep, alone_log = report.with_suffix(".alone.jsonl"), log.with_suffix(".alone.log")
        again = H.rerun_alone(lambda: (once(alone_rep, alone_log),
                                       with_sub(alone_log.read_text(errors="replace")))[1],
                              f"{rel} {engine} traced")
    return {"path": rel, "engine": engine, "rc": rc, "rows": rows, "host_again": again, "cpu": max(cpu),
            "requests": RM.requests(text), "runs": len(RUN.findall(text)),
            "trace_only": trace_only(text), "log": str(log),
            # The trace of a `gti` subprocess (a diagnostics snapshot) that
            # the runner captured: in the log only as the lines it added.
            "sub_requests": RM.requests(sub := "\n".join(l for sg, l in DIFF_LINE.findall(text) if sg == "+")),
            "sub_runs": len(RUN.findall(sub))}


def with_sub(text: str) -> str:
    """TEXT with the trace lines a `gti` subprocess added to a snapshot
    diff, unprefixed, so they are read as trace lines too."""
    return text + "\n" + "\n".join(l for sg, l in DIFF_LINE.findall(text) if sg == "+")


def scale_control(a) -> list[str]:
    """That gti-test obeys the time scale, which the proof above rests on:
    one test at a scale no compile can meet must be over its time limit."""
    rows, _ = gti_test(a, [str(a.tests / EXCEPTION.split("/", 1)[1])], "interpreter",
                       a.out / "scale-control.jsonl", scale="0.000001")
    got = [r["status"].upper() for r in rows]
    return [] if got == ["TIMEOUT"] else [f"time scale control: {got}, not ['TIMEOUT']: gti-test did not obey the scale"]


DIFF_LINE = re.compile(r"^ {6}([+-])(.*)$", re.M)
PROBLEM = re.compile(r"^  (?!rerun:|bless:)(\S.*)$", re.M)


def trace_only(text: str) -> bool:
    """A traced FAIL whose only problem is a diagnostics snapshot that
    differs by trace lines alone: every added or removed line is
    "+macro-...", and nothing else differs."""
    probs = PROBLEM.findall(text)
    diff = DIFF_LINE.findall(text)
    return (bool(diff) and len(probs) == 1 and probs[0].startswith("snapshot diagnostics differs")
            and all(sign == "+" and line.startswith("macro-") for sign, line in diff))


def engine_evidence(i: dict, n: dict, plain: dict | None) -> list[str]:
    """Blockers for one test file (verifier V40, fault 2):
    - the traced native run names aot in every request and execution
      record, holds no interpreter run, has a worker for every execution
      that took a step, and an execution record for every request;
    - it makes exactly the requests (names, depths, order) of the traced
      interpreter run of the same file, so a run that stops making them is
      not "no request";
    - neither run used the CPU at which gti-test repeats a test;
    - the interpreter run is a run of the interpreter;
    - its result equals the untraced run's (how users run the compiler):
      the same status, so the same expectations met, for this file."""
    p, bad = n["path"], []
    for x, e in ((i, "interpreter"), (n, "aot")):
        if x.get("host_again"):
            bad.append(f"{p} traced {e}: native did not finish (host unavailable again when rerun alone)")
        if x["cpu"] >= REPEAT_CPU:
            bad.append(f"{p} traced {e}: repeated: gti-test used {x['cpu']:.0f} CPU-s, and repeats a test "
                       f"that uses {REPEAT_CPU:.0f}")
    if len(n["rows"]) != 1 or len(i["rows"]) != 1:
        bad.append(f"{p}: traced runs reported {len(i['rows'])} and {len(n['rows'])} rows, not 1")
        return bad
    for key, runs, where in (("requests", "runs", ""), ("sub_requests", "sub_runs", " (gti subprocess)")):
        for x, e in ((i, "interpreter"), (n, "aot")):
            for m in RM.wrong_engine(x[key], e) + RM.unfinished(
                    {"requests": x[key], "stopped_early": False}, e):
                bad.append(f"{p} traced {e}{where}: {m}")
        if n[runs]:
            bad.append(f"{p} traced aot{where}: {n[runs]} interpreter run record(s)")
        if [(r["name"], r["depth"]) for r in i[key]] != [(r["name"], r["depth"]) for r in n[key]]:
            bad.append(f"{p}{where}: traced aot made {len(n[key])} macro requests, the interpreter {len(i[key])}"
                       + (" others" if len(n[key]) == len(i[key]) else ""))
    st = n["rows"][0]["status"].upper()
    if st == "FAIL" and n.get("trace_only"):
        # The only difference is the trace itself, printed by a `gti`
        # subprocess whose stderr the test compares; its expectations hold.
        st = "PASS"
    if plain is None:
        bad.append(f"{p}: no untraced result to compare")
    else:
        ps = plain["status"].upper()
        same = st == ps or (is_exception(p) and {st, ps} <= {"PASS", "TIMEOUT"})
        if not same:
            bad.append(f"{p}: traced aot {st}, untraced aot {ps}")
    if st not in ("PASS",) and not (is_exception(p) and st == "TIMEOUT"):
        bad.append(f"{p} traced aot: {st}")
    return bad


def traced_all(a, expected: list[str], rows: list[dict]) -> dict:
    """Every test file again, traced, each in its own process, under both
    engines; engine_evidence() for each against the untraced row."""
    where = a.out / "traced"
    where.mkdir(exist_ok=True)
    jobs = [(f, e) for f in expected for e in ("interpreter", "aot")]
    with ThreadPoolExecutor(max(1, a.jobs)) as ex:
        got = list(ex.map(lambda fe: traced_one(a, fe[0], fe[1], where), jobs))
    by: dict[str, dict] = {}
    for r in got:
        by.setdefault(r["path"], {})[r["engine"]] = r
    plain = {r["path"]: r for r in rows}
    bad, summary = [], {}
    for path in sorted(by):
        d = by[path]
        bad += engine_evidence(d["interpreter"], d["aot"], plain.get(path))
        summary[path] = {e: {"status": [x["status"] for x in d[e]["rows"]], "requests": len(d[e]["requests"]),
                             "sub_requests": len(d[e]["sub_requests"]),
                             "workers": sum(1 for q in d[e]["requests"] if q.get("worker")),
                             "host_unavailable": RM.host_unavailable(d[e]["requests"])
                             + RM.host_unavailable(d[e]["sub_requests"]),
                             "cpu": round(d[e]["cpu"], 2), "trace_only": d[e]["trace_only"], "log": d[e]["log"]} for e in d}
    most = max((v[e]["cpu"], p, e) for p, v in summary.items() for e in v)
    print(f"traced: time scale {TRACED_SCALE} for both engines; most CPU in one run {most[0]} s ({most[1]} "
          f"{most[2]}), a repeat needs {REPEAT_CPU:.0f} s", flush=True)
    with_req = [p for p in summary if summary[p]["interpreter"]["requests"]]
    hu = sum(v[e]["host_unavailable"] for v in summary.values() for e in v)
    print(f"traced: {len(summary)} test files in their own processes, {len(with_req)} make macro "
          f"requests ({sum(summary[p]['aot']['requests'] for p in with_req)} native, "
          f"{sum(summary[p]['aot']['workers'] for p in with_req)} with a worker; "
          f"{sum(v['aot']['sub_requests'] for v in summary.values())} more in gti subprocesses); "
          f"host-unavailable records: {hu}; {H.counts()}; {len(bad)} blocking",
          flush=True)
    return {"blockers": bad, "summary": summary, "host_unavailable": hu,
            "native_did_not_finish": len(H.AGAIN)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gti", type=Path, required=True)
    ap.add_argument("--gti-test", type=Path, required=True)
    ap.add_argument("--tests", type=Path, required=True,
                    help="the head's tests/ui/macros directory")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--criterion", action="store_true",
                    help="PROFILE=native: compare failure kinds, not execution tuples")
    a = ap.parse_args()
    global CRITERION
    CRITERION = a.criterion
    a.out.mkdir(parents=True, exist_ok=True)
    bad = []
    expected = expected_files(a.tests)
    if not expected:
        bad.append(f"no test files under {a.tests}")
    rows, rc = gti_test(a, [str(a.tests)], "aot", a.out / "forced-native.jsonl")
    bad += judge(rows, expected, rc)
    bad += scale_control(a)
    traced = traced_all(a, expected, rows)
    bad += traced["blockers"]
    conc = [r for r in rows if is_exception(r["path"])]
    target = str(a.tests / EXCEPTION.split("/", 1)[1])
    one = [str(Path(target).relative_to(a.tests.parents[2]))]
    dflt, drc = gti_test(a, [target], None, a.out / "concat1-default.jsonl")
    if drc != 0 or [r["path"] for r in dflt] != one:
        bad.append(f"{EXCEPTION} under the default engine: gti-test exited {drc}, ran {[r['path'] for r in dflt]}")
    if [r["status"].upper() for r in dflt] != ["PASS"]:
        bad.append(f"{EXCEPTION} under the default engine: {[r['status'] for r in dflt]} "
                   "(it must pass within the normal limit)")
    nolim, nrc = gti_test(a, [target], "aot", a.out / "concat1-no-limit.jsonl", scale="1000")
    if nrc != 0 or [r["path"] for r in nolim] != one:
        bad.append(f"{EXCEPTION} without the limit: gti-test exited {nrc}, ran {[r['path'] for r in nolim]}")
    if [r["status"].upper() for r in nolim] != ["PASS"]:
        bad.append(f"{EXCEPTION} under forced native without the limit: "
                   f"{[r['status'] for r in nolim]}")
    where = a.out / "concat1-direct"
    where.mkdir(exist_ok=True)
    files = split(Path(target).read_text())
    if set(files) != {"main.gti", "library.gti"}:
        bad.append(f"{EXCEPTION}: unexpected sections {sorted(files)}")
    for name, text in files.items():
        (where / name).write_text(text)
    i, n = direct(a.gti, where, "interpreter"), direct(a.gti, where, "aot")
    bad += [f"{EXCEPTION} direct: {x}" for x in compare_direct(i, n)]
    print(f"{EXCEPTION}: forced native status {[r['status'] for r in conc]} cpu "
          f"{[r.get('cpu') for r in conc]} s (limited); without the limit cpu "
          f"{[r.get('cpu') for r in nolim]} s; direct compile cpu interpreter {i['cpu']} s, "
          f"native {n['cpu']} s; {len(n['exec'])} macro executions "
          f"{[e.split()[0] for e in n['exec']]}; {RULING}")
    (a.out / "result.json").write_text(json.dumps(
        {"blockers": bad, "traced_scale": TRACED_SCALE, "traced": traced["summary"],
         "host_unavailable": traced["host_unavailable"] + i["host_unavailable"] + n["host_unavailable"],
         "host_unavailable_points": len(H.FIRST), "native_did_not_finish": len(H.AGAIN),
         "concat1": {"limited": conc, "no_limit": nolim, "default": dflt,
                                       "direct": {"interpreter": {k: v for k, v in i.items() if k != "mir"},
                                                  "native": {k: v for k, v in n.items() if k != "mir"}}}},
        indent=1, default=str))
    for b in bad:
        print("BLOCKER:", b)
    print(f"forced native: {len(rows)} tests, host-unavailable records: "
          f"{traced['host_unavailable'] + i['host_unavailable'] + n['host_unavailable']}, "
          f"{H.counts()}, {len(bad)} blocking")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
