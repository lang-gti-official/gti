#!/usr/bin/env python3
"""The shared macro-trace reader (requests, host_unavailable, unfinished,
wrong_engine) of the real-macro check. The public copy leaves out the
check's probe specifications, which quote projects that are not public;
its main() is not used here."""
from __future__ import annotations

import argparse
import collections
import queue
import signal
import threading
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_rerun as H  # noqa: E402  (rerun alone once, verifier V44)
sys.path.insert(0, str(Path(__file__).resolve().parent / "phase6"))
import native_texts as NT  # noqa: E402  (both refusal wordings)

# name -> (repository, package directory, target, test file, manifest
# addition or None when the target already exists, units it must reach, and
# optionally per_unit: how many requests of each unit to complete. A probe
# whose package makes no macro calls of its own sets it to the number of
# calls in its file, so that every call runs.)
PROBES: dict = {}  # left out of the public copy (projects that are not public)

CRITERION = False
TRACE = re.compile(r"^macro-(request|execution|outcome|worker|run|host-unavailable) (.*)$", re.M)
FIELDS = re.compile(r"(\w+)=(\S+)")


def requests(stderr: str) -> list[dict]:
    """The requests of one compile in order, with their execution tuple."""
    out: list[dict] = []
    workers: set[str] = set()
    for kind, rest in TRACE.findall(stderr):
        f = dict(FIELDS.findall(rest))
        if kind == "request":
            out.append({"name": f.get("name"), "depth": f.get("depth"),
                        "budget": f.get("steps"), "id": f.get("request"),
                        # Which engine (verifier V33, V37).
                        "engines": [f.get("engine")], "runs": 0})
        elif kind == "worker":
            workers.add(f.get("request"))
        elif kind == "run" and out and "exec" not in out[-1]:
            out[-1]["runs"] += 1
        elif kind == "execution" and out and "exec" not in out[-1]:
            out[-1]["exec"] = [int(f[k]) for k in ("steps", "failure",
                                                    "function", "block",
                                                    "instruction")]
            out[-1]["engines"].append(f.get("engine"))
            out[-1]["worker"] = out[-1]["id"] in workers
        elif kind == "host-unavailable":
            # In place of an execution record: the native host could not
            # run the request (A's 864d3ad0e). A record no request owns is
            # kept as a request of its own, so it is never dropped.
            if not out or "exec" in out[-1] or "host_unavailable" in out[-1]:
                out.append({"name": None, "depth": None, "budget": None, "id": None,
                            "engines": [], "runs": 0})
            out[-1]["host_unavailable"] = f.get("reason", rest)
    return out


def host_unavailable(reqs: list[dict]) -> int:
    """Requests the native host could not run."""
    return sum(1 for r in reqs if "host_unavailable" in r)


def unfinished(run: dict, engine: str) -> list[str]:
    """Requests with no execution record (verifier V40). Only the last
    request of a run stopped early may lack one; any other is a problem,
    never a pair quietly left out of the comparison."""
    left = [k for k, r in enumerate(run["requests"]) if "exec" not in r]
    allowed = [len(run["requests"]) - 1] if run["stopped_early"] else []
    if [k for k in left if k not in allowed]:
        return [f"{engine}: {len(left)} request(s) without an execution record, first #{left[0]}"]
    return []


def wrong_engine(reqs: list[dict], engine: str) -> list[str]:
    """Requests whose records are not a run of ENGINE (verifier V33, V37):
    a request or execution naming another engine or none, an interpreter
    run under aot, or an aot execution that took a step with no worker."""
    bad = []
    for k, r in enumerate(reqs):
        if "host_unavailable" in r:
            # Not a run of any engine, even as the last request of a run
            # stopped early.
            bad.append(f"#{k} {r['name']}: native macro host unavailable ({r['host_unavailable']})")
            continue
        if "exec" not in r:
            continue  # stopped before it finished; never compared
        if r["engines"] != [engine, engine]:
            bad.append(f"#{k} {r['name']}: records name engines {r['engines']}")
        elif engine != "interpreter" and r["runs"]:
            bad.append(f"#{k} {r['name']}: interpreter run under {engine}")
        elif engine == "aot" and r["exec"][0] > 0 and not r["worker"]:
            bad.append(f"#{k} {r['name']}: aot run with steps and no macro-worker record")
    return bad


