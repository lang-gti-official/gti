#!/usr/bin/env python3

"""Check a borrow checker against every use-after-free ever reported.

    python3 scripts/debug/borrow_reports.py run --compiler build/gti
    python3 scripts/debug/borrow_reports.py run --compiler build/gti --checker new \\
        --compiler-env GTI_REGION_CHECK=1 --proof 'region-check summary: mir='
    python3 scripts/debug/borrow_reports.py run --only 'i1101_*'
    python3 scripts/debug/borrow_reports.py rust
    python3 scripts/debug/borrow_reports.py show i46_view_field_returned

`borrow_reports/entries.json` lists one program for each form of each report. A
program that must be rejected names in `pair` the nearest valid one, so a checker that
rejects everything fails as surely as one that accepts everything. Where a program
lives says what today's checker does with it:

    tests/ui/borrow/reports/NAME.gti    right today, so `gti-test` runs it as well
    borrow_reports/gaps/NAME.gti        wrong today
    borrow_reports/reviewer/NAME.gti    written by a reviewer from the rules of RFC 0021
    borrow_reports/rust/[reviewer/]NAME.rs    the Rust equivalent

`borrow_reports/elsewhere.json` lists the reports that need more than one source file or
a forged compiler state, with the test that covers each.

`borrow_reports/known_gaps.json` lists, for each checker, the entries it gets wrong
and what it does instead. `run` fails on a wrong verdict that is not listed, on a
listed one that has changed, and on a listed one that is now right. In the last case
remove the line; for today's checker also move the program to `tests/ui`.

While the new checker only reports beside today's, its verdict is its `region-check
total` line and not the outcome of the compilation. `unsupported` means that it could
not judge a body, and `not reached` that an earlier error left it nothing to judge.
Neither is right for any program.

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
from debug.rust_borrow_comparison import (ACCEPT, GTI_BORROW, ICE, OTHER, REJECT, Verdict,
                                          classify_gti, classify_rust, invoke)

ROOT = Path(__file__).resolve().parents[2]
DATA = Path(__file__).resolve().parent / "borrow_reports"
RIGHT_TODAY = ROOT / "tests" / "ui" / "borrow" / "reports"
CHECKERS = ("current", "new")
WRONG_RESULT = "wrong result"
UNSUPPORTED = "unsupported"
NOT_REACHED = "not reached"
REGION_SUMMARY = re.compile(r"^region-check summary: mir=(yes|no)\b", re.M)
REGION_TOTAL = re.compile(r"^region-check total: .*?\brejected=(\d+) unsupported=(\d+)", re.M)


@dataclass
class Entry:
    name: str
    expect: str
    why: str
    program: Path
    # An issue ("#46"), a pull request ("PR #885") or the document that asks for it.
    report: str = ""
    pair: str | None = None
    # rustc's verdict and codes, or the reason why there is no Rust program.
    rust: dict = field(default_factory=dict)
    # What was changed so that the reported program compiles, or what was added to it.
    repaired: str = ""
    # How the Rust program differs in structure, if it does.
    approximate: str = ""
    # Codes that count as a borrow rejection for this program only.
    codes: list[str] = field(default_factory=list)
    note: str = ""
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
        places = [d / file for d in (RIGHT_TODAY, DATA / "gaps") if (d / file).exists()]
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
        head = dict(re.findall(r"^// (RULE|EXPECT|WHY): *(.*)$", path.read_text(), re.M))
        if head.get("EXPECT") not in (ACCEPT, REJECT):
            raise ValueError(f"{path}: no EXPECT line")
        entries.append(Entry(f"reviewer/{path.stem}", head["EXPECT"], head.get("WHY", ""),
                             path, f"RFC 0021 {head.get('RULE', '')}".strip(),
                             **beside.get(path.stem, missing)))
    if not entries:
        raise ValueError(f"{directory}: no program")
    return entries


def load(reviewer: Path = DATA / "reviewer") -> list[Entry]:
    entries = reported() + reviewed(reviewer)
    check(entries)
    return entries


def check(entries: list[Entry]) -> None:
    """Refuses a data set that could pass without testing anything."""
    named = {entry.name: entry for entry in entries}
    if len(named) != len(entries):
        raise ValueError("two entries have the same name")
    for entry in entries:
        if entry.expect not in (ACCEPT, REJECT):
            raise ValueError(f"{entry.name}: expect must be accept or reject")
        if entry.expect == REJECT and not entry.name.startswith("reviewer/"):
            if entry.pair not in named or named[entry.pair].expect != ACCEPT:
                raise ValueError(f"{entry.name}: a rejected program needs a valid pair")
        verdict = entry.rust.get("verdict")
        if ("verdict" in entry.rust) == ("none" in entry.rust):
            raise ValueError(f"{entry.name}: give rustc's verdict or say why there is none")
        if verdict and (verdict != entry.expect) != bool(entry.differs):
            raise ValueError(f"{entry.name}: `differs` must explain a verdict unlike rustc's, "
                             "and only that")


def gaps(checker: str) -> dict[str, dict]:
    listed = json.loads((DATA / "known_gaps.json").read_text(encoding="utf-8"))[checker]
    return {item["name"]: item for item in listed}


def result(entry: Entry, verdict: Verdict, status: int | None = 0) -> str:
    """What the checker did with a program: accept, reject, ice, other or a wrong result."""
    if verdict.kind == OTHER and set(verdict.codes) <= GTI_BORROW | set(entry.codes):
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


def judge(entries: list[Entry], results: dict[str, str], known: dict[str, dict]) -> list[Finding]:
    findings = []
    for entry in entries:
        got, gap = results[entry.name], known.get(entry.name)
        if got == entry.expect:
            if gap:
                findings.append(Finding(entry, got, "is right now: update known_gaps.json"))
        elif not gap:
            findings.append(Finding(entry, got, f"must be {entry.expect}ed, got: {got}"))
        elif gap["got"] != got:
            findings.append(Finding(entry, got, f"known gap changed from {gap['got']} to {got}"))
    return findings


def shadow_verdict(output: str) -> Verdict | None:
    """The new checker's verdict while it only reports, or None if it says nothing."""
    summary, total = REGION_SUMMARY.search(output), REGION_TOTAL.search(output)
    if not summary or not total:
        return None
    if summary[1] == "no":
        return Verdict(NOT_REACHED)
    if int(total[1]):
        return Verdict(REJECT)
    return Verdict(UNSUPPORTED if int(total[2]) else ACCEPT)


