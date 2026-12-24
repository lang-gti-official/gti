#!/usr/bin/env python3

"""Compare GTI's borrow verdicts with rustc on generated pairs of programs.

`rust_borrow_model.py` builds each case as one GTI and one Rust program that say
the same thing. Both are compiled, and only whether borrowing is the reason for a
rejection is compared:

    agree        both accept, or both reject for borrowing
    UNSOUND?     GTI accepts, Rust rejects
    too strict   GTI rejects, Rust accepts
    ICE          GTI stops with GTI-B0001
    invalid      either compiler rejects for another reason; not compared

A program GTI accepts and Rust rejects is also run at -O0 and -O3. A result other
than 0 proves the problem; 0 proves nothing.

    python3 scripts/debug/rust_borrow_comparison.py run --compiler build/gti
    python3 scripts/debug/rust_borrow_comparison.py run --only '*/enum/kept*'
    python3 scripts/debug/rust_borrow_comparison.py show int/enum/kept_local/once/none/value

`run --check unsound` fails when GTI accepts a program Rust rejects and
`rust_borrow_reviewed.json` does not explain it. `--check all` covers false
rejections and internal errors too; most of those are not reviewed yet. Both fail on
an entry that no longer matches anything. An entry gives a reason: an open issue, or
why GTI is right to differ. rustc is evidence and not a definition of GTI's rules;
where the two languages differ on purpose, the entry says so.

rustc must be on PATH. The tool is run by hand; nothing in CTest or CI needs Rust.
"""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
from fnmatch import fnmatchcase
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug.borrow_checker_budget import own_usage
from debug.rust_borrow_model import Case, cases, parse_key, render

ROOT = Path(__file__).resolve().parents[2]
REVIEWED = Path(__file__).resolve().parent / "rust_borrow_reviewed.json"

# Codes GTI uses for a borrow that is unsound or that it cannot prove.
GTI_BORROW = frozenset({"GTI-S2017", "GTI-S2045", "GTI-S2081", "GTI-S2085", "GTI-S2127"})
GTI_ICE = "GTI-B0001"
RUST_BORROW = frozenset({
    "E0106", "E0373", "E0499", "E0502", "E0503", "E0505", "E0506", "E0515", "E0521",
    "E0597", "E0621", "E0700", "E0712", "E0713", "E0716"})
RUST_LIFETIME = "lifetime may not live long enough"

ACCEPT, REJECT, ICE, OTHER = "accept", "reject", "ice", "other"
AGREE, UNSOUND, STRICT, CRASH, INVALID = "agree", "UNSOUND?", "too strict", "ICE", "invalid"
TIMEOUT_SECONDS = 60
# A process that passes either limit has crashed; it has given no verdict.
MEMORY_BYTES = 4 << 30


@dataclass
class Verdict:
    kind: str
    codes: list[str] = field(default_factory=list)
    message: str = ""


@dataclass
class Result:
    key: str
    outcome: str
    gti: Verdict
    rust: Verdict
    # Exit status by optimization level, for accepted programs that were run.
    runs: dict[str, int] = field(default_factory=dict)

    @property
    def misbehaves(self) -> bool:
        return any(status != 0 for status in self.runs.values())


def classify_gti(status: int, output: str) -> Verdict:
    errors = re.findall(r"error\[(GTI-[A-Z]\d+)\]: (.*)", output)
    codes = sorted({code for code, _ in errors})
    message = errors[0][1] if errors else ""
    if status < 0:  # killed: whatever it printed before is not a verdict
        return Verdict(ICE, codes, output if status == -1 else f"signal {-status}")
    if status == 0 and not errors:
        return Verdict(ACCEPT)
    if GTI_ICE in codes or not errors:
        crash = next((text for code, text in errors if code == GTI_ICE), "no diagnostic")
        return Verdict(ICE, codes, crash)
    if set(codes) <= GTI_BORROW:
        return Verdict(REJECT, codes, message)
    return Verdict(OTHER, codes, next(t for c, t in errors if c not in GTI_BORROW))


def classify_rust(status: int, output: str) -> Verdict:
    if status == 0:
        return Verdict(ACCEPT)
    if status < 0:
        return Verdict(OTHER, [], output if status == -1 else f"signal {-status}")
    errors = [(code, text) for code, text in
              re.findall(r"^error(?:\[(E\d+)\])?: (.*)$", output, re.M)
              if not text.startswith(("aborting due to", "could not compile"))]
    codes = sorted({code or "lifetime" for code, _ in errors})
    foreign = [text for code, text in errors
               if code not in RUST_BORROW and not (not code and RUST_LIFETIME in text)]
    if foreign or not errors:
        return Verdict(OTHER, codes, foreign[0] if foreign else "no diagnostic")
    return Verdict(REJECT, codes, errors[0][1])


