#!/usr/bin/env python3

"""Check a borrow checker against every use-after-free ever reported.

    python3 scripts/debug/borrow_reports.py run --compiler build/gti
    python3 scripts/debug/borrow_reports.py run --compiler build/gti --checker new
    python3 scripts/debug/borrow_reports.py run --only 'i1101_*'
    python3 scripts/debug/borrow_reports.py rust
    python3 scripts/debug/borrow_reports.py show i46_view_field_returned

`borrow_reports/entries.json` lists one program for each form of each report. A
program that must be rejected names in `pair` the nearest valid one, so a checker that
rejects everything fails as surely as one that accepts everything. Where a program
lives says what today's checker does with it:

    tests/ui/borrow/reports/NAME.gti    right today, so `gti-test` runs it as well
    tests/slow/borrow/reports/NAME.gti  same verdict, larger execution budget
    tests/region_programs/accept/NAME.gti    right with the new checker only
    borrow_reports/gaps/NAME.gti        wrong today
    borrow_reports/reviewer/NAME.gti    written by a reviewer from the rules of RFC 0021
    borrow_reports/rust/[reviewer/]NAME.rs    the Rust equivalent

`borrow_reports/elsewhere.json` lists the reports that need more than one source file or
a forged compiler state, with the test that covers each.

`borrow_reports/known_gaps.json` lists, for each checker, the entries it gets wrong
and what it does instead. `run` fails on a wrong verdict that is not listed, on a
listed one that has changed, and on a listed one that is now right. In the last case
remove the line; for today's checker also move the program to `tests/ui`. A line that
says `reject` for a wrong program means that only a false error elsewhere rejects it.

While the new checker only reports beside today's, its verdict is its own report and
never the outcome of the compilation, which is today's. `unsupported` means that it
could not judge a body, and `not reached` that an earlier error left it nothing to
judge. Neither is right for any program. `not judged` means that the report is missing,
incomplete or leaves out a body of the program, and `built without a check` that the
program compiled although the checker had nothing to judge. Both always fail and cannot be
listed.
`bodies not confirmed` means that there is no MIR to compare the report with, because
today's checker refused the program: a method, constructor, lambda or generic instance
may be missing from the report. It is not right for any program either.
`accepted function that is wrong` is a program that is not judged as a whole although the
function of its `place` is accepted. It counts as accepted and cannot be listed.
An internal error of the compiler wins over any report. `crash` is a compiler killed by a
signal; it always fails and cannot be listed. `over limit` passed the limit of time or memory.

The new checker must also reject a program where its rule is broken: `place` names the
function and the lines that a correct error may give. `wrong place` fails. An error
without a line is `rejected without a place`, which is not right either. A program that
is rejected together with its valid pair is `rejected with its pair`: such a checker has
not shown that it sees the difference. For today's checker this is only counted;
`gti-test` checks its places.

A rejection counts only with a borrow diagnostic. An internal error never counts. A
program that must be accepted is also run, and must exit with 0.

A reviewer's expectation is the `EXPECT` line of the program. Only the reviewer may
change one. `--reviewer` reads the programs from another directory.

`rust` checks the recorded verdicts of rustc, which must be on PATH. rustc is evidence
and not a definition of GTI's rules; `differs` explains an entry where it disagrees.
"""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from fnmatch import fnmatchcase
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import region_check
from debug.rust_borrow_comparison import (ACCEPT, BROKEN, CRASHED, ENFORCING, GTI_BORROW, INCOMPLETE, NOT_JUDGED, OTHER,
                                          REJECT, NOT_REACHED, RESTRICTED, TAKEN_BACK, UNCHECKED, UNSUPPORTED, Verdict, classify_enforced,
                                          classify_gti, classify_rust, functions_at, invoke, judge_new, marked_lines)

ROOT = Path(__file__).resolve().parents[2]
DATA = Path(__file__).resolve().parent / "borrow_reports"
RIGHT_TODAY = ROOT / "tests" / "ui" / "borrow" / "reports"
SLOW_REPORTS = ROOT / "tests" / "slow" / "borrow" / "reports"
# Programs that only the new checker accepts. A unit test judges them.
RIGHT_WITH_REGIONS = ROOT / "tests" / "region_programs" / "accept"
CHECKERS = ("current", "new")
WRONG_RESULT = "wrong result"
WRONG_PLACE = "wrong place"
NO_PLACE = "rejected without a place"
WITH_PAIR = "rejected with its pair"
# Another body is unsupported, so the program is not accepted, but the function that breaks the
# rule is. It would be the verdict of the program as soon as the other body is judged.
WRONG_FUNCTION = "accepted function that is wrong"