def compile_target(command, cwd, env, err_path: Path, units: set[str],
                   per_unit: int, args) -> tuple[int, bool]:
    """Run one compile, draining stderr to ERR_PATH. With UNITS, stop the
    session once each has completed args.per_unit requests or a request
    fails. Returns (exit code, stopped early)."""
    p = subprocess.Popen(command, cwd=cwd, env=env, stdout=subprocess.DEVNULL,
                         stderr=subprocess.PIPE, text=True,
                         start_new_session=True)
    lines: queue.Queue = queue.Queue()

    def drain():
        with err_path.open("w") as err:
            for line in p.stderr:
                err.write(line)
                lines.put(line)
        lines.put(None)

    reader = threading.Thread(target=drain, daemon=True)
    reader.start()
    names: dict[str, str] = {}
    done: collections.Counter = collections.Counter()
    start, stop = time.monotonic(), False
    while True:
        try:
            line = lines.get(timeout=1)
        except queue.Empty:
            line = ""
        if line is None:
            break
        if m := re.match(r"macro-request request=(\d+) .*name=(\S+)", line):
            names[m.group(1)] = m.group(2)
        elif m := re.match(r"macro-outcome request=(\d+) .*failure=(\d+)",
                           line):
            done[names.get(m.group(1), "?")] += 1
            if units and m.group(2) != "0" and env["GTI_MACRO_ENGINE"] == "aot":
                stop = True
        if units and env["GTI_MACRO_ENGINE"] == "aot" and (NT.is_native_failure(line, NT.phase7(args.gti))
                      or "procedural worker for" in line):
            stop = True
        if units and all(done[u] >= per_unit for u in units):
            stop = True
        if time.monotonic() - start > args.timeout:
            stop = True
        if stop:
            break
    if p.poll() is None:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(p.pid, sig)
            except ProcessLookupError:
                break
            try:
                p.wait(5)
                break
            except subprocess.TimeoutExpired:
                continue
    p.wait()
    reader.join(30)
    return p.returncode, stop


