#!/usr/bin/env python3

"""Is every function of the standard library judged by the checker of RFC 0021?

    python3 scripts/debug/borrow_library_bodies.py --compiler GTI --library DIR [--jobs N] [--record]

A build judges only what the program reaches, so a mistake in a function of the library that
no test calls would go unseen. This run looks for such functions in the sources of `DIR`, with
a scanner of its own, and compares them with the verdicts:

- Every file of the library is compiled once as the entry source, in a private copy with a
  `main` added. Then the compiler lowers each function that isn't generic. They are counted by
  name: a file with three functions `at` with code needs verdicts on three declarations.
- A generic function has a body only where something uses it. The programs of
  `borrow_library/library/` do, and those that the list names under `tests`. They are compiled
  with `records`, which reports exact source locations and actual instantiated generic
  type arguments. Lifetime coverage comes from the compiler's slot counts for those
  arguments, including an enclosing class's arguments; filenames carry no evidence.

`borrow_library/library.json` lists by name what has no proof, what only the compiler runs, and
what nothing uses. Anything else without a verdict fails the run, and so does an entry that is
no longer true. `--record` writes the file anew, for a person to read the difference and to
give each new entry its reason.
"""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_reports, region_check
from debug.rust_borrow_comparison import GTI_ICE, invoke

ROOT = Path(__file__).resolve().parents[2]
DATA = Path(__file__).parent / "borrow_library"
LISTED = DATA / "library.json"
NO_REASON = "no reason written yet"
QUIET = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
SCOPE = re.compile(r"(?:^|\s)(namespace|class|struct|interface|enum|concept|extern)\b")
OPERATOR = re.compile(r"\boperator\s*(?:\(\)|\[\]|[^\s\w(]+|[\w:<>& ]+?)\s*(<[^()]*>)?\s*\(")
NAME = re.compile(r"~?\w+\s*$")


@dataclass(frozen=True)
class Function:
    """A function of a source with code between its braces."""
    owner: str
    name: str
    generic: bool
    exported: bool
    # A macro, or a member of a type that exists only while the compiler runs.
    internal: bool
    line: int
    # The declaration in the text, from its first word to its last brace.
    start: int
    end: int

    @property
    def key(self) -> str:
        return f"{self.owner}::{self.name}" if self.owner else self.name


@dataclass
class Scan:
    functions: list[Function] = field(default_factory=list)
    # Blocks that are none of the known forms: line and beginning.
    unread: list[tuple[int, str]] = field(default_factory=list)


@dataclass(frozen=True)
class Scope:
    kind: str = ""
    name: str = ""
    generic: bool = False
    exported: bool = False
    internal: bool = False


def plain_name(name: str) -> str:
    """Operators have other names in a report, so they count together."""
    return "operator" if name.startswith(("operator", "__gti_operator")) else name


def of_report(name: str) -> str:
    return "::".join(plain_name(part) for part in name.split("::"))


def _quiet(text: str) -> str:
    """The text with comments and literals blanked, every place kept."""
    return QUIET.sub(lambda m: re.sub(r"[^\n]", " ", m[0]) if m[0][0] == "/" else m[0][0] + "_" * (len(m[0]) - 2) + m[0][-1],
                     text)


def _callable(head: str) -> tuple[str, str, int] | None:
    """Name, generic parameters and beginning of the function that a declaration's head declares."""
    if found := OPERATOR.search(head):
        return "operator", found[1] or "", found.start()
    before = head[:head.find("(")].rstrip() if "(" in head else ""
    level, generics = 0, ""
    if before.endswith(">"):
        for place in range(len(before) - 1, -1, -1):
            level += {">": 1, "<": -1}.get(before[place], 0)
            if not level:
                before, generics = before[:place], before[place:]
                break
    found = NAME.search(before)
    return (found[0].strip(), generics, found.start()) if found else None


def _close(text: str, begin: int) -> int:
    level = 0
    for place in range(begin, len(text)):
        level += {"{": 1, "}": -1}.get(text[place], 0)
        if not level:
            return place
    raise ValueError(f"no end for the block in line {text.count(chr(10), 0, begin) + 1}")