# Where an expected place came from. `source`: written from the program before anything a
# checker said about it was seen. `rewritten`: the first version started from the new
# checker's lines or was written beside them, and this one was written from the program.
ORIGINS = ("source", "rewritten")


@dataclass
class Entry:
    name: str
    expect: str
    why: str
    program: Path
    # An issue ("#46"), a pull request ("PR #885") or the document that asks for it.
    report: str = ""
    pair: str | None = None
    # Where a rejection may point: {"in": function, "lines": [...], "origin": ...}. The
    # lines are those of the statement that breaks the rule and of a later use of the
    # borrow in the same function. For an owner that ends with its scope the borrow, the
    # statement that lets it out and the end of the scope break the rule; the owner's
    # declaration does not. A `return` that leaves the scope is its end too. For a lifetime
    # the function does not promise it is the statement that returns or stores the borrow.
    place: dict | None = None
    # rustc's verdict and codes, or the reason why there is no Rust program.
    rust: dict = field(default_factory=dict)
    # What was changed so that the reported program compiles, or what was added to it.
    repaired: str = ""
    # How the Rust program differs in structure, if it does.
    approximate: str = ""
    # Codes that count as a borrow rejection for this program only.
    codes: list[str] = field(default_factory=list)
    note: str = ""
    # Why only today's checker judges it. For the new one it would have a second fault, so a
    # checker that sees just the other one would seem to be right.
    only_today: str = ""
    # Why GTI is right to disagree with rustc. Needed whenever the two verdicts differ.
    differs: str = ""

    @property
    def rust_file(self) -> Path:
        name = self.name.removeprefix("reviewer/")
        return DATA / "rust" / (f"reviewer/{name}.rs" if name != self.name else f"{name}.rs")


def reported() -> list[Entry]:
    entries = []
    for item in json.loads((DATA / "entries.json").read_text(encoding="utf-8")):
        file = f"{item['name']}.gti"
        places = [d / file for d in (RIGHT_TODAY, SLOW_REPORTS, RIGHT_WITH_REGIONS, DATA / "gaps") if (d / file).exists()]
        if len(places) != 1:
            raise ValueError(f"{item['name']}: one program expected, found {len(places)}")
        entries.append(Entry(program=places[0], **item))
    return entries


def reviewed(directory: Path) -> list[Entry]:
    """Every program in the directory, whatever its reviewer adds or changes."""
    beside = json.loads((DATA / "reviewer_rust.json").read_text(encoding="utf-8"))
    missing = {"rust": {"none": "added after the Rust programs were written"}}
    entries = []
    for path in sorted(directory.glob("*.gti")):
        head = dict(re.findall(r"^// (RULE|EXPECT|PAIR|WHY): *(.*)$", path.read_text(), re.M))
        if head.get("EXPECT") not in (ACCEPT, REJECT):
            raise ValueError(f"{path}: no EXPECT line")
        entries.append(Entry(f"reviewer/{path.stem}", head["EXPECT"], head.get("WHY", ""),
                             path, f"RFC 0021 {head.get('RULE', '')}".strip(),
                             f"reviewer/{head['PAIR']}" if "PAIR" in head else None,
                             **beside.get(path.stem, missing)))
    if not entries:
        raise ValueError(f"{directory}: no program")
    return entries


def load(reviewer: Path = DATA / "reviewer") -> list[Entry]:
    entries = reported() + reviewed(reviewer)
    check(entries)
    return entries


# `Text name = make();`
INITIALIZED = re.compile(r"(?!.*\boperator\b)[^(=]*\w\s*=[^=]", re.S)