def profile(source: str) -> list[str]:
    chosen = re.search(r"^//@ execution-profile: (\S+)$", source, re.M)
    return ["--execution-profile", chosen[1]] if chosen else []


def measure(entry: Entry, compiler: list[str], work: Path, execute: bool,
            proof: re.Pattern | None, new: bool = False) -> tuple[str, Verdict]:
    name = entry.name.replace("/", "-")
    source = entry.program.read_text(encoding="utf-8")
    (work / f"{name}.gti").write_text(source, encoding="utf-8")
    command = [*compiler, f"{name}.gti", *profile(source)]
    status, output = invoke([*command, "--emit-mir", "-o", os.devnull], work)
    if proof and not proof.search(output):
        raise ValueError(f"{entry.name}: the output lacks /{proof.pattern}/, so nothing "
                         "shows that the selected checker ran")
    verdict, exit_status = classify_gti(status, output), None
    shadow = shadow_verdict(output) if new else None
    verdict = shadow or verdict
    if execute and verdict.kind == ACCEPT and entry.expect == ACCEPT:
        binary = work / name
        status, output = invoke([*command, "-O0", "-o", str(binary)], work)
        if status and shadow:
            pass  # today's checker refuses to build it, which says nothing about the new one
        elif status:
            verdict = classify_gti(status, output)
        else:
            exit_status = invoke([str(binary)], work)[0]
            binary.unlink()
    return result(entry, verdict, exit_status), verdict


def select(args: argparse.Namespace) -> list[Entry]:
    entries = [e for e in load(args.reviewer)
               if any(fnmatchcase(e.name, pattern) for pattern in args.only or ["*"])]
    if not entries:
        raise ValueError("no entry matches")
    return entries


def run(args: argparse.Namespace) -> int:
    entries, known = select(args), gaps(args.checker)
    if unknown := known.keys() - {entry.name for entry in load(args.reviewer)}:
        raise ValueError(f"known_gaps.json names no entry: {', '.join(sorted(unknown))}")
    if args.checker == "new" and not args.proof:
        raise ValueError("--checker new needs --proof: output that shows which checker ran")
    compiler = [*(["env", *args.compiler_env] if args.compiler_env else []),
                str(args.compiler.resolve(strict=True)), *args.compiler_arg]
    proof = re.compile(args.proof) if args.proof else None
    with tempfile.TemporaryDirectory(prefix="gti-reports-") as folder:
        with ThreadPoolExecutor(args.jobs) as pool:
            measured = dict(zip((e.name for e in entries), pool.map(
                lambda e: measure(e, compiler, Path(folder), not args.no_run, proof,
                                  args.checker == "new"), entries)))
    results = {name: got for name, (got, _) in measured.items()}
    findings = judge(entries, results, known)
    wrong = [e for e in entries if results[e.name] != e.expect]
    print(f"{len(entries)} programs, {len({e.report for e in entries})} reports; "
          f"checker: {args.checker}")
    for expect in (REJECT, ACCEPT):
        counts = Counter(results[e.name] for e in entries if e.expect == expect)
        print(f"  must {expect}: {counts.pop(expect, 0)} right"
              + "".join(f", {count} {got}" for got, count in sorted(counts.items())))
    both = undiscriminating(entries, results)
    print(f"  {len(both)} of the right rejections prove little: the valid pair is rejected too")
    if args.gaps:
        print("".join(f"  {name}: rejected together with its valid pair\n" for name in both),
              end="")
        for entry in wrong:
            verdict = measured[entry.name][1]
            where = known.get(entry.name, {}).get("report", "NOT LISTED")
            print(f"  {entry.name}: {results[entry.name]} instead of {entry.expect} "
                  f"({where}) {' '.join(verdict.codes)}")
    for finding in findings:
        print(f"FAIL {finding.entry.name} ({finding.entry.report}): {finding.problem}\n"
              f"     {finding.entry.why}\n     {finding.entry.program}")
    print(f"{len(wrong)} known gaps, {len(findings)} failures" if not findings
          else f"{len(findings)} failures")
    return 1 if findings else 0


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
        if verdict.kind == ACCEPT and (status := invoke([str(work / name)], work)[0]):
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
        for label in ("pair", "repaired", "approximate", "differs", "note"):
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
                             help="whose known gaps apply")
        command.add_argument("--compiler-arg", action="append", default=[],
                             help="extra compiler argument; write --compiler-arg=--flag")
        command.add_argument("--compiler-env", action="append", default=[],
                             metavar="NAME=VALUE")
        command.add_argument("--proof", metavar="REGEX",
                             help="output every run must have, to show which checker ran")
        command.add_argument("--no-run", action="store_true",
                             help="do not execute accepted programs")
        command.add_argument("--gaps", action="store_true", help="list the known gaps too")
    args = parser.parse_args(arguments)
    return args.handler(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError) as error:
        print(f"borrow reports: {error}", file=sys.stderr)
        sys.exit(1)
