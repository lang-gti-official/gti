#!/usr/bin/env python3
"""The project tests that count reused work with the earlier borrow checker, built with the default one.

Such a test sets GTI_NATIVE_BORROW_CHECK=0, because its counts belong to that
checker. Here the same project is built with the default checker: it builds, a
second build without a change does nothing, a changed file is built again, and a
file with a dangling reference is refused. A new test of that kind is found by
itself. Delete this file when the earlier checker is deleted.

usage: default_checker_rebuild_test.py GTI [--shard I/N] [PROJECT...]
"""
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PROJECTS = Path(__file__).resolve().parent / "project"
SETTING = "env GTI_NATIVE_BORROW_CHECK=0"

# Tests without such a build, and why.
REPORTS = "its programs are wrong on purpose, and only the reporting mode builds them"
EXEMPT = {
    "macro_engine_records": "macro_engine_switch has the builds with the default checker",
    "macro_engine_records_native": "macro_engine_switch has the builds with the default checker",
    "native_borrow_admission": "builds the same project with both checkers itself",
    "region_check_build_script": REPORTS,
    "region_check_callable_promise": REPORTS,
    "region_check_captured_callable": "most of its programs are refused by the default checker",
    "region_check_foreign_signature": REPORTS,
    "region_check_module_lifetimes": REPORTS,
    "region_check_past_refusals": "compares the messages of both checkers and builds no project",
    "region_check_setting": "reads settings and builds no project",
    "region_qualification": REPORTS,
    "region_qualified_library": REPORTS,
}

# What to build where the first build of the test will not do.
START = {
    # The default checker refuses the first program: it borrows a changeable
    # global over a call.
    "edited_tls_storage": ["cp inert.gti main.gti", "gti run"],
    # These two are driven by a script that counts.
    "procedural_link_environment": ["gti main.gti -o built"],
    "staged_mir_format": ["cd app", "gti run"],
}

MAIN = re.compile(r"^((?:\[\[\w+\]\] )?int(?:32_t)?) main\(", re.M)
CHANGED = "\nint main() { return 77; }\n"
BROKEN = "\nint& gone_after_return() {\n  int local = 1;\n  return local;\n}\n"


class Wrong(Exception):
    pass


class Project:
    def __init__(self, gti, name, root):
        self.gti = gti
        self.root = Path(root).resolve() / "project"
        home = self.root.parent / "home"
        home.mkdir()
        shutil.copytree(PROJECTS / name, self.root,
                        ignore=shutil.ignore_patterns("test.transcript"))
        self.cwd = self.root
        self.env = {k: v for k, v in os.environ.items()
                    if k != "GTI_NATIVE_BORROW_CHECK"}
        self.env.update(HOME=str(home), XDG_CACHE_HOME=str(home / "cache"),
                        XDG_CONFIG_HOME=str(home / "config"), NO_COLOR="1",
                        TERM="dumb")

    def expand(self, word):
        for name, value in (("$DIR", self.root), ("$HOME", self.env["HOME"]),
                            ("$PATH", self.env["PATH"]), ("$GTI", self.gti)):
            word = word.replace(name, str(value))
        return word

    def run(self, words, *expected, says=""):
        if words[0] == "gti":
            words = [self.gti, *words[1:]]
        done = subprocess.run(words, cwd=self.cwd, env=self.env, text=True,
                              stdin=subprocess.DEVNULL, capture_output=True)
        if done.returncode not in expected or says not in done.stderr:
            raise Wrong(f"{' '.join(words[1:])} exits {done.returncode}, not "
                        f"{expected}, or does not say '{says}'\n"
                        f"{done.stdout[-600:]}{done.stderr[-2500:]}")
        return done

    def first_build(self, name):
        """Do what the test does up to its first build that succeeds; return its words and its exit code."""
        lines = (PROJECTS / name / "test.transcript").read_text().splitlines()
        if name in START:
            lines = [f"$ {line}" for line in START[name]]
        for at, line in enumerate(lines):
            if line.startswith("env ") and line != SETTING:
                key, value = line[4:].split("=", 1)
                if not key.startswith(("GTI_REGION", "GTI_REQUIRE", "GTI_NATIVE")):
                    self.env[key] = self.expand(value)
            elif line.startswith("unset "):
                self.env.pop(line[6:], None)
            elif line.startswith("$ "):
                words = [self.expand(word) for word in shlex.split(line[2:])]
                if words[0] == "cd":
                    self.cwd = (self.cwd / words[1]).resolve()
                elif words[0] != "gti":
                    self.run(words, 0)
                elif lines[at + 1:at + 2] != ["? 65"]:
                    if "--progress" in words:
                        del words[words.index("--progress") + 1]
                    code = lines[at + 1] if at + 1 < len(lines) else ""
                    code = int(code[2:]) if code.startswith("? ") else 0
                    words = ["build" if word == "check" else word for word in words
                             if word not in ("--verbose", "-v", "--no-cache", "--list")
                             and not word.startswith("--progress")]
                    return words, code
        raise Wrong("the test has no build that succeeds")