def scan(source: str) -> Scan:
    text, found = _quiet(source), Scan()
    scopes: list[Scope] = []
    start = at = depth = 0
    while at < len(text):
        mark = text[at]
        if mark in "([":
            depth += 1
        elif mark in ")]":
            depth -= 1
        elif depth and mark == "{":
            at = _close(text, at)
        elif mark == ";":
            start = at + 1
        elif mark == "}":
            if scopes:
                scopes.pop()
            start = at + 1
        elif mark == "{":
            written = text[start:at]
            head = re.sub(r"\[\[.*?\]\]", " ", written, flags=re.S)
            if re.search(r"\brequires\s*\([^{}]*\)\s*$", head):
                # `requires(...) { ... }` is part of the head.
                end = _close(text, at)
                text = text[:at] + re.sub(r"[^\n]", " ", text[at:end + 1]) + text[end + 1:]
                at = end + 1
                continue
            internal = "@compiler_type" in head
            head = re.sub(r'@\w+\("[^"]*"\)', "", head)
            words = head.split()
            exported = "export" in words
            macro = re.search(r"#macro\s*(?:\(\w+\))?\s*(?:[\w:]+\s+)?(\w+)\s*[(\[]", head)
            concept = re.match(r"\s*(?:export\s+)?concept\b.*=", head, re.S)
            scope = SCOPE.search(re.sub(r"<[^<>]*>", "", head)) if (
                "(" not in head or re.match(r"\s*(?:export\s+)?(?:class|struct|interface)\b", head)) else None
            if scope and not concept:
                name = re.search(scope[1] + r"\s+([\w:]+)\s*(<)?", head)
                generic = bool(name and name[2]) and not re.match(r"<(?:lifetime \w+,?\s*)+>", head[name.start(2):])
                scopes.append(Scope(scope[1], name[1].split("::")[-1] if name else "", generic, exported, internal))
                start = at + 1
            else:
                end = _close(text, at)
                line = text.count("\n", 0, start + len(written) - len(written.lstrip())) + 1
                owner = next((s for s in reversed(scopes) if s.kind not in ("namespace", "extern")), Scope())
                call = None if concept or macro else _callable(head)
                if call and "=" in head[:call[2]].replace("==", ""):
                    call = None
                if (call or macro) and text[at + 1:end].strip():
                    name = macro[1] if macro else call[0]
                    name = "constructor" if name == owner.name else "destructor" if name[0] == "~" else plain_name(name)
                    own = not macro and bool(re.sub(r"lifetime \w+|[<>,\s]", "", call[1]))
                    found.functions.append(Function(owner.name, name, own or owner.generic, exported or owner.exported,
                                                    bool(macro) or owner.internal, line, start, end))
                elif not (call or macro or concept) and not re.search(r"=|\w\s*$", head):
                    found.unread.append((line, " ".join(words)[:90]))
                at = end
                # A value in braces may go on until its semicolon.
                start = end + 1 if call or concept or macro else start
        at += 1
    return found


@dataclass
class Run:
    name: str
    problem: str = ""
    # Function without a verdict: how many of that name have code, and how many were judged.
    missing: dict[str, list[int]] = field(default_factory=dict)
    # Body without a proof: why.
    open: dict[str, str] = field(default_factory=dict)
    wanted: int = 0
    report: region_check.Report | None = None
    status: int = 0
    compilation: str = ""


def _open(output: str) -> dict[str, str]:
    """The bodies of the library that are rejected or unsupported, each with its first reason."""
    found: dict[str, str] = {}
    for name, verdict, why in re.findall(r"^region-check body (.*) \[\d+ \d+\]: (rejected|unsupported) .*\n\s*(.*)", output, re.M):
        why = re.sub(r"^unsupported: | x\d+$|^error at line \d+: ", "", why)
        found.setdefault(of_report(name), f"{verdict}: {why}")
    return found


