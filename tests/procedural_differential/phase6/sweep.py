#!/usr/bin/env python3
"""Step limits over the carrier matrix (RFC 0020 Phase 6, finding G5-1).

    sweep.py GTI OUT --matrix FILE [--jobs J] [--shard I/N] [--only CELL...]
    sweep.py --cover GTI FILE DIR...

FILE is tests/slow/project/procedural_value_carriers/run.py, whose cells and
rules for equal outcomes are used as they are. Its own --sweep counts limits
from 1 to the macro's steps, but a limit also pays for what the request
spends before the macro runs (about 20 steps), so the last steps are never
the ones that stop it. Here every cell that both engines run is compiled at

  the last three limits that stop the macro, and the one after them
  four limits spread over the rest, at a phase of the cell's own, so that
  2,900 cells stop in many different operations

on the interpreter and native, nothing saved. Exit 1 on any difference and
on a cell no limit stopped. --cover requires every cell of FILE exactly
once, in clean shards from this compiler and this FILE."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
import types
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

LIMIT = 1000000


def load(matrix: Path) -> types.SimpleNamespace:
    """The matrix's functions, without running it."""
    text = matrix.read_text()
    assert text.endswith("\n\nmain()\n"), matrix
    space = {"__name__": "matrix"}
    exec(compile(text.removesuffix("main()\n"), str(matrix), "exec"), space)
    return types.SimpleNamespace(**{n: space[n] for n in ("cells", "program", "engine", "agree", "exhausted")})