def declarations(source: str) -> dict[str, tuple[str, str]]:
    """Header and body of everything a program declares, `Class::method` included."""
    source = re.sub(r"//.*", "", source)
    found: dict[str, tuple[str, str]] = {}

    def scan(text: str, owner: str) -> None:
        depth, start, opened = 0, 0, 0
        for at, sign in enumerate(text):
            if sign == "{":
                opened = at if not depth else opened
                depth += 1
            depth -= sign == "}"
            if depth or sign not in ";}":
                continue
            # `mut Slot slot{};` and a class end with the semicolon, a function does not.
            header = text[start:opened if opened > start else at].strip()
            body = text[opened + 1:text.rindex("}", start, at + 1)] if opened > start else ""
            if sign == "}" and not re.search(r"\)[^()]*(?::.*)?$", header, re.S):
                continue
            start = at + 1
            kind = re.match(r"(?:class|struct|interface|enum class)\s+(\w+)", header)
            function = None if INITIALIZED.match(header) else (
                re.search(r"(~?\w+)\s*(?:<[^()<>]*>)?\s*\(", header))
            name = kind[1] if kind else function[1] if function else (
                re.findall(r"\w+", header.split("=")[0]) or [""])[-1]
            if owner:
                name = f"{owner}::{'constructor' if name == owner else name}"
            header, body = " ".join(header.split()), " ".join(body.split())
            before = found.get(name, ("", ""))
            found[name] = (before[0] + header, before[1] + body)
            # The checker calls the initializers of all fields of a class so.
            if owner and not kind and not function:
                before = found.get(f"{owner}::fields", ("", ""))
                found[f"{owner}::fields"] = (before[0] + header, before[1] + body)
            if kind and not header.startswith("enum"):
                scan(re.sub(r"\b(public|private|protected):", "", body), kind[1])

    scan(re.sub(r"^import .*", "", source, flags=re.M), "")
    # The checker calls the closures of a program `closure-1` and so on.
    closure = r"\[[^][]*\]\([^()]*\)[^{};]*\{"
    for number, match in enumerate(re.finditer(closure, source), 1):
        end, depth = match.end(), 1
        while depth and end < len(source):
            depth += {"{": 1, "}": -1}.get(source[end], 0)
            end += 1
        found[f"closure-{number}"] = (" ".join(match[0].split()), " ".join(source[match.end():end - 1].split()))
    return found


def same_place(entry: Entry, pair: Entry) -> bool:
    """Whether the function of the place, and all it names, is the same in the valid pair.

    What a function may do with its arguments is inferred from its body (LC-7), so a
    difference in the body of a function that it names counts. One further away does not:
    a checker that judges a call by the callee's contract cannot see it there.
    """
    ours, theirs = (declarations(e.program.read_text(encoding="utf-8")) for e in (entry, pair))
    name = entry.place["in"]
    if name == "module":   # the initializers outside of functions, for which the checker has one body
        return entry.program.read_text(encoding="utf-8").splitlines()[1:] == pair.program.read_text(encoding="utf-8").splitlines()[1:]
    if name not in ours:
        raise ValueError(f"{entry.name}: the program has no function {name}")
    words = set(re.findall(r"\w+", " ".join(ours[name]))) | {name.split("::")[0]}
    visible = {other for other in ours if words & {other.split("::")[0], other.split("::")[-1]}}
    # Globals are initialized in their order, so for one of them that counts too.
    if ("(" not in ours[name][0] or INITIALIZED.match(ours[name][0])) and list(ours) != list(theirs):
        return False
    return all(ours[other] == theirs.get(other) for other in visible | {name})


def check(entries: list[Entry]) -> None:
    """Refuses a data set that could pass without testing anything."""
    named = {entry.name: entry for entry in entries}
    if len(named) != len(entries):
        raise ValueError("two entries have the same name")
    for entry in entries:
        if entry.expect not in (ACCEPT, REJECT):
            raise ValueError(f"{entry.name}: expect must be accept or reject")
        if entry.expect == REJECT:
            if entry.pair not in named or named[entry.pair].expect != ACCEPT:
                raise ValueError(f"{entry.name}: a rejected program needs a valid pair")
        if (entry.expect == ACCEPT and entry.place) or (
                entry.expect == REJECT and not entry.place
                and not entry.name.startswith("reviewer/")):
            raise ValueError(f"{entry.name}: a rejected program, and only that, has a place")
        if entry.place and entry.place.get("origin") not in ORIGINS:
            raise ValueError(f"{entry.name}: the place does not say where it came from")
        if entry.place and entry.pair and same_place(entry, named[entry.pair]):
            raise ValueError(f"{entry.name}: {entry.place['in']} is the same in {entry.pair}, so "
                             "no checker could reject only one of them there")
        verdict = entry.rust.get("verdict")
        if ("verdict" in entry.rust) == ("none" in entry.rust):
            raise ValueError(f"{entry.name}: give rustc's verdict or say why there is none")
        if verdict and (verdict != entry.expect) != bool(entry.differs):
            raise ValueError(f"{entry.name}: `differs` must explain a verdict unlike rustc's, "
                             "and only that")


