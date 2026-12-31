#!/usr/bin/env python3
"""Whether the lifetime check leaves a build as it is.

Builds each project three times in one place: twice without the check, which
shows what differs by itself, and once with it. Each time it builds, adds a
function to one source file, and builds again. Then it compares the exit
status, the messages other than progress and the check's own, and every file
that the builds leave, the cache with its keys included.

    region_check_same_build.py GTI [--setting WORDS] PROJECT...

With --verdicts it also compares what the check says inside the build's own
analysis with what it says in an analysis of its own (the word `second`).

A PROJECT is a directory with a gti.toml or a gti.work. Exit status 1 means
that the check changed something or that the verdicts differ, 2 that no project
could be compared.
"""

import argparse
import hashlib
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

OWN = re.compile(
    r"^(region-check|past-refusal|beside-error)\b"
    r"|^  (error|unsupported|through|callers must)|^    through "
)
TIME = re.compile(r"\d+(\.\d+)? ?(ms|s)\b")
BODY = re.compile(r"region-check body (.*) \[\d+ \d+\]: (\w+)")
# A package that needs no build is built all the same, to be judged.
PROGRESS = re.compile(r"^ *[A-Z][a-z]+  \S")
EDIT = "\nint regionCheckEdit(int by) { return by + 1; }\n"


def files(root: Path) -> dict[str, str]:
    found = {}
    for path in sorted(root.rglob("*")):
        name = str(path.relative_to(root))
        if path.is_symlink():
            found[name] = "link " + os.readlink(path)
        elif path.is_file():
            found[name] = hashlib.sha256(path.read_bytes()).hexdigest()
        else:
            found[name] = "directory"
    return found


def verdicts(text: str) -> Counter:
    found = Counter()
    for line in text.splitlines():
        if body := BODY.match(line):
            found[re.sub(r"closure \d+", "closure", body[1]), body[2]] += 1
        elif "NOT JUDGED" in line:
            found["", line] += 1
    return found


class Build:
    """One build, an edit and a second build, in the same place each time."""

    def __init__(self, gti: Path, project: Path, setting: str | None, place: Path):
        if place.exists():
            shutil.rmtree(place)
        root = place / "project"
        shutil.copytree(project, root, symlinks=True)
        home = place / "home"
        home.mkdir()
        environment = {
            key: value
            for key, value in os.environ.items()
            if not key.startswith("GTI_REGION")
        }
        environment.update(
            HOME=str(home), XDG_CACHE_HOME=str(home / "cache"), TMPDIR=str(home)
        )
        if setting:
            environment["GTI_REGION_CHECK"] = setting
        self.things: dict[str, object] = {}
        self.verdicts: list[Counter] = []
        self.judged = False
        for step in ("cold", "warm"):
            if step == "warm":
                # A link can point at something that the copy does not have.
                mains = sorted(
                    (path for path in root.rglob("main.gti") if path.is_file()),
                    key=lambda path: len(path.parts),
                )
                if not mains:
                    break
                with mains[0].open("a") as source:
                    source.write(EDIT)
            done = subprocess.run(
                [gti, "build"],
                cwd=root,
                env=environment,
                capture_output=True,
                text=True,
                errors="replace",
                timeout=600,
            )
            self.judged |= "region-check total" in done.stderr
            self.verdicts.append(verdicts(done.stderr))
            self.things[f"{step} exit"] = done.returncode
            self.things[f"{step} output"] = done.stdout
            self.things[f"{step} messages"] = [
                TIME.sub("TIME", line)
                for line in done.stderr.splitlines()
                if not OWN.match(line) and not PROGRESS.match(line)
            ]
            for name, value in files(place).items():
                self.things[f"{step} file {name}"] = value


def differences(a: Build, b: Build) -> set[str]:
    keys = a.things.keys() | b.things.keys()
    return {key for key in keys if a.things.get(key) != b.things.get(key)}


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("gti", type=Path)
    parser.add_argument("--setting", default="all")
    parser.add_argument("--verdicts", action="store_true")
    parser.add_argument("projects", nargs="+", type=Path)
    options = parser.parse_args()
    gti = options.gti.resolve()
    compared = changed = disagree = 0
    with tempfile.TemporaryDirectory() as scratch:
        place = Path(scratch).resolve() / "build"
        for project in options.projects:
            first = Build(gti, project, None, place)
            again = Build(gti, project, None, place)
            checked = Build(gti, project, options.setting, place)
            unsteady = differences(first, again)
            different = differences(first, checked) - unsteady
            if not checked.judged:
                print(f"not judged: {project}")
            compared += checked.judged
            changed += bool(different)
            print(
                f"{'CHANGED' if different else 'same'}: {project}: "
                f"{len(first.things)} things, {len(unsteady)} vary by themselves"
            )
            for key in sorted(different)[:12]:
                was, now = first.things.get(key), checked.things.get(key)
                print(f"    {key}: {str(was)[:90]} | {str(now)[:90]}")
            for key in sorted(unsteady)[:4]:
                print(f"    varies: {key}")
            if not options.verdicts:
                continue
            second = Build(gti, project, options.setting + ",second", place)
            for step, here, there in zip(
                ("cold", "warm"), checked.verdicts, second.verdicts
            ):
                lost = there - here
                new = here - there
                # A build does not compile the library's constructors that
                # nothing calls, nor field initializers and methods that only
                # they need.
                if not new and all(verdict == "accepted" for _, verdict in lost):
                    print(f"    {step}: verdicts agree, {sum(lost.values())} only apart")
                    continue
                disagree += 1
                print(f"    {step}: VERDICTS DIFFER")
                for name, rows in (("build", new), ("apart", lost)):
                    for row, count in list(rows.items())[:6]:
                        print(f"        only {name}: {row} x{count}"[:240])
    print(f"projects compared {compared}, changed {changed}, disagree {disagree}")
    return 1 if changed or disagree else 0 if compared else 2


if __name__ == "__main__":
    sys.exit(main())