def limits(offset: int, top: int, phase: int) -> list[int]:
    """offset + k stops a macro of top steps after k steps, for k < top."""
    every = max(1, top // 4)
    return sorted(offset + k for k in {*range(max(0, top - 3), top + 1), *range(phase % every, top, every)})


def before(gti: str, where: Path) -> int | None:
    """The steps the request spends before the macro runs."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTI_") or k == "GTI_COMPILER_VALIDATION"}
    env.update(GTI_MACRO_ENGINE="interpreter", GTI_MACRO_DISABLE_REPLAY="1", GTI_MACRO_DISABLE_CACHE="1", GTI_TRACE_MACRO_UNITS="1")
    p = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull, "--constexpr-steps", str(LIMIT)], cwd=where, env=env,
                       capture_output=True, text=True, timeout=300)
    left = re.findall(r"(?m)^macro-request .*\bsteps=(\d+)", p.stderr)
    return LIMIT - int(left[0]) if len(left) == 1 else None


def one(m: types.SimpleNamespace, gti: str, out: Path, item: tuple) -> dict:
    carrier, kind, data = item
    where = out / f"{carrier}.{kind}"
    where.mkdir(parents=True)
    (where / "library.gti").write_text(m.program(carrier, kind, data))
    (where / "main.gti").write_text('import "library.gti";\nint main() { return choose!({42}); }\n')
    full = m.engine(gti, where, "interpreter", LIMIT)
    native = m.engine(gti, where, "aot", LIMIT)
    # The matrix itself judges these; without an equal run there is nothing to stop.
    if len(full[0]) != 1 or full != native:
        return {"swept": 0, "skipped": "no equal execution"}
    offset, top = before(gti, where), int(re.match(r"steps=(\d+)", full[0][0])[1])
    if offset is None:
        return {"swept": 0, "why": ["cannot place the step limits: not exactly one request"]}
    why, stopped, chosen, ran = [], 0, limits(offset, top, zlib.crc32(where.name.encode())), {}
    for limit in chosen:
        left, right = m.engine(gti, where, "interpreter", limit), m.engine(gti, where, "aot", limit)
        stopped += left != full
        ran[limit] = left
        if not m.agree(left, right) and not m.exhausted(left, right):
            why.append(f"limit {limit} (macro step {limit - offset} of {top}): interpreter {str(left)[:300]} native {str(right)[:300]}")
    if not stopped:
        why.append("no limit stopped it")
    # The limits are placed right: one step less stops the macro at its last step, the full cost lets it end.
    last = re.match(r"steps=(\d+)", (ran[offset + top - 1][0] or [""])[0]) if ran[offset + top - 1] != full else None
    if ran[offset + top] != full or not last or top - int(last[1]) > 1:
        why.append(f"limits misplaced: at {offset + top - 1} {str(ran[offset + top - 1])[:200]}, at {offset + top} not the full run")
    return {"swept": len(chosen), "stopped": stopped, "offset": offset, "steps": top, "why": why}


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def cover(gti: Path, matrix: Path, dirs: list[Path]) -> list[str]:
    """Why the shards are not the whole matrix exactly once."""
    why, seen = [], []
    for d in dirs:
        if not (d / "report.json").exists():
            why.append(f"{d}: no report")
            continue
        r = json.loads((d / "report.json").read_text())
        if (r["gti_sha256"], r["matrix_sha256"]) != (sha(gti), sha(matrix)):
            why.append(f"{d}: another compiler or matrix")
        why += [f"{d}: {n} has a finding" for n, c in r["report"].items() if c.get("why")]
        seen += r["report"]
    table = [f"{c[0]}.{c[1]}" for c in load(matrix).cells()]
    if sorted(seen) != sorted(table):
        why.append(f"{len(seen)} cells, {len(set(seen))} of them different, not the matrix's {len(table)} once each")
    return why


def main() -> int:
    if sys.argv[1:2] == ["--cover"]:
        gti, matrix, *dirs = map(Path, sys.argv[2:])
        why = cover(gti, matrix, dirs)
        for w in why[:20]:
            print(f"BLOCK {w}")
        skipped = sum(c.get("skipped") is not None for d in dirs if (d / "report.json").exists()
                      for c in json.loads((d / "report.json").read_text())["report"].values())
        print(f"sweep: {len(dirs)} shards, {skipped} cells skipped for no equal execution{': blocks' if why else ': whole matrix exactly once'}")
        return 1 if why else 0
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("gti", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--matrix", type=Path, required=True)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--shard", default="1/1")
    ap.add_argument("--only", nargs="*")
    a = ap.parse_args()
    gti, out, start, m = str(a.gti.resolve()), a.out.resolve(), time.monotonic(), load(a.matrix)
    out.mkdir(parents=True)
    index, count = map(int, a.shard.split("/"))
    assert 1 <= index <= count, a.shard
    table = [c for c in m.cells() if not a.only or f"{c[0]}.{c[1]}" in a.only]
    chosen = [c for n, c in enumerate(table) if n % count == index - 1]

    def run(c: tuple) -> tuple[str, dict]:
        try:
            return f"{c[0]}.{c[1]}", one(m, gti, out / "cells", c)
        except Exception as e:  # noqa: BLE001 - one cell must not hide the others
            return f"{c[0]}.{c[1]}", {"swept": 0, "why": [f"{type(e).__name__}: {e}"]}

    with ThreadPoolExecutor(a.jobs) as ex:
        report = dict(ex.map(run, chosen))
    bad = {n: r["why"] for n, r in report.items() if r.get("why")}
    for n, why in bad.items():
        print(f"BLOCK {n}: {'; '.join(why)[:900]}")
    swept = sum(bool(r["swept"]) for r in report.values())
    if not swept:
        bad["nothing"] = ["no cell was swept"]
    (out / "report.json").write_text(json.dumps({"gti_sha256": sha(a.gti), "matrix_sha256": sha(a.matrix), "shard": a.shard, "cells": len(table), "report": report}, indent=1))
    print(f"sweep: {swept} of {len(report)} cells, {sum(r.get('skipped') is not None for r in report.values())} skipped for no equal execution, "
          f"{sum(r['swept'] for r in report.values())} limits, "
          f"{sum(r.get('stopped', 0) for r in report.values())} stopped the macro, {time.monotonic() - start:.0f}s at {a.jobs} jobs: "
          f"{f'{len(bad)} BLOCKS' if bad else 'clean'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