def outcome(gti: Verdict, rust: Verdict) -> str:
    if rust.kind == OTHER:
        return INVALID
    if gti.kind == ICE:
        return CRASH
    if gti.kind == OTHER:
        return INVALID
    if gti.kind == rust.kind:
        return AGREE
    return UNSOUND if gti.kind == ACCEPT else STRICT


def memory(pid: int) -> int:
    """The most memory a process has used so far, in bytes, or 0 if it is gone."""
    if usage := own_usage(pid):
        return int(usage[1] * 1e6)
    try:
        used = re.search(r"^VmHWM:\s*(\d+) kB", Path(f"/proc/{pid}/status").read_text(), re.M)
    except OSError:
        return 0
    return int(used[1]) * 1024 if used else 0


def invoke(command: list[str], cwd: Path) -> tuple[int, str]:
    """The exit status and the output, or -1 and which limit the process passed."""
    with tempfile.TemporaryFile() as output:
        process = subprocess.Popen(command, cwd=cwd, stdin=subprocess.DEVNULL, stdout=output,
                                   stderr=output, start_new_session=True)
        deadline, passed, delay = time.monotonic() + TIMEOUT_SECONDS, "", 0.001
        try:
            while process.poll() is None and not passed:
                if time.monotonic() > deadline:
                    passed = f"stopped after {TIMEOUT_SECONDS} s"
                elif memory(process.pid) > MEMORY_BYTES:
                    passed = f"stopped above {MEMORY_BYTES >> 20} MB"
                else:
                    time.sleep(delay)
                    delay = min(delay * 1.5, 0.05)
        finally:
            if process.returncode is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
        if passed:
            return -1, passed
        output.seek(0)
        return process.returncode, output.read().decode("utf-8", "replace")


def compare(case: Case, compiler: str, rustc: str, work: Path) -> Result:
    program, name = render(case), case.key.replace("/", "-")
    gti_file, rust_file = work / f"{name}.gti", work / f"{name}.rs"
    gti_file.write_text(program.gti, encoding="utf-8")
    rust_file.write_text(program.rust, encoding="utf-8")
    gti = classify_gti(*invoke([compiler, gti_file.name, "--emit-mir", "-o", os.devnull], work))
    metadata = work / f"{name}.rmeta"
    rust = classify_rust(*invoke(
        [rustc, "--edition", "2021", "--crate-name", "pair", "--emit", f"metadata={metadata}",
         rust_file.name], work))
    result = Result(case.key, outcome(gti, rust), gti, rust)
    if result.outcome == UNSOUND:
        for level in ("-O0", "-O3"):
            binary = work / f"{name}{level}"
            status, output = invoke([compiler, gti_file.name, level, "-o", str(binary)], work)
            if status != 0:
                # Borrow checking passed and a later stage did not.
                result.gti = classify_gti(status, output)
                result.outcome = outcome(result.gti, rust)
                result.runs.clear()
                break
            result.runs[level] = invoke([str(binary)], work)[0]
            binary.unlink(missing_ok=True)
    metadata.unlink(missing_ok=True)
    return result


@dataclass
class Entry:
    match: str
    outcome: str
    reason: str
    issue: int | None = None
    used: int = 0


def load_reviewed(path: Path) -> list[Entry]:
    entries = [Entry(**item) for item in json.loads(path.read_text(encoding="utf-8"))]
    for entry in entries:
        if entry.outcome not in (UNSOUND, STRICT, CRASH):
            raise ValueError(f"{entry.match}: unknown outcome {entry.outcome!r}")
        if not entry.reason.strip():
            raise ValueError(f"{entry.match}: a reviewed difference needs a reason")
    return entries


def explain(result: Result, entries: list[Entry]) -> Entry | None:
    for entry in entries:
        if entry.outcome == result.outcome and fnmatchcase(result.key, entry.match):
            entry.used += 1
            return entry
    return None