def gaps(checker: str) -> dict[str, dict]:
    listed = json.loads((DATA / "known_gaps.json").read_text(encoding="utf-8"))[checker]
    found: dict[str, dict] = {}
    for item in listed:
        if item["name"] in found:
            raise ValueError(f"known_gaps.json: {item['name']} twice for {checker}")
        found[item["name"]] = item
    return found


def result(entry: Entry, verdict: Verdict, status: int | None = 0) -> str:
    """What the checker did with a program: accept, reject, ice, other or a wrong result."""
    if verdict.kind in (OTHER, RESTRICTED) and set(verdict.codes) <= GTI_BORROW | set(entry.codes):
        return REJECT
    if verdict.kind == ACCEPT and entry.expect == ACCEPT and status not in (0, None):
        return WRONG_RESULT
    return verdict.kind


@dataclass
class Finding:
    entry: Entry
    got: str
    problem: str


def undiscriminating(entries: list[Entry], results: dict[str, str]) -> list[str]:
    """Programs rejected rightly although their valid pair is rejected as well."""
    return [e.name for e in entries if e.expect == results[e.name] == REJECT
            and results.get(e.pair) == REJECT]


def judge(entries: list[Entry], results: dict[str, str], known: dict[str, dict], strict: bool = False,
          enforcing: bool = False) -> list[Finding]:
    findings = []
    for entry in entries:
        got, gap = results[entry.name], known.get(entry.name)
        if strict:
            if got != entry.expect:
                findings.append(Finding(entry, got, f"qualification requires {entry.expect}, got: {got}"))
            continue
        if enforcing and got in BROKEN:
            # Nothing else is left that could have caused it, so no list excuses it.
            findings.append(Finding(entry, got, f"must be {entry.expect}ed, and the compiler ends with an internal error or a signal"))
        elif got in (NOT_JUDGED, UNCHECKED, CRASHED, WRONG_FUNCTION):
            findings.append(Finding(entry, got, f"must be {entry.expect}ed, got: {got}"
                                    if got == WRONG_FUNCTION else "the new checker did not judge it"))
        elif got == TAKEN_BACK and entry.expect == ACCEPT:
            continue  # the new checker is right, and it cannot say so yet
        elif got == entry.expect:
            # Today's rejection can be a false one of another function; then it proves nothing.
            if gap and gap["got"] != got:
                findings.append(Finding(entry, got, "is right now: update known_gaps.json"))
        elif not gap:
            findings.append(Finding(entry, got, f"must be {entry.expect}ed, got: {got}"))
        elif gap["got"] != got:
            findings.append(Finding(entry, got, f"known gap changed from {gap['got']} to {got}"))
    return findings


@dataclass
class Options:
    """How a program is compiled and what counts as a verdict."""
    compiler: list[str]
    # Whether to read the new checker's report and not today's outcome.
    new: bool = False
    execute: bool = True
    proof: re.Pattern | None = None
    strict: bool = False


def shadow_verdict(entry: Entry, status: int, output: str, source: str,
                   mir: str | None, strict: bool = False) -> Verdict:
    """The new checker's own verdict. A rejection counts only at the right place.

    It never depends on what today's checker says.
    """
    verdict, report = judge_new(status, output, source, mir)
    if verdict.kind in BROKEN:
        return verdict
    if strict:
        try:
            if report is None:
                raise region_check.NotJudged("no instance report")
            region_check.audit_instances(report)
            if report.counts.get("unsupported", 0):
                raise region_check.NotJudged("unsupported bodies in qualification report")
        except region_check.NotJudged as error:
            return Verdict(NOT_JUDGED, message=str(error))
    if verdict.kind == REJECT:
        return placed(entry, report.rejections, strict=strict)
    if report and accepts_wrong_function(entry, verdict.kind, report):
        return Verdict(WRONG_FUNCTION, message=f"{entry.place['in']} is accepted; {verdict.message}")
    return verdict


def enforced_verdict(entry: Entry, status: int, output: str, source: str, name: str) -> Verdict | None:
    """With the new checker alone, a borrow error before the bodies are judged is a rejection too."""
    said = classify_enforced(status, output)
    if said.kind != REJECT:
        return Verdict(said.kind, message=said.message) if said.kind == UNSUPPORTED else None
    return placed(entry, [region_check.Rejection(code, function, name, int(line))
                          for file, line, column, code in re.findall(
                              r"^([^\n]+?):(\d+):(\d+): error\[(GTI-\w+)\]:", output, re.M) if Path(file).name == name
                          for function in functions_at(source, f":{line}:{column}: error[{code}]:") or [""]])


