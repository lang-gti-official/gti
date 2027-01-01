#!/usr/bin/env python3

"""May the borrow checker of RFC 0021 become the default? Every small set of programs on one compiler.

    python3 scripts/debug/borrow_gate.py --compiler build/gti --rust-verdicts rustc.json
    python3 scripts/debug/borrow_gate.py --compiler build/gti --only valid --only examples
    python3 scripts/debug/borrow_gate.py --compiler build/gti --rust-verdicts rustc.json --record

The large comparison with rustc is `rust_borrow_comparison.py run`. This one takes minutes and
goes first. Its parts:

    borrow_gate/sets.json       hand-written programs, `borrow_gate/SET/PROGRAM.gti`
    borrow_gate/pairs.json      generated pairs, compared with the recorded verdicts of rustc.
                                `must_compile` is a list of valid ones that users can compile
                                today. None may be rejected at the switch, so no record excuses that,
                                but see refused_both.json
    borrow_gate/projects.json   the projects of `examples/`, built with the check
    examples                    each program in `examples/` that is not in a project
    past bugs                   `borrow_reports.py run --checker new`
    borrow_gate/library.json    `borrow_library_bodies.py`: every function of the library has a verdict
    borrow_gate/unproven.json   programs that get no verdict, one for each reason
    borrow_gate/old_errors.json each message of today's borrow and ownership errors: does it stay?
    borrow_gate/rules_that_stay.json
                                errors of today's compiler that the new checker relies on, each with a
                                pair of programs. Each still has to be reported
    borrow_gate/second_lock     programs that lock a mutex again while they hold it. They run, and the
                                second lock must never return

`sets.json` says for each program whether it must be rejected or accepted, and in which
functions or lines the error is. rustc or the author of the program said so, never a checker.
A rejection at another place proves nothing. `shared` names helpers that all programs of a set
contain; a rejection there alone says nothing about the program. `differs` is the reason why GTI
accepts what rustc refuses. `stopped_by` is the code of a rule about types that refuses the program
with either checker, so that it stays without a verdict.

The gate fails if a wrong program is accepted, if the compiler crashes, if a set has fewer
programs than it lists, or if GTI refuses a program for a reason that is not about borrows. It
also fails for each program that isn't judged right and isn't in `borrow_gate/known.json`, and
for each one there that got worse. `--record` writes that file from the run. It leaves out a
set with an accepted wrong program or a crash. The list has to be empty before the switch, but
for what is decided to stay unsupported.

It holds for a run with the new checker as the default. `borrow_gate/known_reasons.json` gives each
entry its reason, and says what today's checker does.

`borrow_gate/refused_both.json` lists programs of `must_compile` that neither checker accepts any
more, each with its number and issue. They are printed at every run and count as no pass.

What the checker can't prove must be an error once it is the default. `--default-setting NAME=VALUE`
is the environment that makes it so, or an empty text if nothing is needed. With it the gate
compiles each program a second time as a user does: one that isn't accepted has to end with an
error, and an accepted one has to compile. Without it the gate says that this is not tested.
A setting that isn't empty also gives the verdicts themselves: today's checker is off then, so its
errors and internal errors hide nothing. If the compiler stops with a borrow error before there is a
body to judge, that error is the verdict, as in `rust_borrow_comparison.py run --enforce`. A body
that is rejected behind it gives a second place. An internal error is a crash then, so it fails the
gate whatever the program should do, and no list can excuse it.

Generated comparisons retain the exit value of each accepted program at O0 and O3.
Use --replay-reviews with an independent review for each exact observation that
needs interpretation. Each JSON list entry supplies key, evidence_sha256 from
the replay, review reference, reasons keyed by every unresolved tag and an
expected_exit (null except for an expected nonzero program result). Changes to
a compiler, library, Rust record, tool, program, diagnostic location or result
require a new review. Rust differences also require --decisions. No review
can replace a missing verdict, construction failure, crash or failed build.

`borrow_gate/decisions.json` is the list for --decisions. An entry holds a pair for which a written
argument in evidence.md says why GTI may differ from rustc. That is no approval by the owner, and a
new entry needs the reviewer's yes first. Each run with the list prints how many there are and their names.

Beside its numbers the gate prints what no program covers (`rust_borrow_not_generated.json`).
Set GTI_SWEEP_PAUSE to a file name to make it wait while that file exists.
"""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from fnmatch import fnmatchcase
import json
import hashlib
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_library_bodies, borrow_old_errors, borrow_replay, region_check
from debug.borrow_reports import profile
from debug.rust_borrow_model import find_route
from debug.rust_borrow_comparison import (ENFORCED_BORROW, GTI_BORROW, GTI_ICE, GTI_NO_PROOF, NOT_GENERATED, NOT_OURS, REJECT, UNSUPPORTED as NO_PROOF,
                                          audit_classes, cases, classify_enforced, functions_at, invoke, load_rust,
                                          opened, print_not_generated, render)

ROOT = Path(__file__).resolve().parents[2]
DATA = Path(__file__).resolve().parent / "borrow_gate"
KNOWN, UNPROVEN = DATA / "known.json", DATA / "unproven.json"
REFUSED_BOTH_FILE = DATA / "refused_both.json"
DECIDED = "different from rustc, with a written argument"
REFUSED_BOTH = "refused before and after the switch"   # No pass: a valid program that neither checker accepts.
RIGHT, UNSUPPORTED, ELSEWHERE, SHARED = "right", "unsupported", "rejected elsewhere", "rejected in a shared function"
FALSE, NOT_JUDGED, INVALID, CRASH, ACCEPTED = "wrongly rejected", "not judged", "not valid GTI", "crash", "WRONGLY ACCEPTED"
# From harmless to worst. A program may stay where the list of known ones has it, or get better.
RANK = {RIGHT: 0, DECIDED: 0, REFUSED_BOTH: 0, UNSUPPORTED: 1, SHARED: 2, ELSEWHERE: 3, FALSE: 3, NOT_JUDGED: 4, INVALID: 5, CRASH: 6, ACCEPTED: 7}
NEVER_KNOWN = (INVALID, CRASH, ACCEPTED)
PAST, BESIDE = "past-refusal ", "beside-error "
NAMES = "a written lifetime", "the end of its storage", "the end of its value", "an operation", "an element of a cursor", "an element of a loop", \
    "the object that the method consumes", "a called body's access, in code that another part of the program chooses", "a receiver after its arguments"
REASON = re.compile(r" (without|not|that|whose|its|with|between|of a mutable global|through a callable|async|too|from a|into a"
                    r"|lost|joins|malformed|crosses|missing|written|before|known)\b|\b(async|intrinsic|operation|aggregate|cursor) ?|"
                    r"deref|function pointer|element of|index of|update of")


@dataclass
class Found:
    kind: str                       # accept, reject, unsupported, or one of the outcomes above
    places: list[tuple[str, int | None]] = field(default_factory=list)
    why: str = ""
    causes: tuple[str, ...] = ()    # of an outcome that is not `accept`, without names of the program
    accepted: tuple[str, ...] = ()  # functions of which every body is accepted
    second: bool = False            # judged in an analysis of its own, without today's borrow errors
    default: str = ""               # what is wrong with the compiler's answer when the checker is the default
    report: region_check.Report | None = None
    counted: bool = False           # its bodies were counted in the MIR too
    status: int = 0
    output: str = ""
    beside: Found | None = None     # of a program that is not judged: what the checker says beside an internal error


def judge(status: int, output: str, source: str = "", mir: str | None = None,
          diagnostics: set[str] | None = None, strict: bool = False) -> Found:
    """What the new checker says about one program.

    Its own count of the bodies is no proof that it saw all. They are counted again in `mir`, what the
    compiler emitted, and the plain functions in `source`. A program that is refused has no MIR.
    """
    if status < 0 and output.startswith("stopped "):
        return Found(NOT_JUDGED, why=output)
    if status not in (0, 1, 65):
        return Found(CRASH, why=f"exit {status}")
    lines = output.splitlines()
    if strict and (region_check.refusal(output) or any(line.startswith((PAST, BESIDE)) for line in lines)):
        return Found(NOT_JUDGED, why="inspection gap or diagnostic-only analysis")
    if any(line.startswith(PAST + "summary") for line in lines):
        # The report without the borrow errors of today's checker takes the place of the first one.
        lines = ["region-check " + line.removeprefix(PAST) if line.startswith(PAST) else line
                 for line in lines if not line.startswith("region-check ")]
    said = region_check.refusal(output) or next(iter(re.findall(r"error\[.*", output)), "")
    codes = set(re.findall(r"error\[(GTI-\w+)\]", output))
    if not status and codes:
        return Found(NOT_JUDGED, why="error diagnostics with a successful exit status")
    # A valid program is refused for its borrows only.
    if codes and not codes & ((diagnostics or GTI_BORROW) | {GTI_ICE}) and not NOT_OURS.match(said.removeprefix(region_check.REFUSED_TODAY)):
        return Found(INVALID, why=said[:200])
    try:
        report = region_check.read("\n".join(lines))
    except region_check.NotJudged as reason:
        return Found(NOT_JUDGED, why=said[:200] or str(reason))
    if not report.reached or GTI_ICE in codes:
        return Found(NOT_JUDGED, why=said[:200] or "nothing was checked")
    if unaccounted := [count for count in re.findall(r"\bunaccounted=(\d+)", output) if count != "0"]:
        return Found(NOT_JUDGED, why=f"unaccounted bodies: {' '.join(unaccounted)}")
    try:
        region_check.check_coverage(report, source, mir)
        if strict and (left := region_check.left_out(report)):
            raise region_check.NotJudged(left)
    except region_check.NotJudged as reason:
        return Found(NOT_JUDGED, why=str(reason), report=report)
    kind = ("reject" if report.counts["rejected"] else "unsupported" if report.counts["unsupported"] else "accept")
    causes = {r.kind for r in report.rejections} if kind == "reject" else set(report.reasons)
    return Found(kind, [(r.function, r.line) for r in report.rejections], "; ".join(sorted(set(report.reasons))),
                 tuple(sorted(causes)), tuple(sorted({name for name, _ in report.bodies.values() if region_check.accepts(report, name)})),
                 report=report, counted=mir is not None)


def crashed_by_default(output: str) -> Found | None:
    """An internal error with the new checker on. It is a crash, whatever the program should do."""
    message = next(iter(re.findall(rf"error\[{GTI_ICE}\]: (.*)", output)), None)
    return None if message is None else Found(CRASH, why=message[:200])


def refused_by_default(status: int, output: str, source: str, name: str) -> Found | None:
    """The verdict of a compiler with the new checker on that stops with borrow errors before a body is judged."""
    verdict = classify_enforced(status, output)
    if verdict.kind not in (REJECT, NO_PROOF):
        return None
    places = [(function, int(line)) for file, line, column in re.findall(r"^([^\n]+?):(\d+):(\d+): error\[GTI-", output, re.M) if Path(file).name == name
              for function in functions_at(source, f":{line}:{column}: error[GTI-S0000]:") or [""]]
    return Found("reject" if verdict.kind == REJECT else "unsupported", places, verdict.message, tuple(verdict.codes))