def judge_file(compiler: Path, library: Path, file: str, setting: tuple[str, ...] = ()) -> Run:
    """Compiles one file of the library as a program, and looks for each of its plain functions."""
    run = Run(file)
    with tempfile.TemporaryDirectory(prefix="gti-library-") as folder:
        copy, mir = Path(folder).resolve() / "stdlib", Path(folder).resolve() / "out.mir"
        shutil.copytree(library, copy)
        source = (copy / file).read_text(encoding="utf-8")
        (copy / file).write_text(source + "\nint main() { return 0; }\n", encoding="utf-8")
        status, output = invoke(["/usr/bin/env", f"{region_check.ENVIRONMENT},second,records", f"GTI_STDLIB_PATH={copy}", *setting, str(compiler),
                                 str(copy / file), "--execution-profile", "concurrent", "--emit-mir", "-o", str(mir)], copy, 120)
        text = mir.read_text(encoding="utf-8") if status == 0 else ""
    run.compilation = str((copy / file).resolve()).encode().hex()
    run.status = status
    if status not in (0, 1, 65) or f"error[{GTI_ICE}]" in output or status == 0 and "error[" in output:
        run.problem = f"compiler failed with status {status}"
        return run
    try:
        report = region_check.read(output)
        region_check.check_coverage(report, "", text or None)
        run.report = report
        region_check.audit_instances(report)
        if gap := region_check.left_out(report):
            raise region_check.NotJudged(gap)
        if status and not report.counts["rejected"] and not report.counts["unsupported"]:
            raise region_check.NotJudged("compiler failed after an accepted report")
    except region_check.NotJudged as reason:
        run.problem = str(reason)
        return run
    # Match actual declaration sites from this source, not a same-named
    # imported helper or another overload. Positions are source byte offsets.
    locations = {int(facts["offset"]) for facts in report.instances.values()
                 if facts["file"] == str((copy / file).resolve()).encode().hex()
                 and facts["instance"] != "-" and facts["omitted"] == "no"}
    functions = [function for function in scan(source).functions if not function.generic]
    run.wanted = len(functions)
    wanted = Counter(function.key for function in functions)
    judged = Counter(function.key for function in functions if any(len(source[:function.start].encode()) <= position <= len(source[:function.end].encode()) for position in locations))
    run.missing = {name: [count, judged[name]] for name, count in wanted.items() if judged[name] < count}
    run.open = _open(output)
    return run


def judge_program(compiler: Path, library: Path, program: Path, setting: tuple[str, ...] = ()) -> Run:
    """Compiles a program that uses generic functions, and keeps the places of what was judged."""
    run, source = Run(program.name), program.read_text(encoding="utf-8")
    # An example doesn't name the setting that its threads need.
    threads = ["--execution-profile", "concurrent"] if re.search(r"^import std\.(thread|async|atomic|mutex)\b", source, re.M) else []
    status, output = invoke(["/usr/bin/env", f"{region_check.ENVIRONMENT},records", f"GTI_STDLIB_PATH={library}", *setting, str(compiler),
                        str(program), *(borrow_reports.profile(source) or threads), "--emit-mir", "-o", os.devnull], program.parent, 120)
    run.compilation = str(program.resolve()).encode().hex()
    run.status = status
    if status not in (0, 1, 65) or f"error[{GTI_ICE}]" in output or status == 0 and "error[" in output:
        run.problem = f"compiler failed with status {status}"
        return run
    try:
        report = region_check.read(output)
        region_check.check_coverage(report, source, None)
        run.report = report
        region_check.audit_instances(report)
        if gap := region_check.left_out(report):
            raise region_check.NotJudged(gap)
        if status and not report.counts["rejected"] and not report.counts["unsupported"]:
            raise region_check.NotJudged("compiler failed after an accepted report")
    except region_check.NotJudged as reason:
        run.problem = str(reason)
        return run
    run.open = _open(output)
    return run


def sources(library: Path) -> list[str]:
    return sorted(str(f.relative_to(library)) for f in library.rglob("*.gti")
                  if not {"tests", "build"} & set(f.relative_to(library).parts))


@dataclass
class Result:
    open: dict[str, str]                                      # name: why
    unjudged: Counter[str] = field(default_factory=Counter)   # plain functions with code and no verdict
    unused: Counter[str] = field(default_factory=Counter)     # generic functions without an instance
    unborrowed: Counter[str] = field(default_factory=Counter)  # exported ones, never used with a lifetime
    generic_unjudged: Counter[str] = field(default_factory=Counter)
    unknown_arguments: Counter[str] = field(default_factory=Counter)
    problems: list[str] = field(default_factory=list)
    lines: list[str] = field(default_factory=list)
    evidence: list[dict] = field(default_factory=list)