def accepts_wrong_function(entry: Entry, kind: str, report: region_check.Report) -> bool:
    return bool(entry.place and not kind.startswith(ACCEPT) and kind != TAKEN_BACK
                and region_check.accepts(report, entry.place["in"]))


def placed(entry: Entry, rejections: list[region_check.Rejection], strict: bool = False) -> Verdict:
    """A program is rejected rightly only if that is where its rule is broken."""
    if entry.expect == ACCEPT:
        return Verdict(REJECT)
    if not entry.place:
        return Verdict(NO_PLACE, message="the entry has no place")
    here = [r.line for r in rejections if r.function == entry.place["in"]
            and (r.line is None or Path(r.file).name == f"{entry.name.replace('/', '-')}.gti")]
    if set(here) & set(entry.place["lines"]):
        if strict:
            unexpected = [r for r in rejections
                          if r.function != entry.place["in"]
                          or Path(r.file).name != f"{entry.name.replace('/', '-')}.gti"
                          or r.line not in entry.place["lines"]]
            if unexpected:
                return Verdict(WRONG_PLACE, message="unexpected primary rejection: " +
                               ", ".join(f"{r.file}:{r.function}:{r.line or '?'}"
                                         for r in unexpected))
        # The program has one fault, so an error in another function is a false one.
        others = sorted({f"{r.function}:{r.line or '?'}" for r in rejections
                         if r.function != entry.place["in"]})
        return Verdict(REJECT, message=", ".join(others))
    if None in here:
        return Verdict(NO_PLACE)
    found = ", ".join(f"{r.function}:{r.line or '?'}" for r in rejections)
    return Verdict(WRONG_PLACE, message=f"expected {entry.place['in']} at "
                   f"{entry.place['lines']}, got {found}")


def profile(source: str) -> list[str]:
    chosen = re.search(r"^//@ execution-profile: (\S+)$", source, re.M)
    return ["--execution-profile", chosen[1]] if chosen else []


def primary_sites(report: region_check.Report, source: Path) -> list[list]:
    """Preserve primary identity while normalizing the copied source filename."""
    source = source.resolve()
    def identity(file: str) -> str:
        path = Path(file)
        if not path.is_absolute():
            path = source.parent / path
        return "$source" if path.resolve() == source else str(path.resolve())
    return sorted([[r.kind, r.function, identity(r.file),
                    r.line, r.column] for r in report.rejections],
                  key=lambda row: json.dumps(row))


@dataclass
class Measured:
    got: str
    verdict: Verdict
    # Whether an internal error also happens without the new checker.
    todays: bool = False
    # What the new checker says about a program that something else stopped first. No verdict:
    # such a program counts as not judged. But a wrong one that it would accept has to be seen.
    behind: str = ""
    # The new checker accepts it, and it did not run, because today's compiler does not build it.
    unbuilt: bool = False
    primary: list | None = None


def behind_stop(entry: Entry, output: str) -> str:
    for mark in ("past-refusal ", "beside-error "):
        if lines := marked_lines(output, mark):
            try:
                report = region_check.read("\n".join(f"region-check {line}" for line in lines))
            except region_check.NotJudged:
                continue
            if report.counts["rejected"]:
                return placed(entry, report.rejections).kind
            if report.counts["unsupported"]:
                return WRONG_FUNCTION if accepts_wrong_function(entry, "", report) else "unsupported"
            if report.reached:
                return ACCEPT
    return "nothing"