def judge_beside(output: str, source: str = "") -> Found | None:
    """What the new checker says of the MIR that an internal error of today's compiler left behind. No verdict, but the same mistake as one."""
    if BESIDE + "summary" not in output:
        return None
    return judge(0, "\n".join("region-check " + line.removeprefix(BESIDE) for line in output.splitlines() if line.startswith(BESIDE)), source)


def source_reasons(folder: Path) -> dict[str, str]:
    """The texts in the checker's source that read like a reason for no verdict, and their files.

    A name such as "a borrow" is no reason. Each reason says what is missing or wrong.
    """
    found: dict[str, str] = {}
    for file in sorted([*folder.glob("*.cpp"), *folder.glob("*.h")]):
        text = re.sub(r"^\s*//.*$", "", file.read_text(encoding="utf-8"), flags=re.M)
        for literal in re.finditer(r'"(?:[^"\\\n]|\\.)*"(?:\s*"(?:[^"\\\n]|\\.)*")*', text):
            whole = "".join(re.findall(r'"((?:[^"\\\n]|\\.)*)"', literal[0]))
            if re.match(r"(an?|the|operands|needs|every) ", whole) and REASON.search(whole) and whole not in NAMES:
                found.setdefault(whole.rstrip(": "), file.name)
    return found


def forged_reasons(folder: Path) -> dict[str, str]:
    """The reasons that a unit case reaches by changing a fact of a real program, with the name of the case."""
    found = {}
    for file in sorted((folder / "unit").glob("region_unreached_*.cpp")):
        text = re.sub(r'"\s*\n\s*"', "", file.read_text(encoding="utf-8"))
        for case in re.split(r"\nGTI_UNIT_TEST\(", text)[1:]:
            if reason := re.search(r'forged\(\s*"([^"]+)"', case):
                found[reason.group(1).strip()] = case[:case.index(")")]
    return found


def tested_reasons(folder: Path) -> str:
    """What the unit cases name, and what the programs of `region_programs` have to be told."""
    units = [re.sub(r'"\s*\n\s*"', "", file.read_text(encoding="utf-8")) for file in sorted((folder / "unit").glob("region_*.cpp"))
             if not file.name.startswith("region_unreached_")]
    wanted = [line for file in sorted((folder / "region_programs").rglob("*.gti"))
              for line in file.read_text(encoding="utf-8").splitlines() if line.startswith("//!")]
    return "\n".join(units + wanted)


# Native RFC diagnostics are accepted only by explicit strict replay.
STRICT_NATIVE_CODES = borrow_replay.STRICT_NATIVE_CODES


def as_default(found: Found, status: int, output: str, diagnostics: set[str] | None = None,
               strict: bool = False, cwd: Path | None = None) -> str:
    """Normal compilation must prove the same decision, not merely fail somewhere."""
    if status not in (0, 1, 65):
        return f"the compiler stops with {status}"
    codes = set(re.findall(r"error\[(GTI-\w+)\]", output))
    if status and not codes:
        return "it fails without an error message"
    if not status and codes:
        return "it reports an error but exits successfully"
    if found.kind == "accept":
        return "accepted, and as the default it is refused: " + ", ".join(sorted(codes)) if status else ""
    if not status:
        return f"it compiles although the checker says: {found.kind} {found.why[:120]}".rstrip()
    if found.kind in (NOT_JUDGED, INVALID) and not strict and codes and GTI_ICE not in codes:
        return ""   # Refused for another reason. The program stays on the list as not judged.
    allowed = set(STRICT_NATIVE_CODES.values()) if strict else diagnostics if diagnostics is not None else GTI_BORROW
    if not codes or not codes <= allowed or GTI_ICE in codes:
        return "the error is unrelated to this borrow proof: " + ", ".join(sorted(codes))
    if strict:
        blocks = diagnostic_blocks(output)
        report = found.report
        if report is None or report.proofs.keys() != report.bodies.keys() or "-" in report.proofs.values():
            return "no complete source-qualified body proof is available for the default rejection"

        expected = []
        def identity(body: str, verdict: str) -> dict[str, str]:
            kind, owner = body.split()
            return {"compilation": report.proofs[body], "body-kind": kind, "body-owner": owner, "verdict": verdict}
        def absolute(file: str) -> Path:
            return (Path(file) if Path(file).is_absolute() else (cwd or Path.cwd()) / file).resolve()
        for rejection in report.rejections:
            code = STRICT_NATIVE_CODES.get(rejection.kind)
            if not code or not rejection.borrow_file or (rejection.borrow_file == "-" and (rejection.borrow_line or rejection.borrow_column)):
                return "missing rejection kind or source-qualified borrow origin"
            proof = identity(rejection.body, "rejected") | {"kind": rejection.kind,
                "borrow-line": str(rejection.borrow_line), "borrow-column": str(rejection.borrow_column), "borrow-file": rejection.borrow_file}
            expected.append((code, proof, (absolute(rejection.file), rejection.line, rejection.column)))
        for body, (_, verdict) in report.bodies.items():
            if verdict == "unsupported":
                expected.append((STRICT_NATIVE_CODES["unsupported"], identity(body, verdict), None))
        if not expected or len(blocks) != len(expected):
            return "native errors do not correspond one-to-one to shadow decisions"
        used = set()
        for code, proof, location in expected:
            matching = [n for n, (file, line, column, actual_code, text) in enumerate(blocks)
                        if actual_code == code and native_proofs(text) == [proof]
                        and (location is None or location == (absolute(file), line, column))]
            if len(matching) != 1 or matching[0] in used:
                return "native rejection identity/location is missing, duplicate or ambiguous"
            used.add(matching[0])

    return ""


def native_proofs(text: str) -> list[dict[str, str]]:
    proofs = []
    for line in re.findall(r"^help: region-proof[ \t]+([^\n]*)$", text, re.M):
        pairs = re.findall(r"(\S+)=(\S+)", line)
        if len({key for key, _ in pairs}) == len(pairs):
            proofs.append(dict(pairs))
    return proofs


def diagnostic_blocks(output: str) -> list[tuple[str, int, int, str, str]]:
    """Keep a native diagnostic and its notes together; another error cannot lend its proof."""
    matches = list(re.finditer(r"^([^\n]+?):(\d+):(\d+): error\[(GTI-\w+)\]:.*$", output, re.M))
    return [(match[1], int(match[2]), int(match[3]), match[4], output[match.start():matches[n + 1].start() if n + 1 < len(matches) else len(output)])
            for n, match in enumerate(matches)]


def replaced_errors(source: Path) -> set[str]:
    """The errors of today's compiler that `past-refusals` overlooks, from the checker's source."""
    text = source.read_text(encoding="utf-8") if source.exists() else ""
    found = re.search(r"replaced\[\] = \{(.*?)\}", text, re.S)
    return set(re.findall(r"GTI-\w+", found[1])) if found else set()