@dataclass(frozen=True)
class GenericUse:
    file: str
    offset: int
    instance: str
    borrowed: bool | None
    judged: bool
    empty: bool = False


def generic_uses(run: Run, library: Path) -> list[GenericUse]:
    """Keep argument facts and judgments separate, joined only by exact body identity."""
    if not run.report:
        return []
    report = run.report
    qualified = (not run.problem and bool(run.compilation)
                 and report.proofs.keys() == report.bodies.keys()
                 and all(value == run.compilation for value in report.proofs.values()))
    uses = []
    for address, facts in (report.instances | report.other_instances).items():
        if address.split()[0] not in region_check.INSTANCE_KINDS or facts["file"] == "-":
            continue
        file = Path(os.fsdecode(bytes.fromhex(facts["file"])))
        # Never attribute an imported same-named or suffix-matching file to this library.
        if not file.is_absolute():
            continue
        try:
            relative = str(file.relative_to(library))
        except ValueError:
            continue
        verdict = report.bodies.get(address, ("", ""))[1]
        judged = qualified and verdict in ("accepted", "rejected") and facts["instance"] != "-"
        empty = qualified and facts["coverage"] == "empty" and facts["instance"] != "-"
        uses.append(GenericUse(relative, int(facts["offset"]), facts["instance"],
                               region_check.generic_arguments(facts), judged, empty))
    return uses


NO_JUDGMENT = "reached generic instances lack a qualified judgment"
NO_COVERAGE = "actual generic argument lifetime coverage is unresolved"


def count_generics(result: Result, library: Path, files: list[str], runs: list[Run]) -> tuple[int, int]:
    uses = [use for run in runs for use in generic_uses(run, library)]
    generic = exported = 0
    for file in files:
        source = (library / file).read_text(encoding="utf-8")
        found = scan(source)
        result.problems += [f"{file}:{line}: the scanner can't read: {text}" for line, text in found.unread]
        for function in found.functions:
            if not function.generic:
                continue
            generic += 1
            exported += function.exported
            # Compiler locations are UTF-8 bytes; scanner positions are characters.
            start = len(source[:function.start].encode("utf-8"))
            end = len(source[:function.end].encode("utf-8"))
            reached = [use for use in uses if use.file == file and start <= use.offset <= end]
            name = f"{file}: {function.key}"
            if not reached:
                result.unused[name] += 1
                continue
            if any(not use.judged and not use.empty for use in reached):
                result.generic_unjudged[name] += 1
                result.problems.append(f"{name}: {NO_JUDGMENT}")
            if any(use.borrowed is None for use in reached):
                result.unknown_arguments[name] += 1
                result.problems.append(f"{name}: {NO_COVERAGE}")
            elif function.exported and not any(use.borrowed for use in reached):
                result.unborrowed[name] += 1
    return generic, exported


def check(compiler: Path, library: Path, jobs: int, tests: list[str], setting: tuple[str, ...] = ()) -> Result:
    """`setting` is the environment that makes the new checker decide alone, so that today's stops nothing."""
    library = library.resolve()
    files, programs = sources(library), [*sorted((DATA / "library").glob("*.gti")), *(ROOT / test for test in tests)]
    with ThreadPoolExecutor(jobs) as pool:
        plain = list(pool.map(lambda f: judge_file(compiler, library, f, setting), files))
        used = list(pool.map(lambda p: judge_program(compiler, library, p, setting), programs))
    result = Result({})
    result.evidence = [{"name": run.name, "status": run.status, "bodies": run.report.bodies if run.report else {},
                        "proofs": run.report.proofs if run.report else {}, "instances": run.report.instances if run.report else {}, "other_instances": run.report.other_instances if run.report else {}, "compilation": run.compilation} for run in plain + used]
    result.problems = [f"{program}: there is no such file" for program in programs if not program.exists()]
    result.problems += [f"{run.name}: {run.problem}" for run in plain + used if run.problem]
    for run in plain:
        result.unjudged.update({f"{run.name}: {name}": has - judged for name, (has, judged) in run.missing.items()})
    for run in plain + used:
        for name, why in run.open.items():
            result.open.setdefault(name, why)
    generic, exported = count_generics(result, library, files, used)
    total = sum(run.wanted for run in plain)
    result.lines = [
        f"{len(files)} files: {total - result.unjudged.total()} of {total} plain functions with code have a verdict",
        f"{len(programs)} programs: {generic - result.unused.total() - result.generic_unjudged.total()} of {generic} generic functions have judgments or explicit empty bodies "
        f"({exported} are exported), {result.unborrowed.total()} exported ones only without lifetime-bearing type arguments",
        f"generic argument evidence unresolved: {result.unknown_arguments.total()} declarations",
        f"without a proof: {len(result.open)} functions"]
    return result