def measure(entry: Entry, options: Options, work: Path) -> Measured:
    name = entry.name.replace("/", "-")
    source = entry.program.read_text(encoding="utf-8")
    (work / f"{name}.gti").write_text(source, encoding="utf-8")
    command = [*options.compiler, f"{name}.gti", *profile(source)]
    mir = work / f"{name}.mir"
    status, output = invoke([*command, "--emit-mir", "-o", str(mir)], work)
    if options.proof and not options.proof.search(output):
        raise ValueError(f"{entry.name}: the output lacks /{options.proof.pattern}/, so nothing "
                         "shows that the selected checker ran")
    verdict, exit_status, unbuilt = classify_gti(status, output), None, False
    if options.new:
        verdict = shadow_verdict(
            entry, status, output, source,
            mir.read_text(encoding="utf-8") if mir.exists() else None, options.strict)
        if verdict.kind == NOT_REACHED and not options.strict and ENFORCING in options.compiler:
            verdict = enforced_verdict(entry, status, output, source, f"{name}.gti") or verdict
    primary = None
    if options.new:
        try:
            primary = primary_sites(region_check.read(output), work / f"{name}.gti")
            if (options.strict and verdict.kind not in BROKEN
                    and any(site[2] != "$source" for site in primary)):
                verdict = Verdict(WRONG_PLACE, message="primary rejection belongs to a different source file")
        except region_check.NotJudged:
            pass
    mir.unlink(missing_ok=True)
    if options.execute and verdict.kind == ACCEPT and entry.expect == ACCEPT:
        binary = work / name
        status, output = invoke([*command, "-O0", "-o", str(binary)], work)
        if status == 0:
            exit_status = invoke([str(binary)], work)[0]
            binary.unlink()
        elif not options.new:
            verdict = classify_gti(status, output)
        else:  # that says nothing about the new checker
            unbuilt = True
    todays = options.new and verdict.kind in BROKEN and classify_gti(*invoke(
        [part for part in command if part != region_check.ENVIRONMENT]
        + ["--emit-mir", "-o", os.devnull], work)).kind in BROKEN
    behind = ""
    if options.new and (verdict.kind in BROKEN or verdict.kind == NOT_REACHED):
        behind = behind_stop(entry, invoke([
            region_check.ENVIRONMENT + ",past-refusals,beside-errors" if part == region_check.ENVIRONMENT else part
            for part in command] + ["--emit-mir", "-o", os.devnull], work)[1])
    return Measured(result(entry, verdict, exit_status), verdict, todays, behind, unbuilt, primary)


def select(args: argparse.Namespace) -> list[Entry]:
    entries = [e for e in load(args.reviewer)
               if any(fnmatchcase(e.name, pattern) for pattern in args.only or ["*"])]
    if not entries:
        raise ValueError("no entry matches")
    return entries