def source_of(project, words):
    """The file with the `main` that the build takes, or any source file."""
    named = [word for word in words[2:] if not word.startswith("-")]
    for word in named:
        if word.endswith(".gti"):
            return project.cwd / word
    files = [path for path in sorted(project.cwd.rglob("*.gti"))
             if "build" not in path.relative_to(project.cwd).parts]
    manifest = project.cwd / "gti.toml"
    listed = re.findall(r'"([^"]+\.gti)"', manifest.read_text()) if manifest.exists() else []
    used = [project.cwd / path for path in listed] or files
    with_main = [path for path in used if path.exists() and MAIN.search(path.read_text())]
    preferred = [path for path in with_main if path.stem in (*named, "main")]
    return (preferred or with_main or used)[0]


def reused(build):
    """Every executable of a build came from an earlier one."""
    return "gti: cache hit" in build.stderr and "gti: cache miss" not in build.stderr


def check(gti, name, root):
    project = Project(gti, name, root)
    words, code = project.first_build(name)
    runs = words[1] in ("run", "build")
    direct = words[1].endswith(".gti")
    build = ["gti", "build" if runs else words[1], *words[2:]]
    # A test command ends with the code of its tests.
    good = code if words[1] == "test" else 0
    project.run(build, good)
    repeated = ""
    if not direct:
        # A build with a macro that reads files learns in the first build which
        # files these are, and knows its key from the second on.
        if not reused(project.run([*build, "--verbose"], good)):
            third = project.run([*build, "--verbose"], good)
            if not reused(third):
                raise Wrong(f"a build without a change builds again\n{third.stderr[-2500:]}")
            repeated = ", reused from the third build on"
    source = source_of(project, words)
    before = source.read_text()
    if (runs or direct) and MAIN.search(before):
        source.write_text(MAIN.sub(r"\1 main_before(", before, count=1) + CHANGED)
        if direct:
            project.run(build, 0)
            words = [str(project.cwd / words[words.index("-o") + 1])]
        else:
            words[1] = "run"
        project.run(words, 77)
        proof = "the changed program ran"
    else:
        source.write_text(before + "\nint added_by_this_test() { return 77; }\n")
        changed = project.run([*build, "--verbose"], good)
        if (not re.search(r"gti: work: analysed [1-9]\d* function bodies", changed.stderr)
                or reused(changed)):
            raise Wrong(f"a changed file was not built again\n{changed.stderr[-2500:]}")
        proof = "the changed file was analysed"
    source.write_text(before + BROKEN)
    project.run(build, 65, says="error[GTI-S2017]")
    source.write_text(before)
    project.run(build, good)
    return f"{source.relative_to(project.root)}: {proof}{repeated}"


def main():
    gti, *words = sys.argv[1:]
    shard, count = 0, 1
    if words[:1] == ["--shard"]:
        shard, count = map(int, words[1].split("/"))
        words = words[2:]
    found = sorted(path.parent.name for path in PROJECTS.glob("*/test.transcript")
                   if SETTING in path.read_text().splitlines())
    unknown = sorted(set(EXEMPT) - set(found))
    wrong = [f"{name}: exempt, but it does not set the earlier checker" for name in unknown]
    names = words or [name for name in found if name not in EXEMPT][shard::count]
    for name in names:
        with tempfile.TemporaryDirectory(prefix="gti-default-") as root:
            try:
                print(f"ok {name}: {check(str(Path(gti).resolve()), name, root)}", flush=True)
            except Wrong as error:
                wrong.append(f"{name}: {error}")
                print(f"FAIL {name}: {error}", flush=True)
    print(f"{len(names) - len(wrong)} of {len(names)} projects as expected, {len(EXEMPT)} exempt")
    return 1 if wrong or not names else 0


if __name__ == "__main__":
    sys.exit(main())
