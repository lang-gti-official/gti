#!/usr/bin/env python3
"""Whether the lifetime check could use what an earlier build recorded.

Builds each project, then edits one function after another and builds again.
With the word `records` a build judges the whole program and, when only
function bodies differ, also the part that the edit compiles, with the recorded
rows in place of the rest. This compares them: each body has to get the same
verdict, row and constraints in both, and each body that the edit left out has
to be as the build before recorded it.

    region_check_records.py GTI [--edits N] PROJECT...

A PROJECT is a directory with a gti.toml. Exit status 1 means that a record was
wrong, 2 that no edited build used one.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

RECORD = re.compile(
    r"region-check (part )?record: (\w+) (.*) row=(.*)"
    r" constraints=(\w+) name=(.*)$"
)
REUSED = re.compile(r"region-check reused: (.*) row=(.*) name=(.*)$")
FUNCTION = re.compile(r"^(?!namespace|class|struct|enum|union|interface|extern)"
                      r"\w[^;={}]*\)[^;={}()]*\{$")


class Program:
    """One analysis of everything, and the part that was compiled, if not all."""

    def __init__(self):
        self.whole: dict[str, tuple] = {}
        self.part: dict[str, tuple] = {}
        self.reused: dict[str, str] = {}
        self.what: dict[str, str] = {}


def programs(text: str) -> list[Program]:
    found = [Program()]
    for line in text.splitlines():
        if line.startswith("region-check total") and found[-1].whole:
            found.append(Program())
        if row := RECORD.match(line):
            side = found[-1].part if row[1] else found[-1].whole
            side[row[6]] = (row[2], row[4], row[5])
            found[-1].what[row[6]] = row[3]
        elif row := REUSED.match(line):
            found[-1].reused[row[3]] = row[2]
            found[-1].what[row[3]] = row[1]
    return found


def last_rounds(found: list[Program]) -> list[Program]:
    """Without the rounds that a build repeated to compile more bodies."""
    return [
        program
        for program, later in zip(found, [*found[1:], Program()])
        if not program.part.keys() < later.part.keys()
    ]


def places(root: Path) -> list[tuple[Path, int]]:
    """The first line of each function's body, as far as a pattern can tell."""
    found = []
    for path in sorted(root.rglob("*.gti")):
        if path.is_file() and "build" not in path.relative_to(root).parts:
            for index, line in enumerate(path.read_text().splitlines()):
                if FUNCTION.match(line):
                    found.append((path, index + 1))
    return found


def compare(program: Program, before: dict[str, set]) -> list[str]:
    wrong = []
    for name, row in program.part.items():
        # A whole program may no longer reach what the edit still compiles.
        # What the solver was given matters only where its answer is kept.
        if (other := program.whole.get(name)) and (
            other[:2] != row[:2] or (row[0] == "accepted" and other != row)
        ):
            wrong.append(f"compiled {program.what[name]}: {row}, the whole program {other}")
    for name, row in program.reused.items():
        if not (other := program.whole.get(name)):
            continue
        if row == "?":
            continue  # It would be judged again.
        if other[1] != row:
            wrong.append(f"reused {program.what[name]}: {row}, the whole program {other[1]}")
        if name in before and other[2] not in before[name]:
            wrong.append(f"reused {program.what[name]}: its constraints changed")
    return wrong


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gti", type=Path)
    parser.add_argument("projects", nargs="+", type=Path)
    parser.add_argument("--edits", type=int, default=4)
    options = parser.parse_args()
    gti = options.gti.resolve()
    wrong = 0
    total = Counter()
    for project in options.projects:
        with tempfile.TemporaryDirectory(prefix="region-records-") as place:
            root = Path(place, "project")
            shutil.copytree(project, root, symlinks=True)
            environment = dict(
                os.environ,
                HOME=place,
                XDG_CACHE_HOME=str(Path(place, "cache")),
                GTI_REGION_CHECK="all,records",
            )

            def build() -> tuple[int, str]:
                done = subprocess.run(
                    [gti, "build", "--verbose"],
                    cwd=root,
                    env=environment,
                    capture_output=True,
                    text=True,
                    errors="replace",
                    timeout=900,
                )
                return done.returncode, done.stderr

            status, text = build()
            if status:
                print(f"{project.name}: does not build")
                total["projects that do not build"] += 1
                continue
            count = Counter()
            known = programs(text)
            candidates = places(root)
            step = max(1, len(candidates) // max(1, options.edits))
            # From the end, because an edit moves what follows it in the file.
            for path, line in reversed(candidates[::step][: options.edits]):
                before: dict[str, set] = {}
                for program in known:
                    for name, row in program.whole.items():
                        before.setdefault(name, set()).add(row[2])
                lines = path.read_text().splitlines(keepends=True)
                lines.insert(line, "{}\n")
                path.write_text("".join(lines))
                status, text = build()
                if status:
                    count["edits that do not build"] += 1
                    del lines[line]
                    path.write_text("".join(lines))
                    continue
                known = programs(text)
                used = [p for p in last_rounds(known) if p.part]
                count["edits"] += 1
                count["edits with a record"] += bool(used)
                for program in used:
                    count["compiled"] += len(program.part)
                    count["reused"] += len(program.reused)
                    for name, row in program.reused.items():
                        judged = program.whole.get(name, ("not in the program",))[0]
                        kind = "with a row" if row != "?" else f"without, {judged}"
                        count[f"reused {kind}"] += 1
                        if judged == "accepted" and row == "?":
                            print(f"  no row for {program.what[name]}")
                    for what in compare(program, before):
                        print(f"  WRONG {project.name}: {what}")
                        wrong += 1
            total += count
            print(f"{project.name}: " + ", ".join(f"{k} {v}" for k, v in count.items()))
    print("total: " + ", ".join(f"{k} {v}" for k, v in total.items()))
    print(f"wrong records: {wrong}")
    if wrong:
        return 1
    return 0 if total["reused"] else 2


if __name__ == "__main__":
    sys.exit(main())