def run_probe(name: str, spec: dict, args) -> dict:
    root = args.out / name
    src = args.snapshots / "source" / spec["repo"]
    tree = root / "tree"
    if not tree.exists():
        shutil.copytree(src, tree, symlinks=True)
    pkg = tree / spec["package"]
    (pkg / spec["file"]).write_text(spec["source"])
    if spec["manifest"]:
        manifest = pkg / "gti.toml"
        text = manifest.read_text()
        if "[targets.quick-macros]" not in text:
            manifest.write_text(text + spec["manifest"])
    env = {k: v for k, v in os.environ.items()
           if k == "GTI_MACRO_DISABLE_CACHE"
           or not k.startswith(("GTI_MACRO_", "GTI_TEST_PROCEDURAL"))}
    result: dict = {"probe": name}
    for engine in ("interpreter", "aot"):
        env.update(GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        start = time.monotonic()
        command = [str(args.gti), "test", spec["target"], "--format", "json",
                   "--offline", "--no-cache", "--progress=never", "--color=never"]
        with H.shared():
            code, stopped = compile_target(
                command, pkg, env, root / f"{engine}.err",
                spec["units"], spec.get("per_unit", args.per_unit), args)
        text = (root / f"{engine}.err").read_text()
        again = None
        if H.host_records(text):
            # Verifier V44: the same run once more alone; host-unavailable
            # again is a fault ("native did not finish").
            alone = root / f"{engine}.alone.err"
            again = H.rerun_alone(lambda: (compile_target(
                command, pkg, env, alone, spec["units"],
                spec.get("per_unit", args.per_unit), args), alone.read_text())[1],
                f"{name} {engine}")
        result[engine] = {"exit": code, "stopped_early": stopped,
                          "seconds": round(time.monotonic() - start, 1),
                          "requests": requests(text),
                          "refused": any(NT.is_native_failure(l, NT.phase7(args.gti)) for l in text.splitlines()),
                          "lost": "procedural worker for" in text,
                          "host_again": again}
    i, n = result["interpreter"], result["aot"]
    problems = [f"{e} not run: {w[0]} ({len(w)} requests)"
                for e in ("interpreter", "aot")
                if (w := wrong_engine(result[e]["requests"], e))]
    problems += [f"{e}: native did not finish (host unavailable again when rerun alone)"
                 for e in ("interpreter", "aot") if result[e].get("host_again")]
    if i["exit"]:
        problems.append(f"interpreter run exited {i['exit']}")
    if i["exit"] and i["stopped_early"]:
        problems.pop()
    if n["exit"] and not n["stopped_early"]:
        problems.append(f"native run exited {n['exit']}")
    if n["refused"]:
        problems.append("native refused a request up front")
    if n["lost"]:
        problems.append("a native worker was lost")
    # Verifier V40: a request with no execution record is never dropped
    # quietly; only the last request of a run stopped early may lack one.
    for e, x in (("interpreter", i), ("aot", n)):
        problems += unfinished(x, e)
    ri = [(r["name"], r.get("exec")) for r in i["requests"]]
    rn = [(r["name"], r.get("exec")) for r in n["requests"]
          if "exec" in r]
    ri = [r for r in ri if r[1] is not None]
    if CRITERION:
        # PROFILE=native (owner decision 2026-12-20): the failure kind of
        # each request, not its steps or position; a native completion of a
        # request the interpreter refused with 1 or 2 is an improvement.
        ri = [(name, e[1]) for name, e in ri]
        rn = [(name, e[1]) for name, e in rn]
        better = [k for k in range(min(len(ri), len(rn)))
                  if ri[k][0] == rn[k][0] and ri[k][1] in (1, 2) and rn[k][1] == 0]
        result["improvements"] = [ri[k][0] for k in better]
        # G4 (verifier V58): no ordinary program checks these values: each
        # improvement is UNCHECKED and blocks.
        problems += [f"UNCHECKED improvement: native completes request #{k} ({ri[k][0]}) over "
                     f"interpreter failure {ri[k][1]} with no value check" for k in better]
        for k in better:
            rn[k] = ri[k]
    common = min(len(ri), len(rn))
    if n["stopped_early"] or i["stopped_early"]:
        ri, rn = ri[:common], rn[:common]
    if ri != rn:
        first = next((k for k in range(min(len(ri), len(rn)))
                      if ri[k] != rn[k]), min(len(ri), len(rn)))
        problems.append(f"requests differ from #{first}: interpreter "
                        f"{ri[first:first + 1]} native {rn[first:first + 1]} "
                        f"({len(ri)} vs {len(rn)} requests)")
    # Only the requests both engines completed are compared; every named
    # unit must be among them, so a side that never reached a unit fails.
    result["compared"] = min(len(ri), len(rn))
    result["interpreter_requests"] = len(ri)
    result["native_requests"] = len(rn)
    seen = {name for name, _ in ri[:result["compared"]]}
    seen_n = {name for name, _ in rn[:result["compared"]]}
    missing = spec["units"] - (seen & seen_n)
    if missing:
        problems.append(f"compared requests never reach {sorted(missing)} "
                        f"(interpreter {sorted(spec['units'] - seen)}, "
                        f"native {sorted(spec['units'] - seen_n)})")
    result["units"] = sorted(seen & seen_n)
    result["problems"] = problems
    return result


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--gti", type=Path, required=True)
    p.add_argument("--snapshots", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--jobs", type=int, default=3)
    p.add_argument("--timeout", type=int, default=600)
    p.add_argument("--per-unit", type=int, default=1,
                   help="native requests per named unit before stopping")
    p.add_argument("--only", nargs="*", default=[])
    p.add_argument("--criterion", action="store_true",
                   help="PROFILE=native: compare failure kinds per request (criterion.py)")
    args = p.parse_args()
    global CRITERION
    CRITERION = args.criterion
    if not args.gti.is_absolute():
        p.error("--gti must be absolute")
    args.out.mkdir(parents=True, exist_ok=True)
    chosen = {k: v for k, v in PROBES.items()
              if not args.only or k in args.only}
    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(lambda kv: run_probe(kv[0], kv[1], args),
                                chosen.items()))
    report = {"gti": str(args.gti), "seconds": round(time.monotonic() - start, 1),
              "results": results}
    (args.out / "report.json").write_text(json.dumps(report, indent=1))
    bad = 0
    for r in results:
        status = "ok" if not r["problems"] else "FAIL"
        bad += bool(r["problems"])
        print(f"{r['probe']}: {status}; {r['compared']} requests compared "
              f"(interpreter {r['interpreter_requests']}, native "
              f"{r['native_requests']}); units {r['units']}; "
              f"interpreter {r['interpreter']['seconds']} s, native "
              f"{r['aot']['seconds']} s")
        for line in r["problems"]:
            print(f"    {line}")
    hu = sum(host_unavailable(r[e]["requests"]) for r in results for e in ("interpreter", "aot"))
    print(f"host-unavailable records: {hu}; {H.counts()}")
    print(f"total {report['seconds']} s")
    return 1 if bad or hu else 0


if __name__ == "__main__":
    sys.exit(main())