def run(args: argparse.Namespace) -> int:
    rustc = shutil.which(args.rustc)
    if rustc is None:
        print(f"{args.rustc} not found; this comparison needs rustc", file=sys.stderr)
        return 2
    compiler = str(Path(args.compiler).resolve())
    selected = [case for case in cases()
                if any(fnmatchcase(case.key, pattern) for pattern in args.only)]
    if not selected:
        print("no case matches", file=sys.stderr)
        return 2
    keep = Path(args.keep).resolve() if args.keep else None
    if keep:
        keep.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="gti-rust-") as temporary:
        work = keep or Path(temporary)
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda c: compare(c, compiler, rustc, work), selected))

    entries = load_reviewed(REVIEWED) if REVIEWED.exists() else []
    differences = [r for r in results if r.outcome in (UNSOUND, STRICT, CRASH)]
    explained = {id(r): explain(r, entries) for r in differences}
    unexplained = [r for r in differences if explained[id(r)] is None]
    counts = Counter(r.outcome for r in results)
    print(f"{len(results)} pairs; {invoke([rustc, '--version'], ROOT)[1].strip()}")
    for name in (AGREE, UNSOUND, STRICT, CRASH, INVALID):
        print(f"  {name:<11}{counts[name]:>6}")
    proven = sum(r.misbehaves for r in results)
    print(f"  {proven} accepted programs returned a wrong value")
    known = Counter((r.outcome, e.issue, e.reason) for r in differences
                    if (e := explained[id(r)]) is not None)
    if known:
        print("\nexplained:")
    for (kind, issue, reason), count in known.most_common():
        print(f"  {count:>5}  {kind}  {f'#{issue}: ' if issue else ''}{reason}")

    groups: dict[tuple[str, ...], list[Result]] = defaultdict(list)
    for result in unexplained if not args.all else differences:
        owner, holder, route, control, event, use = result.key.split("/")
        groups[(result.outcome, route, event)].append(result)
    for (kind, route, event), members in sorted(
            groups.items(), key=lambda item: (item[0][0] != UNSOUND, item[0])):
        holders = Counter(m.key.split("/")[1] for m in members)
        wrong = sum(m.misbehaves for m in members)
        print(f"\n{kind}: {route} / {event}: {len(members)} pairs"
              + (f", {wrong} returned a wrong value" if wrong else ""))
        print("   holders: " + ", ".join(f"{k} {v}" for k, v in sorted(holders.items())))
        first = members[0]
        print(f"   {first.key}\n   GTI  {' '.join(first.gti.codes) or 'accepts'} "
              f"{first.gti.message[:110]}\n   Rust {' '.join(first.rust.codes) or 'accepts'} "
              f"{first.rust.message[:110]}")
    if counts[INVALID]:
        reasons = Counter((r.gti.message if r.gti.kind == OTHER else "rust: " + r.rust.message)[:100]
                          for r in results if r.outcome == INVALID)
        print("\nnot compared:")
        for reason, count in reasons.most_common(12):
            sample = next(r.key for r in results if r.outcome == INVALID and reason in
                          (r.gti.message[:100], ("rust: " + r.rust.message)[:100]))
            print(f"  {count:>5}  {reason}\n         {sample}")
    if args.json:
        Path(args.json).write_text(
            json.dumps([asdict(r) for r in results], indent=1) + "\n", encoding="utf-8")
    print(f"\n{len(differences)} differences, {len(unexplained)} unexplained")
    if args.check is None:
        return 0
    failing = [r for r in unexplained if args.check == "all" or r.outcome == UNSOUND]
    print(f"{len(failing)} of them fail --check {args.check}")
    # Only a full run can tell that an entry has become unnecessary.
    stale = [e for e in entries if not e.used and (args.check == "all" or e.outcome == UNSOUND)
             ] if args.only == ["*"] else []
    for entry in stale:
        print(f"stale reviewed entry: {entry.match} ({entry.outcome})")
    return 1 if failing or stale else 0


def show(args: argparse.Namespace) -> int:
    program = render(parse_key(args.key))
    print(f"// GTI\n{program.gti}\n// Rust\n{program.rust}", end="")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    runner = commands.add_parser("run", help="compile the pairs and report differences")
    runner.add_argument("--compiler", default=str(ROOT / "build-release" / "gti"))
    runner.add_argument("--rustc", default="rustc")
    runner.add_argument("--only", action="append", help="glob over case keys; repeatable")
    runner.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 2))
    runner.add_argument("--keep", help="write the programs to this directory")
    runner.add_argument("--json", help="write every result to this file")
    runner.add_argument("--all", action="store_true", help="also list explained differences")
    runner.add_argument("--check", choices=("unsound", "all"),
                        help="fail on an unexplained difference of this kind, or a stale entry")
    runner.set_defaults(handler=run)
    viewer = commands.add_parser("show", help="print one pair")
    viewer.add_argument("key")
    viewer.set_defaults(handler=show)
    args = parser.parse_args()
    if args.command == "run" and not args.only:
        args.only = ["*"]
    return args.handler(args)


if __name__ == "__main__":
    raise SystemExit(main())
