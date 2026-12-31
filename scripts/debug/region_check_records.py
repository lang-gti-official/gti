#!/usr/bin/env python3
"""Whether the lifetime check could use what an earlier build recorded.

Builds each project, then edits one function after another and builds again.
With the word `records` a build judges the whole program and, when only
function bodies differ, also the part that the edit compiles, with the recorded
rows in place of the rest. This compares them: each body has to get the same
verdict, row and constraints in both, and each body that the edit left out has
to be as the build before recorded it.

Before the first build, each function to edit gets a call of one that stores its
second argument in its first. The first edit adds an empty block. The second
makes the call hand over a local's borrow, for which the first argument has no
room. Only the row of the callee, which is not compiled again, says so, and
today's compiler does not notice, so the build goes on. Both analyses have to
reject the function for the same reasons. Then the edit is taken back, and the
records of the rejected program must not leave a trace.

    region_check_records.py GTI [--edits N] PROJECT...

A PROJECT is a directory with a gti.toml. Exit status 1 means that a record was
wrong, 2 that no edited build used one, or none that breaks a rule did.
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

# The reports stand beside the earlier checker, which has to be asked for.
os.environ.setdefault("GTI_NATIVE_BORROW_CHECK", "0")

RECORD = re.compile(
    r"region-check (part )?record: (\w+) (.*) row=(.*)"
    r" constraints=(\w+) errors=(\w+) name=(.*)$"
)
REUSED = re.compile(r"region-check reused: (.*) row=(.*) name=(.*)$")
FUNCTION = re.compile(r"^(?!namespace|class|struct|enum|union|interface|extern)"
                      r"\w[^;={}]*\)[^;={}()]*\{$")
HEAD = re.compile(r"^(export\s+)?(import|module)\b.*;")
# Declared in every file before the first build, so that the edits change
# nothing but the body of a function. A build uses the row of `region_store`
# after them, because it does not compile the function again.
PROBE = """
struct RegionProbe<lifetime a> {
  int&<a> value;
  RegionProbe(int&<a> input) : value(input) {}
};
int region_start = 1;
void region_store(mut std::vector<RegionProbe>& all, RegionProbe one) { all.push_back(one); }
"""
IMPORT = "import std.vector;\n"
CALL = (
    "{{ int region_local = 1; mut std::vector<RegionProbe<static>> region_held{{}};"
    " region_store(region_held, RegionProbe({})); }}\n"
)
EMPTY = "{}\n"
RIGHT = CALL.format("region_start")
WRONG = CALL.format("region_local")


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
            side[row[7]] = (row[2], row[4], row[5], row[6])
            found[-1].what[row[7]] = row[3]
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
            other[:2] != row[:2]
            or (row[0] == "accepted" and other != row)
            or other[3] != row[3]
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

            for path in {path for path, _ in places(root)}:
                lines = path.read_text().splitlines(keepends=True)
                heads = [i for i, line in enumerate(lines) if HEAD.match(line)]
                probe = PROBE if IMPORT in lines else IMPORT + PROBE
                lines.insert(heads[-1] + 1 if heads else 0, probe)
                path.write_text("".join(lines))
            candidates = places(root)
            step = max(1, len(candidates) // max(1, options.edits))
            # From the end, because an edit moves what follows it in the file.
            chosen = candidates[::step][: options.edits][::-1]
            for path, line in chosen:
                lines = path.read_text().splitlines(keepends=True)
                lines.insert(line, RIGHT)
                path.write_text("".join(lines))
            status, text = build()
            if status:
                error = next((l for l in text.splitlines() if "error" in l), "")
                print(f"{project.name}: does not build: {error}")
                total["projects that do not build"] += 1
                continue
            count = Counter()
            known = programs(text)

            def check(kind: str) -> list[Program] | None:
                """Builds after an edit, and compares."""
                nonlocal known, wrong
                before: dict[str, set] = {}
                for program in known:
                    for name, row in program.whole.items():
                        before.setdefault(name, set()).add(row[2])
                status, text = build()
                if status:
                    count[f"{kind} edits that do not build"] += 1
                    error = next((l for l in text.splitlines() if "error[" in l), "")
                    print(f"  a {kind} edit does not build: {error}")
                    return None
                known = programs(text)
                used = [p for p in last_rounds(known) if p.part]
                count[f"{kind} edits"] += 1
                count[f"{kind} edits with a record"] += bool(used)
                for program in used:
                    count["compiled"] += len(program.part)
                    count["reused"] += len(program.reused)
                    for name, row in program.reused.items():
                        verdict = program.whole.get(name, ("not in the program",))[0]
                        what = "with a row" if row != "?" else f"without, {verdict}"
                        count[f"reused {what}"] += 1
                        if verdict == "accepted" and row == "?":
                            print(f"  no row for {program.what[name]}")
                    for what in compare(program, before):
                        print(f"  WRONG {project.name}, {kind} edit: {what}")
                        wrong += 1
                return used

            def judged(
                rounds: list[Program], side: str, verdict: str = "rejected"
            ) -> set[str]:
                return {
                    name
                    for program in rounds
                    for name, row in getattr(program, side).items()
                    if row[0] == verdict
                }

            for path, _ in chosen:
                # The last call that no edit has marked yet.
                lines = path.read_text().splitlines(keepends=True)
                line = max(
                    i
                    for i, text in enumerate(lines)
                    if text == RIGHT and lines[i - 1] != EMPTY
                )
                edited = [*lines[:line], EMPTY, *lines[line:]]
                path.write_text("".join(edited))
                if check("empty") is None:
                    path.write_text("".join(lines))
                    continue
                already = judged(known, "whole")
                doubted = judged(known, "whole", "unsupported")
                broken = [*lines[:line], EMPTY, WRONG, *lines[line + 1 :]]
                path.write_text("".join(broken))
                used = check("wrong")
                if used is not None:
                    # Nothing calls a function that has no body in the program.
                    new = judged(known, "whole") - already
                    count["wrong edits with a reused callee"] += any(
                        what.startswith("region_store ")
                        for program in used
                        for name, what in program.what.items()
                        if program.reused.get(name, "?") != "?"
                    )
                    count["rejected by the whole program"] += len(new)
                    count["unsupported in the whole program"] += len(
                        judged(known, "whole", "unsupported") - doubted
                    )
                    if used:
                        count["rejected from records"] += len(
                            new & judged(used, "part")
                        )
                        for name in new - judged(used, "part"):
                            print(f"  WRONG {project.name}: a record hides an error")
                            wrong += 1
                path.write_text("".join(edited))
                if check("restoring") is not None:
                    for name in judged(known, "whole") ^ already:
                        print(f"  WRONG {project.name}: an error outlives its edit")
                        wrong += 1
            total += count
            print(f"{project.name}: " + ", ".join(f"{k} {v}" for k, v in count.items()))
    print("total: " + ", ".join(f"{k} {v}" for k, v in total.items()))
    print(f"wrong records: {wrong}")
    if wrong:
        return 1
    return 0 if total["reused"] and total["wrong edits with a reused callee"] else 2


if __name__ == "__main__":
    sys.exit(main())
