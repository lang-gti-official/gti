#!/usr/bin/env python3
"""Looks for programs whose made syntax is freed before the compiler has read it.

Macros, reflection and `constexpr for` make source that no file contains. HIR points into it, so
`SemanticModel::madeSyntax()` has to name everything that owns such source. A missing owner shows only
as a crash, and often only by luck. This compiles every test and example that makes source, with debug
information and with freed memory overwritten, and reports the compiler's crashes. An error message is
no finding: many of these programs are tests of one.

    python3 scripts/debug/made_syntax_sweep.py build-release/gti --jobs 3

It takes about a quarter of an hour. It exits with 1 if the compiler crashed or hung on any program.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ("tests/ui", "tests/project", "examples")
MAKES_SYNTAX = re.compile(r"#macro|\w!\s*[({\[]|for\s+constexpr|constexpr\s+for|std::meta|std\.meta")
PART = re.compile(r"^// --- (\S+)[ \t]*\n", re.M)
# Freed memory gets a pattern, on macOS and with glibc.
SCRIBBLE = {"MallocScribble": "1", "MallocPreScribble": "1", "MALLOC_PERTURB_": "165"}


def programs(sources: list[Path], given: list[str]) -> list[Path]:
    files = [Path(name).resolve() for name in given] or [
        path for source in sources for path in sorted(source.rglob("*.gti"))]
    return [path for path in files if MAKES_SYNTAX.search(path.read_text(errors="replace"))]


def entry(path: Path, work: Path) -> Path:
    """The file to compile. A test of several files is written out below `work`."""
    parts = PART.split(path.read_text(errors="replace"))
    if len(parts) == 1:
        return path
    names = parts[1::2]
    for name, text in zip(names, parts[2::2]):
        target = (work / name).resolve()
        if work.resolve() not in target.parents:
            raise ValueError(f"{path}: {name} is outside the test")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text)
    sources = [name for name in names if name.endswith(".gti")]
    return work / next((name for name in sources if Path(name).name == "main.gti"), (sources or names)[0])


def outcome(code: int, output: str) -> str | None:
    """What went wrong with the compiler itself, if anything did."""
    if code < 0:
        return f"killed by {signal.Signals(-code).name}"
    if code >= 128:
        return f"exit {code}"
    return "stack dump" if "Stack dump" in output else None


def check(compiler: Path, path: Path, seconds: int) -> str | None:
    with tempfile.TemporaryDirectory(prefix="gti-made-syntax-") as directory:
        work = Path(directory)
        command = [str(compiler), str(entry(path, work / "source")), "-g", "-O0", "-o", str(work / "program")]
        try:
            result = subprocess.run(command, cwd=ROOT, env={**os.environ, **SCRIBBLE}, timeout=seconds,
                                    capture_output=True, text=True, errors="replace")
        except subprocess.TimeoutExpired:
            return f"over {seconds} s"
        return outcome(result.returncode, result.stdout + result.stderr)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("files", nargs="*", help="programs instead of all tests and examples")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=240, help="seconds for one program")
    options = parser.parse_args()
    compiler = options.compiler.resolve()
    if not os.access(compiler, os.X_OK):
        parser.error(f"no compiler at {compiler}")
    found = programs([ROOT / source for source in SOURCES], options.files)
    if not found:
        parser.error("no program makes syntax")
    crashes = 0
    with ThreadPoolExecutor(options.jobs) as pool:
        for path, problem in zip(found, pool.map(lambda each: check(compiler, each, options.timeout), found)):
            if problem:
                crashes += 1
                print(f"{path}: {problem}", flush=True)
    print(f"{len(found)} programs, {crashes} crashes")
    return 1 if crashes else 0


if __name__ == "__main__":
    sys.exit(main())