def second_lock_outcome(program: Path, start: float = 20, wait: float = 3) -> str:
    """What a program does that prints `before` with one guard and `after` with the second. A slow start is not a pass."""
    child = subprocess.Popen([program], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    lines: queue.Queue[str | None] = queue.Queue()

    def read() -> None:
        for line in child.stdout:
            lines.put(line.decode().strip())
        lines.put(None)
    reader = threading.Thread(target=read)
    reader.start()
    try:
        seen, limit = [], start
        while True:
            try:
                line = lines.get(timeout=limit)
            except queue.Empty:
                return "waits" if seen == ["before"] else f"stopped after {seen}"
            if line is None:
                status = child.wait()
                return "returned" if seen[:1] == ["before"] and seen[-1] == "after" and status == 0 else f"ended with {status} after {seen}"
            seen.append(line)
            limit = wait
    finally:
        child.kill()
        child.wait()
        reader.join()
        child.stdout.close()


def rule_fails(code: str, bad: tuple[int, set[str]], good: tuple[int, set[str]], refused: bool = False,
               beside: str = "") -> list[str]:
    """What is wrong with a rule that has to stay. Another error beside it would hide that it is gone, unless it is listed."""
    wrong = []
    if bad[0] not in (0, 1, 65) or good[0] not in (0, 1, 65):
        wrong.append("invalid process status; no error proof")
    if bad[0] == 0:
        wrong.append(f"compiles, so {code} is gone")
    elif bad[1] != ({code, beside} if beside else {code}):
        wrong.append(f"stopped by {', '.join(sorted(bad[1])) or 'no error'}, not by {code} alone")
    if refused:
        if not good[0]:
            wrong.append("its valid twin compiles, but is listed as refused")
        elif good[1] != {code}:
            wrong.append(f"its valid twin is refused by {', '.join(sorted(good[1])) or 'no error'}, not by {code} alone")
    elif good[0]:
        wrong.append(f"its valid twin is refused: {', '.join(sorted(good[1])) or f'status {good[0]}'}")
    return wrong


def accepts_past_refusals(output: str) -> bool:
    """The report's first line only repeats today's error, so just the second check's own summary counts."""
    return bool(re.search(r"^(past-refusal|region-check) summary: .*\brejected=0 unsupported=0 errors=0\b", output, re.M))


def outcome(expected: dict, shared: list[str], found: Found) -> str:
    if found.kind not in ("accept", "reject", "unsupported"):
        # A wrong program that only an internal error stops counts as accepted.
        hidden = found.beside and expected["expect"] == "reject" and outcome(expected, shared, found.beside) == ACCEPTED
        return ACCEPTED if hidden else found.kind
    if found.kind == "unsupported":
        # Another body gets no verdict, and the one with the fault is accepted.
        blamed = expected.get("in", []) if expected["expect"] == "reject" else []
        if blamed and (any if expected.get("every") else all)(function in found.accepted for function in blamed):
            return ACCEPTED
        return UNSUPPORTED
    if expected["expect"] == "accept":
        return RIGHT if found.kind == "accept" else FALSE
    if found.kind == "accept":
        return ACCEPTED
    functions, lines = expected.get("in"), expected.get("lines")
    if functions or lines:
        at = [(function, line) for function, line in found.places
              if (not functions or function in functions) and (not lines or line in lines)]
        # `every`: each of the functions is wrong for itself, so one without an error is accepted.
        if expected.get("every") and not set(functions) <= {function for function, _ in at}:
            return ACCEPTED
        return RIGHT if at else ELSEWHERE
    return SHARED if all(function in shared for function, _ in found.places) else RIGHT


def worse(name: str, now: dict[str, str], known: dict[str, str], strict: bool = False) -> list[str]:
    """What fails: never allowed, not on the list, or worse than there."""
    return [f"{name}: {program}: {what}, known: {known.get(program, RIGHT)}" for program, what in now.items()
            if (strict and what not in (RIGHT, DECIDED)) or what not in RANK or what in NEVER_KNOWN
            or RANK[what] > RANK.get(known.get(program, RIGHT), -1)]


class Gate:
    def __init__(self, args: argparse.Namespace):
        self.args, self.compiler = args, str(args.compiler.resolve(strict=True))
        self.strict = getattr(args, "strict", False)
        # The environment that makes the new checker the only one, for the verdicts too.
        self.enforcing = [] if self.strict else (getattr(args, "default_setting", None) or "").split()
        self.evidence: dict[str, dict] = {}
        self.body_evidence: dict[str, dict] = {}
        self.body_refs: dict[str, str] = {}
        self.judged_instances: set[tuple[str, str, str]] = set()
        decisions = getattr(args, "decisions", None)
        self.decisions = load_decisions(decisions) if decisions else {}
        self.decided: set[str] = set()
        self.reviews = borrow_replay.load_reviews(getattr(args, "replay_reviews", None))
        self.tool_commit = ""
        self.known: dict[str, dict[str, str]] = json.loads(KNOWN.read_text(encoding="utf-8")) if KNOWN.exists() else {}
        self.now: dict[str, dict[str, str]] = {}
        self.problems: list[str] = []
        self.unbuilt: list[str] = []
        self.totals: Counter[tuple[str, str]] = Counter()
        self.judged: set[str] = set()   # names of all bodies with a verdict
        self.constants: dict[tuple[str, str], int] = {}  # the library's functions that only constants run: programs

    def wanted(self, name: str) -> bool:
        return any(fnmatchcase(name, pattern) for pattern in self.args.only)

    def check(self, source: Path, mode: str, negative_probe: bool = False) -> Found:
        # A program that needs the concurrent profile says so itself, or the compiler does.
        chosen = profile(source.read_text(encoding="utf-8"))
        text = source.read_text(encoding="utf-8")

        def ask(words: str, enforcing: list[str]) -> Found:
            with tempfile.NamedTemporaryFile(prefix="gti-gate-", suffix=".mir") as mir:
                status, output = invoke(["/usr/bin/env", *enforcing, f"GTI_REGION_CHECK={words}", self.compiler, source.name,
                                         *arguments, "--emit-mir", "-o", mir.name], source.parent)
                found = judge(status, output, text, Path(mir.name).read_text(encoding="utf-8") if status == 0 else None,
                              GTI_BORROW | set(getattr(self.args, "default_diagnostic", [])) | (set(STRICT_NATIVE_CODES.values()) if self.strict else set())
                              | (ENFORCED_BORROW | {GTI_NO_PROOF} if enforcing else set()), self.strict)
            if enforcing:
                found = crashed_by_default(output) or found
            if enforcing and found.kind == NOT_JUDGED:
                found = refused_by_default(status, output, text, source.name) or found
            found.status, found.output = status, output
            found.beside = judge_beside(output, text) if found.kind == NOT_JUDGED else None
            return found

        for arguments in (chosen, ["--execution-profile", "concurrent"]):
            found = ask("all", self.enforcing)
            if chosen or not re.search(r"error\[.*(execution.profile|concurrent)", found.output):
                break
        if self.enforcing and found.kind == "reject" and not found.report:
            # The error came before the bodies. One of them may have the fault that is listed.
            behind = ask("all,past-refusals,beside-errors", [])
            if behind.kind == "reject" and behind.report:
                found.places += behind.places
                found.second = True
        if self.enforcing and found.kind == NOT_JUDGED and ENFORCED_BORROW & set(re.findall(r"error\[(GTI-\w+)\]", found.output)):
            # A borrow error, and an error about types beside it, often only its result. The report says where the fault is.
            behind = ask("all,past-refusals,beside-errors", [])
            if behind.kind == "reject":
                behind.status, behind.output, behind.second = found.status, found.output, True
                found = behind
        # The word `past-refusals` makes the check an analysis of its own, so only what today's checker stops gets it.
        if not self.strict and mode != "all" and found.status and (found.kind == NOT_JUDGED or region_check.TAKEN_BACK in found.causes):
            found = ask("all," + mode.removeprefix("all,") + ",beside-errors", [])
            found.second = True
        if not self.strict and found.kind == NOT_JUDGED and found.beside is None and found.status:
            # The set does not ask for a verdict here, but an acceptance of a wrong program must not stay unseen.
            other = ask("all,past-refusals,beside-errors", [])
            found.beside = other.beside if other.kind == NOT_JUDGED else other
        self.note(found.report)
        if self.args.default_setting is not None:
            answer = self.compile(source, arguments, self.args.default_setting)
            found.default = self.default_proof(found, *answer, cwd=source.parent)
            if found.default:
                self.problems.append(f"as the default: {source.parent.name}/{source.name}: {found.default}")
        if self.strict:
            key = body_evidence_key(source, mode)
            self.body_evidence[key] = {"kind": found.kind, "mode": mode, "status": found.status,
                "input_sha256": hashlib.sha256(source.read_bytes()).hexdigest(), "compilation": str(source.resolve()).encode("utf-8").hex(),
                "independent_mir": found.counted, "normal_proof": found.default,
                "bodies": found.report.bodies if found.report else {},
                "proofs": found.report.proofs if found.report else {},
                "instances": found.report.instances if found.report else {},
                "other_instances": found.report.other_instances if found.report else {},
                "rejections": [vars(rejection) | {"file": Path(rejection.file).name} for rejection in found.report.rejections] if found.report else []}
            if found.report and (found.report.proofs.keys() != found.report.bodies.keys()
                                 or any(value != str(source.resolve()).encode("utf-8").hex() for value in found.report.proofs.values())):
                self.problems.append(f"coverage: {source.name}: incomplete or wrong source-qualified body inventory")
            if found.report:
                try:
                    region_check.audit_instances(found.report)
                except region_check.NotJudged as error:
                    self.problems.append(f"coverage: {source.name}: {error}")
            if found.kind == "accept" and not found.counted:
                self.problems.append(f"coverage: {source.name}: accepted without an independent MIR inventory")
            if not negative_probe and found.report and found.report.counts["unsupported"]:
                self.problems.append(f"coverage: {source.name}: unsupported bodies remain")
        return found

    def default_proof(self, found: Found, status: int, output: str, cwd: Path | None = None) -> str:
        if self.enforcing and found.second and found.kind == "reject" and status in (1, 65):
            codes = set(re.findall(r"error\[(GTI-\w+)\]", output))
            return "" if ENFORCED_BORROW & codes and GTI_ICE not in codes else "the error is unrelated to this borrow proof: " + ", ".join(sorted(codes))
        return as_default(found, status, output, set(getattr(self.args, "default_diagnostic", []) or (
            GTI_BORROW | ENFORCED_BORROW | {GTI_NO_PROOF} if self.enforcing else GTI_BORROW)), self.strict, cwd)

    def note(self, report: region_check.Report | None) -> None:
        if report:
            self.judged |= {name for name, _ in report.bodies.values()}
            represented = Counter()
            for body, facts in report.instances.items():
                if facts["file"] == "-" or facts["instance"] == "-":
                    continue
                key = (facts["file"], facts["offset"], facts["instance"])
                if facts["constant"] == "yes":
                    self.constants[key] = self.constants.get(key, 0) + 1
                    represented[(bytes.fromhex(facts["file"]).decode("utf-8", errors="replace"), report.bodies[body][0])] += 1
                if facts["omitted"] == "no" and report.bodies[body][1] in ("accepted", "rejected"):
                    self.judged_instances.add(key)
            for name, file in set(report.constant_only):
                if region_check.of_the_library(file) and represented[(file, name)] != 1:
                    key = (file, name)
                    self.constants[key] = self.constants.get(key, 0) + 1

    def library_constants(self) -> None:
        """The library's functions that only constants run. Another program has to judge each."""
        if not self.constants or self.args.only != ["*"]:
            return
        labels = {json.dumps(key): key for key in self.constants}
        self.report("library constants", {label: "accept" for label in labels}, {
            label: (RIGHT, "") if key in self.judged_instances else
            (NOT_JUDGED, "no fully judged identical declaration and instance") for label, key in labels.items()})

    def compile(self, source: Path, arguments: list[str], setting: str) -> tuple[int, str]:
        """As a user compiles it: without a report, and through the backend."""
        command = ["/usr/bin/env", "-u", "GTI_REGION_CHECK", "-u", "GTI_REGION_PROOF", *setting.split(), self.compiler, source.name,
                   *arguments, "--emit-llvm", "-o", os.devnull]
        normal = invoke(command, source.parent)
        if not self.strict:
            return normal
        annotated = invoke([*command[:5], "GTI_REGION_PROOF=1", *command[5:]], source.parent)
        without_proof = re.sub(r"^help: region-proof[^\n]*\n?", "", annotated[1], flags=re.M)
        if normal != (annotated[0], without_proof):
            return -2, "proof annotation changed normal compilation status or diagnostics"
        return annotated

    def unproven(self) -> None:
        """Each reason for no verdict. Once the checker is the default, each has to be an error."""
        if not self.wanted("unproven"):
            return
        listed = json.loads(UNPROVEN.read_text(encoding="utf-8"))
        known = {case.key: case for case in cases()}
        reached, gone, resolved, setting = 0, [], [], self.args.default_setting
        with tempfile.TemporaryDirectory(prefix="gti-gate-") as folder:
            for number, one in enumerate(listed["reasons"]):
                texts = [render(known[key]).gti for key in one.get("pairs", [])]
                texts += [(ROOT / name).read_text(encoding="utf-8") for name in one.get("programs", [])]
                for nth, text in enumerate(texts):
                    file = Path(folder) / f"unproven-{number}-{nth}.gti"
                    file.write_text(text, encoding="utf-8")
                    found = self.check(file, "all", negative_probe=True)
                    if found.kind == CRASH:
                        self.problems.append(f"unproven: {file.stem}: {found.why}")
                    if found.kind == one["kind"] and (found.kind == NOT_JUDGED or one["reason"] in found.why):
                        reached += 1
                        break
                else:
                    gone.append(one["reason"])
                    if texts and found.kind in ("accept", "reject") and not found.default:
                        resolved.append(one["reason"])
        print(f"without a verdict: {reached} of {len(listed['reasons'])} reasons have a program that reaches them"
              + (f", not: {'; '.join(gone)}" if gone else ""))
        # Every reason needs a program or a unit test: each one has to stop the compiler later.
        source = source_reasons(self.args.source / "src/compiler/regions")
        tests, forged = tested_reasons(self.args.source / "tests"), forged_reasons(self.args.source / "tests")
        proven = set(listed["forged"]["proven"])
        programs = [one["reason"] for one in listed["reasons"]]
        open_ = {text: file for text, file in source.items()
                 if text not in tests and not any(text in reason or reason in text for reason in programs)}
        cases_ = open_.keys() & forged.keys()
        open_ = {text: file for text, file in open_.items() if text not in cases_}
        explained = {text for group in listed["no_program"] for text in group["reasons"]}
        print(f"  {len(source)} reasons in the source: {len(source) - len(open_) - len(cases_)} with a program or a test, "
              f"{len(cases_ & proven)} with a forged case that fails without the reason, {len(cases_ - proven)} with one that nobody tried so, "
              f"{len(open_)} with an explanation only or nothing, {len(open_.keys() - explained)} of them without an explanation")
        for group in listed["no_program"]:
            print(f"    {len(open_.keys() & set(group['reasons']))}{'' if group['read'] else ' (its code was not read again)'}: {group['why']}")
        if source and (stale := sorted(explained - open_.keys())):
            print(f"    explained, but gone from the source or tested: {'; '.join(stale)}")
        explained_open = explained & open_.keys()
        open_ = {text: file for text, file in open_.items() if text not in explained}
        if not source:
            self.problems.append("unproven: no source of the checker here, so its reasons were not looked at")
        for file, texts in sorted(Counter(open_.values()).items()):
            print(f"    {file}: {texts}: " + "; ".join(text for text, where in open_.items() if where == file))
        self.evidence["negative probes"] = {"active": reached, "not_reproduced": gone, "resolved_with_replay": resolved}
        # A resolved reason is not required to remain unsupported.
        if source and (lost := sorted(proven - forged.keys())):
            self.problems.append(f"unproven: a forged case is gone: {'; '.join(lost)}")
        if self.strict:
            self.problems += [f"unproven: active reason not exercised: {reason}" for reason in gone if reason in source or reason not in resolved]
            self.problems += [f"unproven: no executable evidence for {reason}" for reason in sorted(open_)]
            self.problems += [f"unproven: explanation is not executable evidence: {reason}" for reason in sorted(explained_open)]
        if setting is None:
            print("  NOT TESTED: that each of them ends with an error once this checker is the default (--default-setting)")
        print("  before the switch:" + "".join(f"\n    {need}" for need in listed["before_the_switch"]), flush=True)

    def report(self, name: str, kinds: dict[str, str], results: dict[str, tuple[str, str]]) -> None:
        """`kinds`: must each program be rejected or accepted? `results`: its outcome and why."""
        self.problems += [f"{name}: {p}: missing result" for p in sorted(kinds.keys() - results.keys())]
        self.problems += [f"{name}: {p}: unexpected result" for p in sorted(results.keys() - kinds.keys())]
        self.evidence[name] = {"expected": kinds, "results": results}
        counts = {side: Counter(results[p][0] for p, kind in kinds.items() if kind == side and p in results) for side in ("reject", "accept")}
        for side, count in counts.items():
            self.totals.update({(side, what): number for what, number in count.items()})
        print(f"{name}: {len(results)} programs" + "".join(
            f"\n  must {side}: {count[RIGHT]} of {count.total()} right"
            + "".join(f", {number} {what}" for what, number in sorted(count.items()) if what != RIGHT)
            for side, count in counts.items() if count), flush=True)
        self.now[name] = {p: what for p, (what, _) in sorted(results.items()) if what not in (RIGHT, DECIDED, REFUSED_BOTH)}
        known = self.known.get(name, {})
        for program, (what, why) in results.items():
            for problem in worse(name, {program: what}, {} if self.args.record else known, self.strict):
                if self.args.record and what not in NEVER_KNOWN:
                    continue
                self.problems.append(problem)
                print(f"  FAIL {problem.removeprefix(name + ': ')}\n       {why}")
        if better := [p for p in known if p in results and p not in self.now[name]]:
            print(f"  right now, so run --record: {', '.join(better)}")
        if gone := [p for p in known if p not in results]:
            self.problems += [f"{name}: {p} is known and did not run" for p in gone]
        if self.args.output:
            (self.args.output / f"{name.replace(' ', '_')}.txt").write_text(
                "".join(f"{kinds.get(p, "unknown")}\t{what}\t{p}\t{why}\n" for p, (what, why) in sorted(results.items())), encoding="utf-8")

    @staticmethod
    def count(found: dict[str, Found]) -> None:
        print(f"  every body counted in the MIR too: {sum(one.counted for one in found.values())} of {len(found)} programs; "
              "the others have none, because the compiler refuses them or a line above says what is missing")

    @staticmethod
    def split(found: dict[str, Found]) -> None:
        """The valid programs that are not accepted, by cause. One program can have several."""
        causes: dict[tuple[str, str], list[str]] = {}
        for program, one in found.items():
            if one.kind != "accept":
                for cause in one.causes or (one.why[:120],):
                    causes.setdefault((one.kind, cause), []).append(program)
        for (kind, cause), programs in sorted(causes.items(), key=lambda entry: (entry[0][0], -len(entry[1]))):
            names = ", ".join(programs[:4]) + (", ..." if len(programs) > 4 else "")
            print(f"    {kind}: {cause}: {len(programs)}: {names}")

    def library(self) -> None:
        """A build judges only what a program reaches, so each function of the library is looked for here."""
        if not self.wanted("library"):
            return
        listed = json.loads(borrow_library_bodies.LISTED.read_text(encoding="utf-8"))
        found = borrow_library_bodies.check(Path(self.compiler), self.args.library, self.args.jobs, listed["tests"], tuple(self.enforcing))
        if self.args.record:
            listed = borrow_library_bodies.record(found, listed)
            borrow_library_bodies.LISTED.write_text(json.dumps(listed, indent=1) + "\n", encoding="utf-8")
        self.problems += [f"library: {problem}" for problem in borrow_library_bodies.compare(found, listed)]
        if self.strict:
            self.problems += [f"library: {name}: {why}" for name, why in sorted(found.open.items())]
            self.evidence["library coverage"] = {"uninstantiated": dict(found.unused), "unborrowed": dict(found.unborrowed), "runs": found.evidence}
            if not found.evidence:
                self.problems.append("library: no body inventory was measured")
            for run in found.evidence:
                if not run["bodies"] or run["bodies"].keys() != run["proofs"].keys() or set(run["proofs"].values()) != {run["compilation"]} or run["instances"].keys() != run["bodies"].keys():
                    self.problems.append(f"library: {run['name']}: incomplete source-qualified body evidence")
            for kind in ("unjudged", "unborrowed"):
                self.problems += [f"library: {name}: {count} {kind} bodies" for name, count in sorted(getattr(found, kind).items()) if count]
        print("library:", "\n  ".join(found.lines))

    def rules_that_stay(self) -> None:
        """Today's errors that the new checker relies on: is each still reported, and by a compiler without the check?"""
        if not self.wanted("rules that stay"):
            return
        listed = json.loads((DATA / "rules_that_stay.json").read_text(encoding="utf-8"))
        folder, right = DATA / "rules_that_stay", 0
        replaced = replaced_errors(self.args.source / "src/compiler/regions/check.cpp")
        rules = [*listed["stay"], *listed["split"], *listed["until"], *listed["lost"]]
        problems = [f"{file.name} is not listed" for file in sorted(folder.glob("*.gti"))
                    if file.stem.removesuffix("_bad").removesuffix("_ok") not in {one["program"] for one in rules}]
        for one in rules:
            said, message = [], ""
            for side in ("bad", "ok"):
                file = folder / f"{one['program']}_{side}.gti"
                status, output = self.compile(file, profile(file.read_text(encoding="utf-8")), self.args.default_setting or "")
                said.append((status, set(re.findall(r"error\[(GTI-\w+)\]", output))))
                message = message or output
            wrong = rule_fails(one["code"], *said, one.get("valid_twin") == "refused", one.get("beside", ""))
            if not wrong and one.get("message", "") not in message:
                wrong.append(f"{one['code']} doesn't say {one['message']!r}")
            if one in listed["stay"] and one["code"] in replaced:
                wrong.append(f"the checker takes {one['code']} for an error that it replaces")
            if "valid_twin" in one and self.accepted_without_errors(folder / f"{one['program']}_bad.gti"):
                wrong.append("the new checker accepts the wrong program")
            problems += [f"{one['program']}: {what}" for what in wrong]
            right += not wrong
        self.problems += [f"rules that stay: {problem}" for problem in problems]
        print(f"rules that stay: {right} of {len(rules)} stop a program that nothing else stops, and let its valid twin compile "
              f"({sum('valid_twin' in one for one in rules)} refuse the twin too)")
        messages = json.loads((DATA / "old_errors.json").read_text(encoding="utf-8"))["messages"]
        changed = borrow_old_errors.differences(
            borrow_old_errors.reported(self.args.source / "src/compiler", borrow_old_errors.catalogue(self.args.source / "diagnostics")), messages)
        self.problems += [f"old errors: {one}" for one in changed]
        every = [{**site, **one} for site in messages for one in site.get("messages") or [site]]
        self.problems += self.programs_of_old_errors(every)
        kinds = Counter(one["class"] for one in every)
        shared = Counter((one["code"], one["text"]) for one in every)
        print(f"  old_errors.json has {len(every)} messages of today's compiler: {kinds['stays']} stay, {kinds['goes']} go, {kinds['unclear']} are unclear "
              f"(about borrows, no verdict yet), {kinds['unreachable']} are unreachable; {sum(n > 1 for n in shared.values())} are reported by two functions; "
              f"{len(changed)} changed")
        if self.strict:
            self.problems += [f"old errors: unresolved {one['code']}: {one['text']}" for one in every if one["class"] == "unclear"]
        nothing = [one for one in every if one["class"] == "unclear" and not one.get("verdicts")]
        print(f"  {len(nothing)} of those have no verdict because no program reaches them, or only one that today's compiler has to stop"
              + "".join(f"\n    {one['code']}: {one['text'][:100]}" for one in nothing))
        print(f"  {len(listed['split'])} pairs need a code of their own before the checker replaces the rest of theirs")
        for one in listed["until"]:
            print(f"  {one['code']} ({one['program']}) stays until there is {one['needs']}")
        for one in listed["lost"]:
            print(f"  {one['code']} ({one['program']}) is lost at the switch without {one['needs']}")

    def second_lock(self) -> None:
        """A second `lock()` by the thread that holds the mutex must never return: each guard hands out a `mut` reference."""
        if not self.wanted("second lock"):
            return
        found = Counter()
        for file in sorted((DATA / "second_lock").glob("*.gti")):
            text = file.read_text(encoding="utf-8")
            with tempfile.TemporaryDirectory() as folder:
                program = Path(folder) / "program"
                status, output = invoke(["/usr/bin/env", "-u", "GTI_REGION_CHECK", *(self.args.default_setting or "").split(), self.compiler, file.name, *profile(text), "-o", program], file.parent)
                if status or not program.exists():
                    codes = set(re.findall(r"error\[(GTI-\w+)\]", output))
                    kind = "refused" if codes == {"GTI-S2017"} else f"didn't compile: {', '.join(sorted(codes)) or output[-200:]}"
                else:
                    kind = second_lock_outcome(program)
            found[kind] += 1
            returns = file.stem.endswith(("_control", "_read"))
            # Today's compiler refuses the forms that name one mutex twice in one function.
            if kind != ("returned" if returns else "waits") and (self.strict or kind != "refused" or returns and file.stem.endswith("_control")):
                self.problems.append(f"second lock: {file.name}: {kind}")
        print("second lock: " + ", ".join(f"{n} {kind}" for kind, n in sorted(found.items())))

    def accepted_without_errors(self, program: Path) -> bool:
        """Does the new checker accept a program once today's errors about borrows are overlooked?"""
        words = f"{region_check.ENVIRONMENT},past-refusals"
        return accepts_past_refusals(invoke(["/usr/bin/env", words, self.compiler, program.name, *profile(program.read_text(encoding="utf-8")),
                         "--emit-mir", "-o", os.devnull], program.parent)[1])

    def programs_of_old_errors(self, messages: list[dict]) -> list[str]:
        """Is each message reported for its program, and the wrong twin rejected by the new checker?"""
        folder, problems = DATA / "old_errors", []
        named = {one[key] for one in messages for key in ("program", "wrong") if key in one}
        problems += [f"old_errors/{file.name} is not listed" for file in sorted(folder.glob("*.gti")) if file.stem not in named]
        for one in messages:
            if "program" in one:
                status, output = self.compile(folder / f"{one['program']}.gti", [], "")
                if status not in (1, 65):
                    problems.append(f"old_errors/{one['program']}: no normal compiler rejection")
                if self.strict:
                    sites = diagnostic_blocks(output)
                    expected = set(one.get("lines", []))
                    source = (folder / f"{one['program']}.gti").resolve()
                    actual = {line for file, line, _, code, _ in sites
                              if code == one["code"] and (folder / file).resolve() == source}
                    if not expected or actual != expected or any(code != one["code"] for _, _, _, code, _ in sites):
                        problems.append(f"old_errors/{one['program']}: exact diagnostic code/source/sites differ")
                parts = [part for part in one["text"].split("|") if len(part) > 3]
                headers = [block.splitlines()[0] for *_, block in diagnostic_blocks(output)]
                if not any(part in header for part in parts for header in headers):
                    problems.append(f"old_errors/{one['program']}: today's compiler doesn't say {one['text']!r}")
            if "wrong" in one:
                status, output = invoke(["/usr/bin/env", region_check.ENVIRONMENT + ("" if self.strict else ",past-refusals,beside-errors"), self.compiler, f"{one['wrong']}.gti",
                                 "--emit-mir", "-o", os.devnull], folder)
                if status not in (0, 1, 65) or (self.strict and judge(status, output, strict=True).kind != "reject"):
                    problems.append(f"old_errors/{one['wrong']}: no complete ordinary rejection evidence")
                if not re.search(r"^(region-check|past-refusal|beside-error) reject: ", output, re.M):
                    problems.append(f"old_errors/{one['wrong']}: the new checker doesn't reject it")
        read = json.loads((DATA / "old_errors_read.json").read_text(encoding="utf-8"))
        problems += [f"old_errors_read.json: there is no {one['test']}" for kind in ("by_reading", "type_rule") for one in read[kind]
                     if not (ROOT / one["test"]).exists()]
        return problems

    def programs(self) -> None:
        sets = json.loads((DATA / "sets.json").read_text(encoding="utf-8"))
        for one in sets:
            name, listed = one["set"], one["programs"]
            if not self.wanted(name):
                continue
            files = {p: ROOT / e["file"] if "file" in e else next(
                (f for f in (DATA / name / f"{p}.gti", DATA / name / p / "main.gti") if f.exists()), DATA / name / f"{p}.gti")
                for p, e in listed.items()}
            found_here = {f.parent.name if f.name == "main.gti" else f.stem for f in (DATA / name).glob("*.gti")} \
                | {f.parent.name for f in (DATA / name).glob("*/main.gti")}
            self.problems += [f"{name}: {p} is listed and there is no such file" for p, f in files.items() if not f.exists()]
            self.problems += [f"{name}: {p} is not listed" for p in sorted(found_here - listed.keys())]
            there = [p for p, f in files.items() if f.exists()]
            with ThreadPoolExecutor(self.args.jobs) as pool:
                found = dict(zip(there, pool.map(lambda p: self.check(files[p], one["mode"]), there)))
            for p, f in found.items():
                # A rule about types stops it with either checker, so it says nothing about borrows.
                if f.kind == INVALID and "stopped_by" in listed[p] and f" {listed[p]['stopped_by']} at " in f.why:
                    f.kind = NOT_JUDGED
            self.report(name, {p: listed[p]["expect"] for p in there}, {
                p: (outcome(listed[p], one.get("shared", []), f),
                    " ".join(f"{function}:{line}" for function, line in f.places) or f.why) for p, f in found.items()})
            second = [p for p, f in found.items() if f.second]
            print(f"  judged in the build's own analysis: {len(found) - len(second)}"
                  + (f"; in one of its own, since today's checker stops them: {len(second)}" if second else ""))
            self.count(found)
            self.split({p: f for p, f in found.items() if listed[p]["expect"] == "accept"})
            if unplaced := [p for p, e in listed.items() if e["expect"] == "reject" and not e.get("in") and not e.get("lines")]:
                print(f"  no place to compare for {len(unplaced)} wrong programs, so any rejection "
                      f"{'outside the shared functions ' if one.get('shared') else ''}counts: {', '.join(unplaced[:3])}, ...")
            if different := {p: e["differs"] for p, e in listed.items() if "differs" in e}:
                print("".join(f"  rustc refuses {p}: {why}\n" for p, why in different.items()), end="")

    def examples(self) -> None:
        if not self.wanted("examples"):
            return
        root = ROOT / "examples"
        projects = {f.parent for f in root.rglob("gti.toml")}
        alone = [f for f in sorted(root.rglob("*.gti")) if not projects & set(f.parents)]
        files = {str(f.relative_to(root).with_suffix("")): f for f in alone
                 if re.search(r"^(async )?int main\(", f.read_text(encoding="utf-8"), re.M)}
        if left := [str(f.relative_to(root)) for f in alone if f not in files.values()]:
            print(f"examples: {len(left)} files without `main` are judged only where another program imports them: {', '.join(left)}")
            if self.strict:
                self.problems += [f"examples: {file}: no independent source coverage evidence" for file in left]
        with ThreadPoolExecutor(self.args.jobs) as pool:
            found = dict(zip(files, pool.map(lambda f: self.check(f, "all"), files.values())))
        self.report("examples", dict.fromkeys(files, "accept"), {
            p: (outcome({"expect": "accept"}, [], f), " ".join(f"{a}:{b}" for a, b in f.places) or f.why)
            for p, f in found.items()})
        self.count(found)
        self.split(found)

    def projects(self) -> None:
        if not self.wanted("projects"):
            return
        listed = json.loads((DATA / "projects.json").read_text(encoding="utf-8"))
        named = {part for one in listed for part in (one["project"], *one.get("after", []), *one.get("contains", []))}
        there = {str(f.parent.relative_to(ROOT / "examples")) for f in (ROOT / "examples").rglob("gti.toml")
                 if "build" not in f.parts}
        self.problems += [f"projects: {p} is not listed" for p in sorted(there - named)]
        self.problems += [f"projects: {p} is listed and does not exist" for p in sorted(named - there)]
        results = {}
        for package in sorted({package for one in listed for package in one.get("needs", [])} if self.args.prepare else ()):
            run = subprocess.run([sys.executable, ROOT / "packages/prepare.py", "--gti", self.compiler, package],
                                 capture_output=True, text=True)
            if run.returncode:
                output = run.stdout + run.stderr
                fault = re.search(r".*\berror: .*", output)  # the last lines only repeat the command
                self.unbuilt.append(f"projects: packages/prepare.py {package} failed: {fault[0] if fault else output[-300:]}"
                                    + {"assimp": " (#1529, not about borrows)"}.get(package, ""))
        with tempfile.TemporaryDirectory(prefix="gti-gate-") as folder:
            for part in ("examples", "packages"):
                shutil.copytree(ROOT / part, Path(folder) / part, ignore=shutil.ignore_patterns("build"))
            for one in listed:
                if one.get("only", sys.platform) != sys.platform:
                    print(f"  not on this system: {one['project']}")
                    if self.strict:
                        self.problems.append(f"projects: {one['project']}: skipped on this system")
                    continue
                if missing := [f"packages/{package}/vendor" for package in one.get("needs", [])
                               if not (ROOT / "packages" / package / "vendor").exists()]:
                    # Not a verdict, and not silent either.
                    self.unbuilt.append(f"projects: {one['project']} was not built: {', '.join(missing)} is missing")
                    continue
                results[one["project"]] = self.project(Path(folder) / "examples", one)
        self.report("projects", dict.fromkeys(results, "accept"), results)

    def project(self, base: Path, one: dict) -> tuple[str, str]:
        steps = [(base / before, ["build"], True) for before in one.get("after", [])]
        steps += [(base / one["project"], arguments, False) for arguments in one["run"]]
        counts: Counter[str] = Counter()
        names: set[str] = set()
        for directory, arguments, library in steps:
            status, output = invoke(["/usr/bin/env", *self.enforcing, region_check.ENVIRONMENT, self.compiler, *arguments], directory, 300)
            if self.enforcing and (crash := crashed_by_default(output)):
                return crash.kind, f"{directory.name} {' '.join(arguments)}: {crash.why}"
            totals = [line for line in output.splitlines() if line.startswith(region_check.TOTAL)]
            if status or not totals or region_check.refusal(output) or re.search(r"\bunaccounted=[1-9]", output):
                said = region_check.refusal(output) or next(iter(re.findall(r"error\[.*|^gti: .*", output, re.M)), "no report")
                return NOT_JUDGED, f"{directory.name} {' '.join(arguments)}: {said[:200]}"
            for part in region_check.split(output):
                try:
                    report = region_check.read(part)
                    if self.strict:
                        region_check.audit_instances(report)
                except region_check.NotJudged as reason:
                    return NOT_JUDGED, f"{directory.name} {' '.join(arguments)}: {reason}"
                if self.strict and (not report.reached or not report.bodies or region_check.left_out(report) or report.proofs.keys() != report.bodies.keys() or "-" in report.proofs.values()):
                    return NOT_JUDGED, f"{directory.name}: incomplete source-qualified body evidence"
                self.evidence.setdefault("project bodies " + one["project"], {"reports": []})["reports"].append(
                    {"bodies": report.bodies, "proofs": report.proofs, "instances": report.instances, "other_instances": report.other_instances})
                self.note(report)
                counts.update(report.counts)
                names |= {name for name, _ in report.bodies.values()}
                if left := region_check.left_out(report):
                    return NOT_JUDGED, f"{directory.name} {' '.join(arguments)}: {left}"
            if library:
                target = base / one["project"] / "dependencies"
                target.mkdir(exist_ok=True)
                for built in (directory / "build").rglob("*.gtilib"):
                    shutil.copy(built, target)
        for file in (base / one["project"]).rglob("*.gti"):
            if not {"build", "dependencies"} & set(file.parts) and (
                    missing := region_check.functions(file.read_text(encoding="utf-8")) - names):
                return NOT_JUDGED, f"{file.name}: no verdict and no message for {', '.join(sorted(missing))}"
        what = FALSE if counts["rejected"] else UNSUPPORTED if counts["unsupported"] else RIGHT
        why = ", ".join(f"{number} {name}" for name, number in counts.items())
        if self.args.default_setting is not None:
            shutil.rmtree(base / one["project"] / "build", ignore_errors=True)
            # One of the commands has to fail if a body has no proof, and none if all have one.
            runs = [invoke(["/usr/bin/env", "-u", "GTI_REGION_CHECK", *self.args.default_setting.split(), self.compiler, *arguments],
                           base / one["project"], 300) for arguments in one["run"]]
            status, output = next((run for run in runs if run[0]), runs[-1])
            if wrong := self.default_proof(Found("accept" if what == RIGHT else what, why=why), status, output):
                self.problems.append(f"as the default: projects/{one['project']}: {wrong}")
        return what, why

    def pairs(self) -> None:
        groups = json.loads((DATA / "pairs.json").read_text(encoding="utf-8"))
        all_cases = {case.key: case for case in cases()}
        inventory = set(all_cases)
        self.problems += [f"reviews: no generated inventory member {key}" for key in sorted(self.reviews.keys() - inventory)]
        self.problems += [f"decisions: no generated inventory member {key}" for key in sorted(self.decisions.keys() - inventory)]
        if self.strict:
            groups.append({"name": "all generated", "match": "*", "pairs": len(inventory)})
        for one in groups:
            name = f"pairs {one['name']}"
            if not self.wanted(name):
                continue
            if not self.args.rust_verdicts:
                self.problems.append(f"{name}: needs --rust-verdicts, made by `rust_borrow_comparison.py rustc`")
                continue
            with tempfile.TemporaryDirectory(prefix="gti-gate-") as folder:
                file, failed = Path(folder) / "results.json", Path(folder) / "problems.json"
                run = subprocess.run(
                    [sys.executable, Path(__file__).with_name("rust_borrow_comparison.py"), "run", "--compiler", str(getattr(self.args, "previous_compiler", None) or self.compiler),
                     "--new", self.compiler,
                     *(["--library", str(self.args.previous_library), "--new-library", str(self.args.library), "--execute-accepted"] if self.strict else []), "--rust-verdicts", self.args.rust_verdicts, "--memory", "none",
                     "--jobs", str(self.args.jobs), "--json", file, "--problems", failed, *(["--enforce"] if self.enforcing else []),
                     *(["--replay-reviews", self.args.replay_reviews] if self.reviews else []),
                     *(["--decisions", self.args.decisions] if getattr(self.args, "decisions", None) else []),
                     *(["--keys", DATA / one["keys"]] if "keys" in one else ["--only", one["match"]])], capture_output=True, text=True)
                results = json.loads(file.read_text(encoding="utf-8")) if file.exists() else []
                if run.returncode:
                    self.problems.append(f"{name}: comparison process exited {run.returncode}: {(run.stdout + run.stderr)[-300:]}")
                # What the comparison itself finds wrong with these pairs.
                self.problems += [f"{name}: {found}" for found in (json.loads(failed.read_text(encoding="utf-8")) if failed.exists()
                                                                   else ["the comparison did not end"])]
            expected = ({line.strip() for line in (DATA / one["keys"]).read_text(encoding="utf-8").splitlines() if line.strip() and not line.lstrip().startswith("#")} if "keys" in one
                        else {key for key in inventory if fnmatchcase(key, one["match"])})
            self.problems += inventory_problems(name, expected, [r["key"] for r in results])
            if self.strict:
                routes: dict[str, Counter] = {}
                for r in results:
                    routes.setdefault(r["key"].split("/")[2], Counter())[r["new"]["kind"]] += 1
                self.evidence[f"{name} route coverage"] = dict(sorted(routes.items()))
                context = borrow_replay.inputs(self.args.previous_compiler, self.compiler, self.args.previous_library,
                                               self.args.library, self.args.rust_verdicts)
                self.evidence["replay inputs"] = context
                for r in results:
                    key = r["key"]
                    program = render(all_cases[key])
                    linked = find_route(all_cases[key].route).linked
                    executed = render(all_cases[key], route=linked).gti if linked else program.gti
                    if r.get("gti_sha256") != hashlib.sha256(program.gti.encode()).hexdigest():
                        self.problems.append(f"{name}: {key}: checked source identity changed")
                    if r.get("executed_sha256") != hashlib.sha256(executed.encode()).hexdigest():
                        self.problems.append(f"{name}: {key}: executed source identity changed")
                    decision = self.decisions.get(key)
                    approved = bool(decision and decision_matches(r, decision, program.gti, program.rust))
                    tags = audit_classes(r, approved)
                    audit = borrow_replay.assess(r, context, tags, self.reviews.get(key))
                    if r.get("replay") != audit or r.get("audit_classes") != tags or audit["unresolved"]:
                        self.problems.append(f"{name}: {key}: incomplete or inconsistent replay evidence")
                    if r.get("rust_sha256") != hashlib.sha256(program.rust.encode()).hexdigest():
                        self.problems.append(f"{name}: {key}: Rust source identity changed")
                    if r["new"]["kind"] not in ("accept", "reject") or r["rust"]["kind"] not in ("accept", "reject"):
                        self.problems.append(f"{name}: {r['key']}: no exact verdict from both checkers")
            if self.args.default_setting is not None:
                self.pairs_as_default(name, results)
            if len(results) != one["pairs"]:
                self.problems.append(f"{name}: {len(results)} pairs, not {one['pairs']}: {(run.stdout + run.stderr)[-300:]}")
            stays = one.get("stays_valid", False)
            found = {r["key"]: (still_valid(r) if stays else pair_outcome(r, one.get("caller_blamed", False)),
                                next(iter(crashed_forms(r)), r["new"]["message"])[:200] or " ".join(r["new"]["codes"])) for r in results}
            for result in results:
                if self.strict and (audit := result.get("replay")) and audit.get("review") and not audit["unresolved"]:
                    review = audit["review"]
                    placement = review["reasons"].get("rejection_placement_requires_exact_review")
                    if (placement and found[result["key"]][0] == ELSEWHERE
                            and result["rust"]["kind"] == result["new"]["kind"] == "reject"):
                        found[result["key"]] = (DECIDED, placement + " (" + review["review"] + ")")
                if decision := self.decisions.get(result["key"]):
                    rendered = render(all_cases[result["key"]])
                    if decision_matches(result, decision, rendered.gti, rendered.rust) and (not stays or result["new"]["kind"] == "accept" or decision.get("compatibility_review", "").strip()):
                        found[result["key"]] = (DECIDED, decision["rationale"] + " (" + decision["review"] + ")")
                        self.decided.add(result["key"])
                    else:
                        self.problems.append(f"{name}: {result['key']}: reviewed decision does not match the complete comparison")
            if not stays and not self.strict:
                alike = refused_like_the_twin(results, found, lambda key: render(all_cases[key]).gti,
                                              lambda name: find_route(name).twin)
                found.update({key: (NOT_JUDGED, "its valid twin gets the same error: " + why) for key, why in alike.items()})
                for why, number in Counter(alike.values()).most_common():
                    print(f"  not judged, because the valid twin gets the same error at the same place: {number}: {why}")
            if stays and not self.strict:
                self.problems += [f"{name}: {found_out}" for found_out in refused_before_and_after(
                    results, found, json.loads(REFUSED_BOTH_FILE.read_text(encoding="utf-8")))]
            self.evidence[name + " completed comparisons"] = results
            self.report(name, {r["key"]: r["rust"]["kind"] for r in results}, found)
            self.problems += without_judged(name, {r["key"]: r["rust"]["kind"] for r in results}, {key: what for key, (what, _) in found.items()})
            if stays:
                # Users compile these programs today. A record must not make it right that they no longer can.
                self.problems += [f"{name}: {key}: {what}, and it compiles before the switch"
                                  for key, (what, _) in found.items() if what not in (RIGHT, UNSUPPORTED, DECIDED, REFUSED_BOTH)]
                behind = sum(r["new"]["kind"] in ("not reached", "ice") for r in results)
                print(f"  judged behind an error of today's compiler: {behind}")

    def pairs_as_default(self, name: str, results: list[dict]) -> None:
        known = {case.key: case for case in cases()}

        def one(result: dict) -> str:
            with tempfile.TemporaryDirectory(prefix="gti-gate-") as folder:
                case = known[result["key"]]
                file = Path(folder) / (borrow_replay.program_name(case.key) + ".gti")
                file.write_text(render(case).gti, encoding="utf-8")
                if self.strict:
                    found = self.check(file, "all")
                    if found.kind != result["new"]["kind"]:
                        return "fresh replay disagrees with the recorded generated verdict"
                    try:
                        sites = region_check.rejection_evidence(found.report, file, self.args.library) if found.report else None
                    except (ValueError, OSError):
                        return "fresh replay lacks pinned rejection source evidence"
                    if sites is None or sites != result["new"].get("rejection_sites"):
                        return "fresh replay rejection placement/import contents differ"
                    if result.get("gti_sha256") != hashlib.sha256(file.read_bytes()).hexdigest():
                        return "fresh replay source differs from recorded generated source"
                    self.body_refs[name + ":" + result["key"]] = body_evidence_key(file, "all")
                    return found.default
                answer = self.compile(file, profile(file.read_text(encoding="utf-8")), self.args.default_setting)
            return self.default_proof(Found(result["new"]["kind"], why=result["new"]["message"]), *answer)
        with ThreadPoolExecutor(self.args.jobs) as pool:
            self.problems += [f"as the default: {name}: {result['key']}: {wrong}"
                              for result, wrong in zip(results, pool.map(one, results)) if wrong]

    def reports(self) -> None:
        if not self.wanted("past bugs"):
            return
        with tempfile.TemporaryDirectory(prefix="gti-gate-reports-") as folder:
            evidence = Path(folder) / "reports.json"
            command = [sys.executable, Path(__file__).with_name("borrow_reports.py"), "run", "--checker", "new",
                       "--compiler", self.compiler, "--compiler-env", region_check.ENVIRONMENT,
                       *(part for setting in self.enforcing for part in ("--compiler-env", setting)),
                       "--jobs", str(self.args.jobs), "--json", evidence]
            if self.strict:
                command.append("--strict")
            run = subprocess.run(command, capture_output=True, text=True)
            text = run.stdout + run.stderr
            if run.returncode:
                self.problems.append(f"past bugs: process exited {run.returncode}: {text[-300:]}")
            if not evidence.exists():
                self.problems.append("past bugs: no complete structured result")
            else:
                data = json.loads(evidence.read_text(encoding="utf-8"))
                self.evidence["past bugs"] = data
                self.problems += [f"past bugs: {p}" for p in data["problems"]]
                if self.strict:
                    from debug import borrow_reports
                    entries = borrow_reports.load()
                    self.problems += inventory_problems("past bugs", {entry.name for entry in entries}, data["inventory"])
                    for entry in entries:
                        replay = self.check(entry.program, "all")
                        original = data["results"].get(entry.name, {})
                        if replay.kind != original.get("got"):
                            self.problems.append(f"past bugs: {entry.name}: fresh replay differs from original result")
                        sites = (borrow_reports.primary_sites(replay.report, entry.program)
                                 if replay.report else None)
                        if sites is None or original.get("primary_sites") != sites:
                            self.problems.append(f"past bugs: {entry.name}: fresh primary locations differ or are missing")
        if self.args.output:
            (self.args.output / "past_bugs.txt").write_text(text, encoding="utf-8")
        print("past bugs: " + "\n".join(re.findall(r"^\d+ programs\b.*|^  must .*|^  \d+ .*", text, re.M)), flush=True)
        self.problems += [f"past bugs: {line}" for line in re.findall(r"^FAIL (.*)", text, re.M)]

    def print_decisions(self) -> None:
        """At every run, so that nobody reads the number above it as all that GTI accepts and rustc refuses."""
        for side, words in (("accept", "GTI accepts and rustc refuses"), ("reject", "GTI refuses and rustc accepts")):
            if listed := {key: one for key, one in self.decisions.items() if one["outcomes"]["gti"] == side}:
                seen = sum(key in self.decided for key in listed)
                print(f"  besides, {len(listed)} programs that {words}, {seen} of them judged in this run:"
                      + "".join(f"\n    {key} ({one['review']})" for key, one in listed.items()))

    def run(self) -> int:
        if self.strict:
            self.tool_commit = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            self.problems += qualification_identity(self.args, self.tool_commit)
            if self.problems:
                print("\n".join(self.problems))
                return 1
        self.rules_that_stay()
        self.second_lock()
        self.library()
        self.programs()
        self.pairs()
        self.examples()
        self.projects()
        self.reports()
        self.unproven()
        self.library_constants()
        unwritten = json.loads(NOT_GENERATED.read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory(prefix="gti-gate-") as folder:
            self.problems += opened(unwritten, self.compiler, Path(folder))
        wrong = Counter({what: n for (side, what), n in self.totals.items() if side == "reject"})
        right = Counter({what: n for (side, what), n in self.totals.items() if side == "accept"})
        if not self.totals and not any(map(self.wanted, ("past bugs", "unproven", "rules that stay", "second lock", "library"))):
            self.problems.append("nothing matches --only")
        # Never the first number without the others: a checker that judges nothing accepts nothing.
        print(f"\nwithout the past bugs: {wrong[ACCEPTED]} wrong programs accepted, {wrong[RIGHT]} of {wrong.total()} rejected "
              f"at the fault; {right[RIGHT]} of {right.total()} valid ones accepted, {right[FALSE]} rejected")
        self.print_decisions()
        print_not_generated(unwritten)
        if self.strict and (unwritten.get("not_generated") or unwritten.get("refused")):
            self.problems.append("coverage: the language form inventory still contains ungenerated or unproven forms")
        if self.args.record:
            # What is wrong with one set is no reason not to record the others.
            merged = {**self.known, **{name: found for name, found in self.now.items()
                                       if not any(problem.startswith(f"{name}: ") for problem in self.problems)}}
            KNOWN.write_text(json.dumps({k: v for k, v in sorted(merged.items()) if v}, indent=1) + "\n", encoding="utf-8")
            print(f"recorded in {KNOWN.relative_to(ROOT)}, but for sets with a problem below")
        self.problems += self.unbuilt
        if self.strict:
            self.problems += qualification_identity(self.args, self.tool_commit)
        print(f"\n{len(self.problems)} problems" + "".join(f"\n  {problem}" for problem in self.problems))
        if self.args.output:
            (self.args.output / "qualification.json").write_text(json.dumps({
                "schema": 1, "strict": self.strict, "gate_qualified": self.strict and not self.problems,
                "source_commit": getattr(self.args, "source_commit", None), "tool_commit": self.tool_commit,
                "compiler_sha256": hashlib.sha256(Path(self.compiler).read_bytes()).hexdigest(),
                "rust_verdicts_sha256": hashlib.sha256(self.args.rust_verdicts.read_bytes()).hexdigest() if self.args.rust_verdicts else None,
                "rust_version": load_rust(self.args.rust_verdicts)[0] if self.args.rust_verdicts else None,
                "build_records": {label: json.loads(path.read_text()) for label, path in (("candidate", self.args.build_record), ("previous", self.args.previous_build_record))} if self.strict else {},
                "replay_reviews_sha256": hashlib.sha256(self.args.replay_reviews.read_bytes()).hexdigest() if self.reviews else None,
                "decision_sha256": hashlib.sha256(self.args.decisions.read_bytes()).hexdigest() if getattr(self.args, "decisions", None) else None,
                "evidence": self.evidence, "body_evidence": self.body_evidence, "body_refs": self.body_refs, "problems": self.problems}, indent=1) + "\n", encoding="utf-8")
        return 1 if self.problems else 0


def load_decisions(path: Path) -> dict[str, dict]:
    """Reviewed language decisions are exact, separate from progress exemptions."""
    entries = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(entries, list):
        raise ValueError("decisions must be a list of exact reviewed cases")
    found = {}
    fields = {"key", "gti_sha256", "rust_sha256", "outcomes", "rationale", "review"}
    for entry in entries:
        if set(entry) - {"compatibility_review"} != fields or not entry["key"] or entry["key"] in found:
            raise ValueError("malformed or repeated reviewed decision")
        if any(not re.fullmatch(r"[0-9a-f]{64}", entry[field]) for field in ("gti_sha256", "rust_sha256")):
            raise ValueError("reviewed decision requires exact source hashes")
        if entry["outcomes"] not in ({"gti": "accept", "rust": "reject"}, {"gti": "reject", "rust": "accept"}):
            raise ValueError("reviewed decisions cannot excuse unknown or equal outcomes")
        if not entry["rationale"].strip() or not entry["review"].strip():
            raise ValueError("reviewed decision requires a written rationale and review reference")
        found[entry["key"]] = entry
    return found


def decision_matches(result: dict, decision: dict, gti: str, rust: str | None) -> bool:
    if rust is None or result.get("elsewhere") or result.get("accepted_wrong"):
        return False
    actual = {"gti": result["new"]["kind"], "rust": result["rust"]["kind"]}
    return (actual == decision["outcomes"] and result["key"] == decision["key"]
            and hashlib.sha256(gti.encode("utf-8")).hexdigest() == decision["gti_sha256"]
            and hashlib.sha256(rust.encode("utf-8")).hexdigest() == decision["rust_sha256"])


def body_evidence_key(source: Path, mode: str) -> str:
    return hashlib.sha256(str(source.resolve()).encode("utf-8") + b"\0" + mode.encode("utf-8") + b"\0" + source.read_bytes()).hexdigest()


def inventory_problems(name: str, expected: set[str], observed: list[str]) -> list[str]:
    counts = Counter(observed)
    return ([f"{name}: missing inventory member {key}" for key in sorted(expected - counts.keys())]
            + [f"{name}: unexpected inventory member {key}" for key in sorted(counts.keys() - expected)]
            + [f"{name}: repeated inventory member {key}" for key, count in sorted(counts.items()) if count != 1])


def source_inventory(root: Path, directories: tuple[str, ...]) -> dict[str, str]:
    """Hash tracked inputs, reject extra source inputs even when gitignored."""
    run = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", *directories], capture_output=True)
    if run.returncode:
        raise ValueError("cannot enumerate source inventory")
    names = {name for name in run.stdout.decode().split("\0") if name and Path(name).suffix in (".gti", ".toml", ".json")}
    actual = {str(file.relative_to(root)) for directory in directories for file in (root / directory).rglob("*")
              if file.is_file() and file.suffix in (".gti", ".toml", ".json")}
    if actual != names:
        raise ValueError("source input inventory differs from tracked files")
    return {name: hashlib.sha256((root / name).read_bytes()).hexdigest() for name in sorted(names)}


def inventory_digest(inventory: dict[str, str]) -> str:
    return hashlib.sha256(json.dumps(inventory, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def qualification_identity(args: argparse.Namespace, tool_commit: str) -> list[str]:
    """Pin the measured binary and its owning clean source; paths alone are not provenance."""
    problems = []
    if not args.previous_compiler.exists() or hashlib.sha256(args.previous_compiler.read_bytes()).hexdigest() != args.previous_sha256:
        problems.append("provenance: previous compiler does not match its pinned hash")
    try:
        corpus = ("examples", "tests", "scripts/debug")
        if source_inventory(ROOT, corpus) != source_inventory(args.source, corpus):
            problems.append("provenance: tool corpus differs from candidate source inputs")
        for label, root, commit, library, binary, record_path in (
                ("candidate", args.source, args.source_commit, args.library, args.compiler, args.build_record),
                ("previous", args.previous_source, args.previous_source_commit, args.previous_library, args.previous_compiler, args.previous_build_record)):
            actual_head = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], capture_output=True, text=True)
            dirty = subprocess.run(["git", "-C", str(root), "status", "--porcelain", "--untracked-files=normal"], capture_output=True, text=True)
            if actual_head.returncode or actual_head.stdout.strip() != commit or dirty.returncode or dirty.stdout.strip():
                problems.append(f"provenance: {label} source is not the pinned clean head")
            if library.resolve() != (root / "stdlib").resolve():
                problems.append(f"provenance: {label} library is not owned by its source")
            record = json.loads(record_path.read_text())
            expected = {"source_commit": commit, "compiler_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
                        "stdlib_sha256": inventory_digest(source_inventory(root, ("stdlib",)))}
            if any(record.get(key) != value for key, value in expected.items()) or record.get("configuration") not in ("Release", "RelWithDebInfo", "MinSizeRel") or not record.get("llvm_version"):
                problems.append(f"provenance: {label} optimized build record does not match")
    except (ValueError, OSError, AttributeError) as error:
        problems.append(f"provenance: incomplete source/build record: {error}")
    inherited = sorted(name for name in os.environ if name.startswith("GTI_REGION_") or name == "GTI_REQUIRE_REGIONS")
    if inherited:
        problems.append("provenance: inherited checker settings: " + ", ".join(inherited))
    head = subprocess.run(["git", "-C", str(args.source), "rev-parse", "HEAD"], capture_output=True, text=True)
    clean = subprocess.run(["git", "-C", str(args.source), "status", "--porcelain", "--untracked-files=normal"], capture_output=True, text=True)
    tool_head = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True)
    tool_clean = subprocess.run(["git", "-C", str(ROOT), "status", "--porcelain", "--untracked-files=normal"], capture_output=True, text=True)
    if tool_head.returncode or not tool_commit or tool_head.stdout.strip() != tool_commit:
        problems.append("provenance: evidence tools changed revision during the run")
    if tool_clean.returncode or tool_clean.stdout.strip():
        problems.append("provenance: evidence tool tree is not clean")
    if head.returncode or head.stdout.strip() != args.source_commit:
        problems.append("provenance: source HEAD does not match --source-commit")
    if clean.returncode or clean.stdout.strip():
        problems.append("provenance: source tree is not clean")
    if args.library.resolve() != (args.source / "stdlib").resolve():
        problems.append("provenance: library is not the pinned source's stdlib")
    if hashlib.sha256(args.compiler.read_bytes()).hexdigest() != args.compiler_sha256:
        problems.append("provenance: compiler does not match --compiler-sha256")
    return problems


# Errors in the body of a function, not at a call of it.
BODY = {"relation-missing", "not-static"}


def crashed_forms(result: dict) -> list[str]:
    """The internal errors with the new checker on, also in the pair's other forms: without inheritance, or beside `unsafe`."""
    forms = (result.get(form) for form in ("new", "new_flat", "new_beside"))
    return [form["message"] for form in forms if form and form["kind"] == "ice" and form.get("enforced")]


def pair_outcome(result: dict, caller_blamed: bool) -> str:
    """The outcome of a generated pair. LC-7 puts some errors at the call, where rustc has them in the body."""
    said, new = result["rust"]["kind"], result["new"]
    # What the checker accepts behind an error of today's compiler is no verdict, but the same mistake as one.
    if result["accepted_wrong"] or said == "reject" and "accept" in (new.get("behind_refusal"), new.get("beside_error")):
        return ACCEPTED
    if crashed_forms(result):
        return CRASH
    if new["kind"] in ("crash", "unsupported"):
        return CRASH if new["kind"] == "crash" else UNSUPPORTED
    if new["kind"].startswith("accept"):
        return (RIGHT if new["kind"] == "accept" else NOT_JUDGED) if said == "accept" else ACCEPTED
    if new["kind"] != "reject":
        return NOT_JUDGED
    if said == "accept":
        return FALSE
    if result["elsewhere"]:
        return ELSEWHERE
    if caller_blamed and "lifetime-too-short" in new["codes"]:
        return RIGHT
    if new.get("enforced"):     # Its codes are the compiler's, and `elsewhere` has compared the functions.
        return RIGHT
    # A false rejection may come beside the right one.
    said_so = set(new["codes"]) & BODY if result["rust"]["relation"] else set(new["codes"]) - BODY
    return RIGHT if said_so else ELSEWHERE


def without_judged(name: str, kinds: dict[str, str], outcomes: dict[str, str]) -> list[str]:
    """A group in which no wrong program has a verdict shows nothing about the checker, whatever is recorded."""
    wrong = [outcomes[key] for key, kind in kinds.items() if kind == "reject"]
    judged = sum(outcome not in (UNSUPPORTED, NOT_JUDGED, CRASH) for outcome in wrong)
    return [f"coverage: {name}: 0 of {len(wrong)} wrong programs are judged"] if wrong and not judged else []


# How the name of a wrong program becomes that of its valid twin.
TWIN_NAMES = ("_wrong", "_right"), ("_wrong", ""), ("_before", "_after")


def valid_twins(key: str, valid: dict[str, list[str]], twin_of) -> list[str]:
    """The valid pairs that belong to the wrong pair `key`. `valid` has the keys for each route name."""
    owner, holder, route = key.split("/")[:3]
    names = [twin_of(route) or route] + [route.replace(*change) for change in TWIN_NAMES if change[0] in route]
    # `NAME_changed_wrong` can stand beside `NAME_changed_early_right`.
    names += [name for name in valid if route.endswith("_wrong") and name.startswith(route.removesuffix("_wrong") + "_")]
    return [twin for name in dict.fromkeys([route, *names]) for twin in valid.get(name, ())
            if twin.split("/")[1] == holder]


def refused_like_the_twin(results: list[dict], found: dict[str, tuple[str, str]], text,
                          twin_of) -> dict[str, str]:
    """Wrong programs that a rule from before the switch refuses together with their valid twins.

    The rule stands before the check. Every error of the wrong program is also in the twin, with
    the same code at the same place, so the rejection says nothing about the fault. `text` gives
    a pair's GTI source, and `twin_of` the route that a route names as its twin.
    """
    def rule(result: dict) -> set[tuple]:
        old, new = result["gti"], result["new"]
        if old["kind"] != "reject" or (old["codes"], old["message"]) != (new["codes"], new["message"]):
            return set()
        lines = text(result["key"]).splitlines()
        return {(site["code"], site["column"], lines[site["line"] - 1]) for site in old.get("rejection_sites") or ()
                if site["file"].get("source") == "entry" and site["line"] <= len(lines)}

    refused: dict[str, dict] = {}
    valid: dict[str, list[str]] = {}
    for result in results:
        if result["rust"]["kind"] == "accept" and result["new"]["kind"] == "reject":
            refused[result["key"]] = result
            valid.setdefault(result["key"].split("/")[2], []).append(result["key"])
    said = {}
    for result in results:
        key = result["key"]
        if result["rust"]["kind"] == "reject" and result["new"]["kind"] == "reject" and found[key][0] in (RIGHT, ELSEWHERE, SHARED):
            if (here := rule(result)) and any(here <= rule(refused[twin]) for twin in valid_twins(key, valid, twin_of)):
                said[key] = result["new"]["message"][:200]
    return said


def refused_before_and_after(results: list[dict], found: dict[str, tuple[str, str]], listed: list[dict]) -> list[str]:
    """Takes the programs of refused_both.json out of `found`, and prints them at every run.

    Users could compile them when the list was made and cannot now, with either checker. So
    the switch takes nothing from them, but they are no passes. An entry covers a program
    only while the checker of before the switch refuses it too.
    """
    problems = []
    for one in listed:
        covered = [r["key"] for r in results if fnmatchcase(r["key"], one["programs"])
                   and found[r["key"]][0] in (FALSE, NOT_JUDGED) and r["gti"]["kind"] != "accept"]
        for key in covered:
            found[key] = (REFUSED_BOTH, one["reason"])
        if len(covered) != one["count"]:
            problems.append(f"refused_both.json: {one['programs']}: {len(covered)} programs, not {one['count']}")
        print(f"  {REFUSED_BOTH}: {len(covered)} programs, {one['programs']} ({one['issue']}): {one['reason']}"
              + "".join(f"\n    {key}" for key in covered))
    return problems


def still_valid(result: dict) -> str:
    """The outcome of a program that compiles today, also when today's compiler no longer builds it."""
    new = result["new"]
    if crashed_forms(result):
        return CRASH
    kind = (new["behind_refusal"] if new["kind"] == "not reached" else new["beside_error"] if new["kind"] == "ice" else new["kind"])
    return {"accept": RIGHT, "reject": FALSE, "unsupported": UNSUPPORTED, "crash": CRASH}.get(kind, NOT_JUDGED)


def main(arguments: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--compiler", type=Path, required=True, help="a gti with the checker of RFC 0021")
    parser.add_argument("--rust-verdicts", type=Path, help="made by `rust_borrow_comparison.py rustc FILE`")
    parser.add_argument("--only", action="append", help="glob over set names, `examples`, `projects`, `pairs *`, `past bugs`, `unproven`, `rules that stay`, `second lock`, `library`")
    parser.add_argument("--library", type=Path, default=ROOT / "stdlib", help="the standard library that the compiler was built with")
    parser.add_argument("--source", type=Path, default=ROOT, help="the source that the compiler was built from, for its reasons and messages")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--output", type=Path, help="write the outcome of every program to this directory")
    parser.add_argument("--prepare", action="store_true", help="download the native sources that a project needs")
    parser.add_argument("--default-setting", metavar="NAME=VALUE", help="the environment that makes the new checker the default")
    parser.add_argument("--record", action="store_true", help="write known.json from this run")
    parser.add_argument("--strict", action="store_true", help="qualification: all inventory, exact proof, no known-gap exemptions")
    parser.add_argument("--default-diagnostic", action="append", default=[], metavar="CODE", help="native checker diagnostic allowed for the matching rejection")
    parser.add_argument("--previous-source", type=Path)
    parser.add_argument("--previous-source-commit")
    parser.add_argument("--build-record", type=Path)
    parser.add_argument("--previous-build-record", type=Path)
    parser.add_argument("--previous-compiler", type=Path)
    parser.add_argument("--previous-library", type=Path)
    parser.add_argument("--previous-sha256")
    parser.add_argument("--replay-reviews", type=Path, help="pinned explanations of complete generated comparisons")
    parser.add_argument("--decisions", type=Path, help="pairs that may differ from rustc, each with a written argument; every run names them")
    parser.add_argument("--source-commit", help="full commit identity of the clean compiler source")
    parser.add_argument("--compiler-sha256", help="sha256 of the compiler built from that source")
    args = parser.parse_args(arguments)
    if args.strict:
        os.environ.pop("GTI_NATIVE_BORROW_CHECK", None)  # The default itself is measured.
        if args.default_setting not in (None, ""):
            parser.error("--strict requires the native default without a checker environment setting")
        if not all((args.previous_source, args.previous_source_commit, args.build_record, args.previous_build_record)):
            parser.error("--strict needs candidate/previous build records and pinned previous source")
        if not args.previous_compiler or not args.previous_library or not args.previous_sha256:
            parser.error("--strict needs a pinned --previous-compiler, --previous-library and --previous-sha256")
        if args.default_setting:
            parser.error("--strict requires the native default: use --default-setting with an empty value")
        if args.record or args.only:
            parser.error("--strict cannot be combined with --record or --only")
        if args.default_setting is None or not args.default_diagnostic or not args.output or not args.rust_verdicts:
            parser.error("--strict needs --default-setting (empty for native default), --default-diagnostic, --output and --rust-verdicts")
        if not re.fullmatch(r"[0-9a-f]{40}", args.source_commit or "") or not re.fullmatch(r"[0-9a-f]{64}", args.compiler_sha256 or ""):
            parser.error("--strict needs a full --source-commit and --compiler-sha256")
    args.only = args.only or ["*"]
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
    if args.rust_verdicts:
        load_rust(args.rust_verdicts)  # fails early if it is not such a file
    previous_library = os.environ.get("GTI_STDLIB_PATH")
    os.environ["GTI_STDLIB_PATH"] = str(args.library.resolve())
    try:
        return Gate(args).run()
    finally:
        if previous_library is None:
            os.environ.pop("GTI_STDLIB_PATH", None)
        else:
            os.environ["GTI_STDLIB_PATH"] = previous_library


if __name__ == "__main__":
    raise SystemExit(main())