def compare(result: Result, listed: dict) -> list[str]:
    """What the list and the run say differently.

    A generic function that was used without a judgment is a problem, unless the list gives the
    argument why it needs none.
    """
    argued = {name for group in listed.get("argued", ()) for name in group["functions"]}
    without = {f"{name}: {what}": name for name in argued for what in (NO_JUDGMENT, NO_COVERAGE)}
    problems = [problem for problem in result.problems if problem not in without]
    problems += [f"{name}: listed as argued, and it has a judgment"
                 for name in sorted(argued - {without[problem] for problem in result.problems if problem in without})]
    known = {name: group["why"] for group in listed["open"] for name in group["functions"]}
    for name, why in result.open.items():
        if name not in known:
            problems.append(f"{name}: {why}, and not in the list")
        elif why.split(":")[0] != known[name].split(":")[0]:
            problems.append(f"{name}: {why}, listed as {known[name]}")
    problems += [f"{name}: listed without a proof, and has one now" for name in known.keys() - result.open.keys()]
    for part, now in (("unjudged", result.unjudged), ("unused", result.unused), ("unborrowed", result.unborrowed)):
        was = Counter({name: number for group in listed[part] for name, number in group["functions"].items()})
        problems += [f"{name}: {part}, and not in the list" for name in sorted((now - was).keys())]
        problems += [f"{name}: listed as {part}, and it isn't" for name in sorted((was - now).keys())]
        problems += [f"{part}: {len(group['functions'])} functions have no reason" for group in listed[part] if group["why"] == NO_REASON]
    return problems


def record(result: Result, listed: dict) -> dict:
    """The list as the run has it. An entry keeps its reason, and a new one has none yet."""
    groups: dict[str, list[str]] = {}
    for name, why in sorted(result.open.items()):
        groups.setdefault(why, []).append(name)
    new = {"about": listed.get("about", ""), "tests": listed.get("tests", []), "argued": listed.get("argued", []), "open": [{"why": why, "functions": names} for why, names in sorted(groups.items())]}
    for part, now in (("unjudged", result.unjudged), ("unused", result.unused), ("unborrowed", result.unborrowed)):
        why = {name: group["why"] for group in listed.get(part, ()) for name in group["functions"]}
        order = [group["why"] for group in listed.get(part, ())]
        split: dict[str, dict[str, int]] = {reason: {} for reason in order}
        for name, number in sorted(now.items()):
            split.setdefault(why.get(name, NO_REASON), {})[name] = number
        new[part] = [{"why": reason, "functions": names} for reason, names in split.items() if names]
    return new


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--setting", default="", help="NAME=VALUE that makes the new checker decide alone")
    args = parser.parse_args()
    listed = json.loads(LISTED.read_text(encoding="utf-8")) if LISTED.exists() else {}
    result = check(args.compiler.resolve(), args.library, args.jobs, listed.get("tests", []), tuple(args.setting.split()))
    print("\n".join(result.lines))
    if args.record:
        listed = record(result, listed)
        LISTED.write_text(json.dumps(listed, indent=1) + "\n", encoding="utf-8")
        print(f"recorded in {LISTED}")
    problems = compare(result, listed)
    print(f"{len(problems)} problems" + "".join(f"\n  {p}" for p in problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