def run(args: argparse.Namespace) -> int:
    entries, known = select(args), gaps(args.checker)
    strict = getattr(args, "strict", False)
    skipped = []
    everything = load(args.reviewer)
    if unknown := known.keys() - {entry.name for entry in everything}:
        raise ValueError(f"known_gaps.json names no entry: {', '.join(sorted(unknown))}")
    new = args.checker == "new"
    if new:
        if pointless := sorted(e.name for e in everything if e.only_today and e.name in known):
            raise ValueError(f"the new checker does not judge these gaps: {', '.join(pointless)}")
        if left := [entry for entry in entries if entry.only_today]:
            print(f"{len(left)} programs only for today's checker:" + "".join(f"\n  {e.name}: {e.only_today}" for e in left))
        skipped = [entry.name for entry in entries if entry.only_today]
        if strict:
            skipped = []  # Run the original fault placement; a second fault never substitutes for it.
        else:
            entries = [entry for entry in entries if not entry.only_today]
        # A rejection is judged together with its valid pair.
        there = {entry.name for entry in entries}
        pairs = {entry.pair for entry in entries if entry.pair} - there
        entries += [entry for entry in everything if entry.name in pairs]
    environment = [*args.compiler_env,
                   *([region_check.ENVIRONMENT] if new else [])]
    compiler = [*(["env", *environment] if environment else []),
                str(args.compiler.resolve(strict=True)), *args.compiler_arg]
    options = Options(compiler, new, not args.no_run,
                      re.compile(args.proof) if args.proof else None, strict)
    with tempfile.TemporaryDirectory(prefix="gti-reports-") as folder:
        with ThreadPoolExecutor(args.jobs) as pool:
            measured = dict(zip((e.name for e in entries), pool.map(
                lambda e: measure(e, options, Path(folder)), entries)))
    results = {name: measure.got for name, measure in measured.items()}
    both = undiscriminating(entries, results)
    if new:
        results |= dict.fromkeys(both, WITH_PAIR)
    findings = judge(entries, results, known, strict, new and ENFORCING in environment)
    if strict:
        for entry in entries:
            measured_entry = measured[entry.name]
            if measured_entry.unbuilt:
                findings.append(Finding(entry, measured_entry.got, "accepted program was not built and executed"))
            if measured_entry.behind:
                findings.append(Finding(entry, measured_entry.got, "a verdict behind another failure is not qualification"))
            if entry.expect == REJECT and measured_entry.got == REJECT and measured_entry.verdict.message:
                findings.append(Finding(entry, measured_entry.got, "rejection also reports another function: " + measured_entry.verdict.message))
    wrong = [e for e in entries if results[e.name] != e.expect
             and (results[e.name], e.expect) != (TAKEN_BACK, ACCEPT)
             or known.get(e.name, {}).get("got") == e.expect]
    print(f"{len(entries)} programs, {len({e.report for e in entries})} reports; "
          f"checker: {args.checker}")
    for expect in (REJECT, ACCEPT):
        counts = Counter(results[e.name] for e in entries if e.expect == expect)
        print(f"  must {expect}: {counts.pop(expect, 0)} right"
              + "".join(f", {count} {got}" for got, count in sorted(counts.items())))
    # Never the first number without the second: a checker that judges nothing accepts nothing.
    wrong_ones = [results[e.name] for e in entries if e.expect == REJECT]
    unjudged = sum(got not in (REJECT, WITH_PAIR, WRONG_PLACE, NO_PLACE)
                   and not got.startswith(ACCEPT) for got in wrong_ones)
    print(f"  {sum(got.startswith(ACCEPT) for got in wrong_ones)} of the "
          f"{len(wrong_ones) - unjudged} judged programs that must be rejected are accepted, "
          f"confirmed or not; {unjudged} were not judged")
    if TAKEN_BACK in wrong_ones:
        print(f"  {wrong_ones.count(TAKEN_BACK)} of those would be accepted but for an error of "
              "today's checker")
    if new:
        more = {e.name: measured[e.name].verdict.message for e in entries
                if e.expect == results[e.name] == REJECT and measured[e.name].verdict.message}
        print(f"  {len(more)} of the right rejections come with a false one in another function"
              + "".join(f"\n    {name}: also {places}" for name, places in more.items()))
        for expect in (REJECT, ACCEPT):
            behind = Counter(measured[e.name].behind for e in entries if e.expect == expect and measured[e.name].behind)
            print(f"  behind something else that stops them, no verdicts: {behind.total()} that must {expect}: "
                  + ", ".join(f"{count} {got}" for got, count in sorted(behind.items())))
        hidden = {e.name for e in entries if e.expect == REJECT and measured[e.name].behind in (ACCEPT, WRONG_FUNCTION)}
        listed = {name for name, gap in known.items() if "behind" in gap}
        for name in sorted(hidden):
            print(f"    wrong, and accepted there: {name}: {known.get(name, {}).get('behind', 'NOT LISTED')}")
        findings += [Finding(e, measured[e.name].behind, "accepted behind something else that stops it, and not listed")
                     for e in entries if e.name in hidden - listed]
        findings += [Finding(e, measured[e.name].behind, "no longer accepted behind a stop: remove `behind`")
                     for e in entries if e.name in listed - hidden]
        todays = sum(measure.todays for measure in measured.values())
        unbuilt = [name for name, measure in measured.items() if measure.unbuilt]
        print(f"  {len(unbuilt)} accepted programs did not run, because today's compiler does not build them"
              + "".join(f"\n    {name}" for name in unbuilt))
        print(f"  {todays} of the internal errors happen without the new checker too")
        unfinished = sum(m.verdict.message == INCOMPLETE for m in measured.values())
        print(f"  {unfinished} programs have {INCOMPLETE}")
    print(f"  {len(both)} of the rejections prove little: the valid pair is rejected too")
    if args.gaps:
        print("".join(f"  {name}: rejected together with its valid pair\n" for name in both),
              end="")
        for entry in wrong:
            verdict = measured[entry.name].verdict
            where = known.get(entry.name, {}).get("report", "NOT LISTED")
            print(f"  {entry.name}: {results[entry.name]} instead of {entry.expect} "
                  f"({where}) {' '.join(verdict.codes)}")
    for finding in findings:
        why = (measured[finding.entry.name].verdict.message
               if finding.got in (NOT_JUDGED, UNCHECKED, CRASHED, WRONG_PLACE, WRONG_FUNCTION) else finding.entry.why)
        print(f"FAIL {finding.entry.name} ({finding.entry.report}): {finding.problem}\n"
              f"     {why}\n     {finding.entry.program}")
    print(f"{len(wrong)} known gaps, {len(findings)} failures" if not findings
          else f"{len(findings)} failures")
    problems = [f"{finding.entry.name}: {finding.problem}" for finding in findings]
    if strict:
        problems += [f"{name}: skipped because it only exercises today's checker" for name in skipped]
    if getattr(args, "json", None):
        args.json.write_text(json.dumps({"schema": 1, "strict": strict,
            "inventory": [entry.name for entry in entries], "skipped": skipped,
            "results": {entry.name: {"expected": entry.expect, "got": results[entry.name],
                "unbuilt": measured[entry.name].unbuilt, "behind": measured[entry.name].behind,
                "message": measured[entry.name].verdict.message,
                "primary_sites": measured[entry.name].primary} for entry in entries},
            "problems": problems}, indent=1) + "\n", encoding="utf-8")
    for name in skipped if strict else []:
        print(f"FAIL {name}: skipped in qualification")
    return 1 if problems else 0


