#!/usr/bin/env python3
"""Compare installed GTI project builds with and without RFC 0021 inspection."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
from statistics import median
import subprocess
import tempfile
import time


EXAMPLES = Path(__file__).resolve().parents[3] / "examples"
# Every edit must reach the final executable, in either checker mode.
PROJECTS = ("transit-planner", "module-system", "window-factory")


def fingerprint(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(compiler, work, compare, log):
    env = os.environ.copy()
    for name in ("GTI_REGION_CHECK", "GTI_STDLIB", "GTI_STDLIB_ROOT", "GTI_STDLIB_PATH",
                 "GTI_RUNTIME_INCLUDE", "GTI_RUNTIME_LIBRARY", "GTI_NATIVE_BORROW_CHECK"):
        env.pop(name, None)
    if compare:
        env["GTI_REGION_CHECK"] = "1"
    start = time.perf_counter_ns()
    result = subprocess.run([compiler, "build"], cwd=work, env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=300)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    log.write_bytes(result.stdout)
    output = result.stdout.decode(errors="replace")
    if result.returncode:
        raise RuntimeError(f"build failed, see {log}: {output[-600:]}")
    reports = re.findall(r"region-check summary: (.+?) time-us=", output)
    totals = re.findall(r"region-check total: (.+?) instructions=", output)
    if bool(reports) != compare or len(reports) != len(totals):
        raise RuntimeError(f"wrong checker mode or missing coverage, see {log}")
    return dict(ms=elapsed, summaries=reports, totals=totals,
                hit="hit; restoring executable" in output)


def measure(name, source, edit, compilers, runs, out, execute):
    records = []
    cases = [(mode, label) for mode in ("default", "comparison")
             for label in compilers]
    expected = {}
    for index in range(runs + 1):
        for mode, label in cases[index % 4:] + cases[:index % 4]:
            with tempfile.TemporaryDirectory() as temp:
                work = Path(temp) / name
                shutil.copytree(source, work, ignore=shutil.ignore_patterns(
                    ".git", "build", ".gti-cache"))
                path = work / "src/main.gti"
                text = path.read_text()
                if text.count(edit[0]) != 1 or edit[0] == edit[1]:
                    raise ValueError(f"expected one distinct edit in {path}")
                for operation in ("clean", "unchanged", "edit"):
                    if operation == "edit":
                        path.write_text(text.replace(*edit))
                    log = out / f"{name}-{index}-{mode}-{label}-{operation}.log"
                    sample = build(compilers[label], work, mode == "comparison", log)
                    # The comparison checker must judge the bodies even on a
                    # no-op build. Verify equivalent coverage before timing wins.
                    key = mode, operation
                    evidence = sample["summaries"], sample["totals"], sample["hit"]
                    if expected.setdefault(key, evidence) != evidence:
                        raise RuntimeError(f"coverage/cache mismatch, see {log}")
                    if mode == "comparison" and sample["hit"]:
                        raise RuntimeError(f"comparison reused an executable, see {log}")
                    if execute:
                        if sample["hit"] != (mode == "default" and operation == "unchanged"):
                            raise RuntimeError(f"unexpected cache behavior, see {log}")
                        binary, = (work / "build/gti/dev").glob("*/" + name)
                        program = subprocess.run([binary], cwd=work, capture_output=True, timeout=30)
                        if program.returncode != (7 if operation == "edit" else 0):
                            raise RuntimeError(f"incorrect executable after {operation}, see {log}")
                        output = program.stdout, program.stderr
                        if expected.setdefault("output", output) != output:
                            raise RuntimeError(f"changed program output, see {log}")
                    records.append(dict(project=name, iteration=index, mode=mode,
                                        compiler=label, operation=operation, **sample))
    for mode in ("default", "comparison"):
        for operation in ("clean", "unchanged", "edit"):
            row = [name, mode, operation]
            for label in compilers:
                values = [s["ms"] for s in records if s["iteration"] and
                          (s["mode"], s["operation"], s["compiler"]) ==
                          (mode, operation, label)]
                row.append(f"{median(values):.1f} [{min(values):.1f}, {max(values):.1f}]")
            print(*row, flush=True)
    return records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--projects", type=Path, help="JSON list of trusted standalone projects")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    compilers = {key: getattr(args, key).resolve(strict=True)
                 for key in ("baseline", "candidate")}
    args.output.mkdir(parents=True, exist_ok=False)
    projects = (json.loads(args.projects.read_text()) if args.projects else
                [dict(path=str(EXAMPLES / name), edit=["return 0;", "return 7;"])
                 for name in PROJECTS])
    data = dict(platform=platform.platform(), machine=platform.machine(),
                compilers={k: dict(path=str(v), sha256=fingerprint(v))
                           for k, v in compilers.items()}, projects=projects, samples=[])
    print("Project checker operation baseline_ms [min, max] candidate_ms [min, max]")
    for project in projects:
        source = Path(project["path"]).resolve(strict=True)
        data["samples"] += measure(source.name, source, project["edit"], compilers,
                                   args.runs, args.output, args.projects is None)
        (args.output / "samples.json").write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