def rust(args: argparse.Namespace) -> int:
    rustc = shutil.which(args.rustc)
    if rustc is None:
        raise ValueError(f"{args.rustc} not found")
    entries = [entry for entry in select(args) if "verdict" in entry.rust]

    def check(entry: Entry, work: Path) -> str:
        name = entry.name.replace("/", "-")
        verdict = classify_rust(*invoke(
            [rustc, "--edition", "2021", "--crate-name", "report", "-o", str(work / name),
             str(entry.rust_file)], work))
        if [verdict.kind, verdict.codes] != [entry.rust["verdict"], entry.rust.get("codes", [])]:
            return f"recorded {entry.rust}, got {verdict.kind} {verdict.codes} {verdict.message}"
        # An unsafe Rust program can be accepted and still read freed memory.
        if verdict.kind == ACCEPT == entry.expect and (status := invoke([str(work / name)], work)[0]):
            return f"exit status {status}"
        return ""

    with tempfile.TemporaryDirectory(prefix="gti-reports-") as folder:
        with ThreadPoolExecutor(args.jobs) as pool:
            problems = list(pool.map(lambda e: check(e, Path(folder)), entries))
    for entry, problem in zip(entries, problems):
        if problem:
            print(f"FAIL {entry.name}: {problem}")
    print(f"{len(entries)} Rust programs, {sum(map(bool, problems))} failures; "
          + invoke([rustc, "--version"], ROOT)[1].strip())
    return 1 if any(problems) else 0


def show(args: argparse.Namespace) -> int:
    for entry in select(args):
        print(f"// {entry.name}: {entry.report}, must be {entry.expect}ed. {entry.why}")
        for label in ("place", "pair", "repaired", "approximate", "differs", "note"):
            if getattr(entry, label):
                print(f"// {label}: {getattr(entry, label)}")
        print(entry.program.read_text(encoding="utf-8"))
        print(f"// rustc: {json.dumps(entry.rust)}")
        if entry.rust_file.exists():
            print(entry.rust_file.read_text(encoding="utf-8"))
    return 0


def main(arguments: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, handler in (("run", run), ("rust", rust), ("show", show)):
        command = commands.add_parser(name)
        command.set_defaults(handler=handler)
        command.add_argument("--reviewer", type=Path, default=DATA / "reviewer")
        command.add_argument("--jobs", type=int, default=4)
        if name == "show":
            command.add_argument("only", nargs="+", help="glob over entry names")
            continue
        command.add_argument("--only", action="append", help="glob over entry names")
        if name == "rust":
            command.add_argument("--rustc", default="rustc")
            continue
        command.add_argument("--compiler", type=Path, default=ROOT / "build-release" / "gti")
        command.add_argument("--checker", choices=CHECKERS, default="current",
                             help="whose verdicts and known gaps apply")
        command.add_argument("--compiler-arg", action="append", default=[],
                             help="extra compiler argument; write --compiler-arg=--flag")
        command.add_argument("--compiler-env", action="append", default=[],
                             metavar="NAME=VALUE")
        command.add_argument("--proof", metavar="REGEX",
                             help="output every run must have, to show which checker ran")
        command.add_argument("--no-run", action="store_true",
                             help="do not execute accepted programs")
        command.add_argument("--gaps", action="store_true", help="list the known gaps too")
        command.add_argument("--strict", action="store_true", help="complete inventory with exact outcomes, no known-gap exemptions")
        command.add_argument("--json", type=Path, help="complete structured inventory and results")
    args = parser.parse_args(arguments)
    if getattr(args, "strict", False) and (args.only or args.no_run or args.gaps or args.reviewer != DATA / "reviewer"):
        parser.error("--strict cannot narrow the inventory, skip execution, replace reviewer inputs, or allow gaps")
    return args.handler(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError) as error:
        print(f"borrow reports: {error}", file=sys.stderr)
        sys.exit(1)
