#!/usr/bin/env python3

"""Break the checker of RFC 0021 on purpose. Which pair or past report notices?

    python3 scripts/debug/borrow_breaks.py build --tree ../checker-copy
    python3 scripts/debug/borrow_breaks.py run --tree ../checker-copy [--only N ...] [--json FILE]

`TREE` is a checkout of the checker's branch with a configured `build-release`. Its own
`scripts/region_check_breaks.py` lists the breaks and says which unit case notices each one.
This script asks the other question: would the programs of `rust_borrow_comparison.py` and
`borrow_reports.py` show the fault? It adds the breaks in `OWN`, for mistakes that reviewers
found in earlier versions.

`build` compiles every break into one `gti` and restores the sources. Use a tree that nobody
else builds in: its build directory keeps the broken objects. After the program is lowered,
that `gti` runs the check once in a new process for each break that the program reaches, so
that a break costs little more than the check itself.

A break is caught only by a wrong verdict: a program accepted that must be rejected, or the
reverse, where the whole checker does not make the same mistake. The function that is wrong
counts too: a rule about the callers of a body that is not judged can change only their
verdict, since the program as a whole stays unsupported. A body reported as
unsupported, a refusal of the verifier, a crash or a rejection at another place is no wrong
verdict. Those are listed apart. A break that nothing catches is a shape that is missing, or
a rule that makes no difference.

Some rules guard operations that only the standard library may name. Their programs are the
`library/` ones: each adds a function to a private copy of the library. Today's checker may
refuse that function first, so the new check runs beside its errors there.
"""

from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from fnmatch import fnmatchcase
import importlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import borrow_reports, region_check
from debug import rust_borrow_model as model
from debug.rust_borrow_comparison import (ACCEPT, FUNCTION as RUST_FUNCTION, REJECT, RELATION, STRICT, TAKEN_BACK, UNSOUND, Tools,
                                          Verdict, invoke, judge_new, judge_rust, load_rust, outcome)

# Functions added to a copy of the library: name, verdict, file, the class that gets it, the
# function, and the program that calls it.
UNIQUE = ("std/detail/memory_core.gti", "export class unique_ptr<T> {\n")
CALLS_UNIQUE = """import std.memory;
int main() {
  mut std::unique_ptr<int> owner = std::make_unique<int>(1);
  return owner.peek();
}
"""
POLYMORPHIC = ("std/polymorphic.gti",
               "export class inline_polymorphic<Interface, uint64_t Bytes, uint64_t Align> {\n")
CALLS_POLYMORPHIC = """import std.polymorphic;
interface Shape { int sides(); };
class Square : public Shape { public: Square() {} int sides() override { return 4; } };
int main() {
  mut std::inline_polymorphic<Shape, 32, 8> owner{};
  owner.replace(Square());
  owner.peek();
  return 0;
}
"""
LIBRARY = [
    ("owner_replaced_while_borrowed", REJECT, *UNIQUE, """  T peek() mut requires std::copyable<T> {
    T& kept = gti_internal::unique_owner_borrow(this.owner);
    this.owner = nullptr;
    return kept;
  }
""", CALLS_UNIQUE),
    ("owner_replaced_after_copy", ACCEPT, *UNIQUE, """  T peek() mut requires std::copyable<T> {
    T kept = gti_internal::unique_owner_borrow(this.owner);
    this.owner = nullptr;
    return kept;
  }
""", CALLS_UNIQUE),
    ("owner_borrowed_twice", REJECT, *UNIQUE, """  T peek() mut requires std::copyable<T> {
    mut T& kept = gti_internal::unique_owner_borrow_mut(this.owner);
    mut T& other = gti_internal::unique_owner_borrow_mut(this.owner);
    kept = other;
    return kept;
  }
""", CALLS_UNIQUE),
    ("owner_swapped_while_borrowed", REJECT, *UNIQUE, """  T peek() mut requires std::copyable<T> {
    mut gti_internal::unique_owner<T> empty = nullptr;
    T& kept = gti_internal::unique_owner_borrow(this.owner);
    gti_internal::unique_owner_swap(this.owner, empty);
    empty = nullptr;
    return kept;
  }
""", CALLS_UNIQUE),
    ("inline_object_reset_while_borrowed", REJECT, *POLYMORPHIC, """  void look(Interface& value) {}
  void peek() mut {
    Interface& kept = gti_internal::polymorphic_storage_read(this.slot);
    gti_internal::polymorphic_storage_reset(this.slot);
    this.look(kept);
  }
""", CALLS_POLYMORPHIC),
    ("inline_object_reset_after_use", ACCEPT, *POLYMORPHIC, """  void look(Interface& value) {}
  void peek() mut {
    Interface& kept = gti_internal::polymorphic_storage_read(this.slot);
    this.look(kept);
    gti_internal::polymorphic_storage_reset(this.slot);
  }
""", CALLS_POLYMORPHIC),
]

BODY, CHECK = "src/compiler/regions/body.cpp", "src/compiler/regions/check.cpp"

# Name, and the edits it needs: file, anchor, replacement. Some rules have a second one
# behind them that reports the body as unsupported, and that has to be off as well.
OWN = [
    ("a payload gets a read-only borrow from a `mut` reference", [
        (BODY, "      return slot && slot->kind == Kind::Reference ? slot->referenceAccess",
         "      if (BROKEN) return mode;\n"
         "      return slot && slot->kind == Kind::Reference ? slot->referenceAccess"),
        (BODY, "assign(at, payload, evaluate(instruction.operands[i], at, payload.type),",
         "assign(at, payload, BROKEN ? unstarted(instruction.operands[i], at) : "
         "evaluate(instruction.operands[i], at, payload.type),"),
        (BODY, "  Typed evaluateFor(const MirOperand &operand, Point at,",
         "  Typed unstarted(const MirOperand &operand, Point at) {\n"
         "    if (operand.kind != MirOperandKind::Value) return evaluate(operand, at);\n"
         "    ++evaluated;\n    const std::uint32_t storage = valueStorage(operand.value);\n"
         "    use(storage, at);\n    owe(storages[storage].typed);\n"
         "    return storages[storage].typed;\n  }\n\n"
         "  Typed evaluateFor(const MirOperand &operand, Point at,"),
        (BODY, "    if (strengthens(from.type, to.type))", "    if (BROKEN) {\n    } else\n    if (strengthens(from.type, to.type))"),
        (BODY, "    if (waiting)\n", "    if (BROKEN) {\n    } else\n    if (waiting)\n")]),
    # Two rules see this, and each one hides that the other is missing.
    ("the lifetimes of a class that a static method is called through are lost", [
        ("src/compiler/regions/written.cpp", "        for (std::size_t i = 0; i + 1 < path.size(); ++i)\n",
         "        for (std::size_t i = 0; i + 1 < path.size() && !BROKEN; ++i)\n"),
        ("src/compiler/regions/written.cpp", "        note(this->names.harm(name->name(), scope,\n",
         "        if (!BROKEN) note(this->names.harm(name->name(), scope,\n"),
        (BODY, "      unsupported(\"a static call through a class with lifetimes\");",
         "      if (!BROKEN) unsupported(\"a static call through a class with lifetimes\");")]),
    ("what is destroyed below many levels is taken for nothing", [
        ("src/compiler/regions/types.cpp", "    if (into.tooDeep || into.depth >= depthLimit) {\n",
         "    if (into.tooDeep || into.depth >= depthLimit) {\n      if (BROKEN) return;\n")]),
]

PRELUDE = """#ifndef GTI_REGION_BREAK_SELECTED
#define GTI_REGION_BREAK_SELECTED
inline int regionBreakSelected = 0;
inline unsigned char regionBreakReached[1024] = {};
[[maybe_unused]] static bool regionBroken(int number) {
  regionBreakReached[number] = 1;
  return regionBreakSelected == number;
}
#endif
"""

RUN_ONCE = "    report = checkRegions(hir, mir, schemes);\n"
# Every check runs in a process of its own, before the whole checker's: none can see what
# another one has cached. The first only finds out which breaks this program reaches.
RUN_ALL = """
#include <csignal>
#include <cstring>
#include <sys/wait.h>
#include <unistd.h>
namespace lang {
static void tryRegionBreaks(const HirProgram &hir, const MirProgram &mir,
                            RegionSchemeProvider &schemes) {
  const char *list = std::getenv("GTI_REGION_BREAK");
  if (!list)
    return;
  std::cerr.flush();
  int channel[2];
  if (pipe(channel) != 0)
    std::abort();
  if (const pid_t scout = fork(); scout == 0) {
    alarm(20);
    std::memset(regionBreakReached, 0, sizeof regionBreakReached);
    (void)checkRegions(hir, mir, schemes);
    _exit(write(channel[1], regionBreakReached, sizeof regionBreakReached) < 0);
  } else {
    close(channel[1]);
    unsigned char reached[sizeof regionBreakReached] = {};
    for (std::size_t have = 0; have < sizeof reached;) {
      const ssize_t more = read(channel[0], reached + have, sizeof reached - have);
      if (more <= 0)
        break;
      have += static_cast<std::size_t>(more);
    }
    close(channel[0]);
    waitpid(scout, nullptr, 0);
    std::istringstream numbers(list);
    for (int number = 0; numbers >> number;) {
      if (number != 0 && !reached[number])
        continue;
      const pid_t child = fork();
      if (child == 0) {
        alarm(20);
        regionBreakSelected = number;
        const std::string text =
            "region-break begin " + std::to_string(number) + "\\n" +
            formatRegionReport(checkRegions(hir, mir, schemes), false, nullptr) +
            "region-break end\\n";
        for (std::size_t done = 0; done < text.size();) {
          const ssize_t more = write(2, text.data() + done, text.size() - done);
          if (more <= 0)
            _exit(1);
          done += static_cast<std::size_t>(more);
        }
        _exit(0);
      }
      int status = 0;
      waitpid(child, &status, 0);
      if (status != 0)
        std::cerr << "\\nregion-break died " << number << std::endl;
    }
  }
}
} // namespace lang
"""
SECTION = re.compile(r"^region-break begin (\d+)\n(.*?)^region-break end\n", re.M | re.S)
DIED = re.compile(r"^region-break died (\d+)\n", re.M)

CAUGHT = re.compile(r"^caught: \d+\t[^\t]*\t(\S+) ", re.M)

UNSUPPORTED, VERIFIER = "unsupported", "refused by the verifier"
DEAD, ELSEWHERE = "crash", "rejected at another place"


@dataclass(frozen=True)
class Break:
    name: str
    edits: list[tuple[str, str, str]]


def breaks_of(tree: Path, lists: list[str]) -> list[Break]:
    # Only the lists come from the tree. It may have other shapes, and they load later.
    sys.path.insert(0, str(tree / "scripts"))
    listed = [importlib.import_module(name).breaks for name in lists]
    sys.path.remove(str(tree / "scripts"))
    found = []
    for breaks in listed:
        for title, path, anchor, replacement in breaks:
            # Ask for the break last: then only what it changes counts as reached.
            replacement = re.sub(r'BROKEN && (what == "[^"]*")', r"\1 && BROKEN", replacement)
            found.append(Break(title, [(path.replace(".cpp|h", ".h"), anchor, replacement)]))
    return found + [Break(title, edits) for title, edits in OWN]


def broken(tree: Path, breaks: list[Break]) -> tuple[dict[str, str], set[int]]:
    """The changed sources, and the breaks that do not apply to this version."""
    texts: dict[str, str] = {}
    missing = set()

    def text(path: str) -> str:
        return texts.get(path) or (tree / path).read_text(encoding="utf-8")

    # Those of `OWN` keep their anchors, which the others may need as well.
    for number, item in sorted(enumerate(breaks, 1), key=lambda entry: entry[0] <= len(breaks) - len(OWN)):
        if any(anchor not in text(path) for path, anchor, _ in item.edits):
            missing.add(number)
            continue
        for path, anchor, replacement in item.edits:
            texts[path] = text(path).replace(
                anchor, replacement.replace("BROKEN", f"regionBroken({number})"), 1)
    if RUN_ONCE not in text(CHECK):
        raise SystemExit(f"error: {CHECK} no longer runs the check where this script expects it")
    changed = text(CHECK).replace(
        RUN_ONCE, "    tryRegionBreaks(hir, mir, schemes);\n" + RUN_ONCE, 1)
    # The function that runs the check. What it returns differs between versions.
    start = re.search(r"^(?:static )?[\w:<>, ]+ printRegionCheck\(", changed, re.M).start()
    texts[CHECK] = (changed[:start] + "} // namespace lang\n" + RUN_ALL + "namespace lang {\n"
                    + changed[start:])
    return {path: PRELUDE + changed for path, changed in texts.items()}, missing


def build(args: argparse.Namespace) -> int:
    tree = args.tree.resolve()
    changed, missing = broken(tree, breaks_of(tree, args.lists))
    if args.sources_to:  # a copy that is thrown away and built by other means
        for path, text in changed.items():
            (args.sources_to / path).write_text(text, encoding="utf-8")
        print(f"{len(missing)} breaks do not apply to this version")
        return 0
    kept = {path: (tree / path).read_bytes() for path in changed}
    try:
        for path, text in changed.items():
            (tree / path).write_text(text, encoding="utf-8")
        status = subprocess.run(
            [sys.executable, "scripts/build_window.py", "--kind", "build", "--", "cmake", "--build",
             str(tree / "build-release"), "-j", str(args.jobs), "--target", "gti"],
            cwd=Path(__file__).resolve().parents[2]).returncode
    finally:
        for path, data in kept.items():
            (tree / path).write_bytes(data)
    print(f"{len(missing)} breaks do not apply to this version")
    return status


@dataclass
class Program:
    name: str
    source: str
    # What the program must get, once it is known.
    expect: str = ""
    case: model.Case | None = None
    # The function that breaks the rule, if the program is wrong and that is known.
    function: str = ""
    # The file of the library that is changed, the class in it and the function it gets.
    library: tuple[str, str, str] | None = None


@dataclass
class Outcome:
    reached: int = 0
    caught: str = ""
    order: int = 0
    # The programs whose report changed without a wrong verdict, by what happened.
    noticed: Counter = field(default_factory=Counter)
    first: dict[str, str] = field(default_factory=dict)


def programs(only: list[str] | None, quick: bool) -> list[Program]:
    """Past reports, then for each route a program of each event, then all others."""
    found = [Program(f"report/{entry.name}", entry.program.read_text(encoding="utf-8"), entry.expect,
                     function=(entry.place or {}).get("in", ""))
             for entry in borrow_reports.load()]
    found += [Program(f"library/{name}", source, expect, library=(file, owner, text))
              for name, expect, file, owner, text, source in LIBRARY]
    seen, first, second, rest = Counter(), [], [], []
    for case in model.cases():
        used = seen[case.route]
        event = seen[case.route, case.event]
        seen[case.route] += 1
        seen[case.route, case.event] += 1
        early = not event and case.event in ("none", "write", "ends")
        (first if early else second if not event or used < 12 else rest).append(case)
    chosen = first + second + ([] if quick else rest)
    found += [Program(f"pair/{case.key}", model.render(case).gti, case=case) for case in chosen]
    return [p for p in found if not only or any(
        fnmatchcase(p.name, pattern) for pattern in only)]


def changed_library(root: Path, copy: Path, change: tuple[str, str, str]) -> Path:
    """A copy of the library at `root` in which one class has one more public function."""
    file, owner, text = change
    shutil.copytree(root, copy)
    source = (copy / file).read_text(encoding="utf-8")
    start = source.find(owner)
    public = source.find("public:\n", start)
    if start < 0 or public < 0:
        raise SystemExit(f"error: {file} of the library has no `{owner.strip()}` to change")
    public += len("public:\n")
    (copy / file).write_text(source[:public] + text + source[public:], encoding="utf-8")
    return copy


def places(report: region_check.Report) -> set[tuple]:
    return {(r.kind, r.function, r.line) for r in report.rejections}


def judged(section: str) -> tuple[str, region_check.Report | None]:
    if "region-check internal error" in section:
        return VERIFIER, None
    try:
        report = region_check.read(section)
    except region_check.NotJudged:
        return DEAD, None
    counts = report.counts
    return (REJECT if counts["rejected"] else UNSUPPORTED if counts["unsupported"] else ACCEPT), report


class Harness:
    def __init__(self, compiler: Path, breaks: list[Break], numbers: list[int], rustc: str,
                 work: Path, recorded: dict[str, Verdict] | None = None,
                 library: Path | None = None) -> None:
        self.compiler, self.breaks, self.work, self.library = compiler, breaks, work, library
        self.tools = Tools(str(compiler), rustc, work, recorded=recorded)
        self.results = {number: Outcome() for number in numbers}
        self.lock = threading.Lock()
        self.base = Counter()
        self.misjudged: list[str] = []

    def alive(self) -> list[int]:
        with self.lock:
            return [n for n, result in self.results.items() if not result.caught]

    def wrong(self, program: Program, kind: str) -> bool:
        if program.expect:
            return kind != program.expect
        rust = judge_rust(re.sub(r"\W", "-", program.name), program.case and
                          model.render(program.case).rust, self.tools)
        return outcome(Verdict(kind), rust) in (UNSOUND, STRICT, RELATION)

    def accepts_wrong(self, program: Program, before: region_check.Report, now: region_check.Report) -> str:
        """The wrong function that only the broken checker accepts, or ""."""
        name = program.function or (program.case and "main") or ""
        # These reports list only what is not accepted.
        def left(report: region_check.Report) -> bool:
            return any(body == name and verdict != "accepted" for body, verdict in report.bodies.values())
        if not name or not left(before) or left(now):
            return ""
        if program.function:
            return name
        rust = judge_rust(re.sub(r"\W", "-", program.name), model.render(program.case).rust, self.tools)
        return name if rust.kind == REJECT and rust.blamed and RUST_FUNCTION not in rust.blamed else ""

    def ask(self, order: int, program: Program) -> None:
        name = re.sub(r"\W", "-", program.name)
        file, mir = self.work / f"{name}.gti", self.work / f"{name}.mir"
        file.write_text(program.source, encoding="utf-8")
        alive = self.alive()
        if not alive:
            return
        environment = [region_check.ENVIRONMENT]
        copy = self.work / f"{name}.library"
        if program.library:
            environment = [f"{region_check.ENVIRONMENT},beside-errors",
                           f"GTI_STDLIB_PATH={changed_library(self.library, copy, program.library)}"]
        # Break 0 is none: the whole checker, reported in the same way.
        status, output = invoke(
            ["/usr/bin/env", *environment, "GTI_REGION_BREAK=" + " ".join(map(str, [0, *alive])),
             str(self.compiler), file.name, *borrow_reports.profile(program.source),
             "--emit-mir", "-o", mir.name], self.work, 60)  # one process, a check for each break
        # A program can be lowered more than once; the last time counts.
        sections = {int(number): text for number, text in SECTION.findall(output)}
        dead = {int(number) for number in DIED.findall(output)}
        plain = DIED.sub("", SECTION.sub("", output))
        whole, _ = judge_new(status, plain, program.source,
                             mir.read_text(encoding="utf-8") if mir.exists() else None)
        mir.unlink(missing_ok=True)
        file.unlink()
        shutil.rmtree(copy, ignore_errors=True)
        if program.library:
            if 0 not in sections:
                raise RuntimeError(f"{program.name}: not judged\n{output[-2000:]}")
            whole = Verdict(judged(sections[0])[0])
            if whole.kind != program.expect:
                with self.lock:
                    self.misjudged.append(f"{program.name}: {whole.kind}, and it must {program.expect}")
        with self.lock:
            self.base[whole.kind] += 1
        if 0 not in sections or whole.kind not in (ACCEPT, REJECT, TAKEN_BACK, UNSUPPORTED):
            return
        kind, report = judged(sections[0])
        # What today's checker says is added to the report later, not in the check itself.
        if kind != (ACCEPT if whole.kind == TAKEN_BACK else whole.kind):
            raise RuntimeError(f"{program.name}: {kind} in a process of its own and {whole.kind} otherwise")
        faults: dict[str, bool] = {}
        for number in alive:
            if number not in sections and number not in dead:
                continue
            now, broken_report = (DEAD, None) if number in dead else judged(sections[number])
            if now in (ACCEPT, REJECT) and now != kind and now not in faults:
                faults[now] = self.wrong(program, now)
            function = "" if now == ACCEPT or not (report and broken_report) else \
                self.accepts_wrong(program, report, broken_report)
            with self.lock:
                result = self.results[number]
                result.reached += 1
                if faults.get(now) and now != kind or function:
                    said = f"{program.name} " + (f"accepted in {function}" if function else f"{now}ed")
                    if not result.caught:  # it must not wait for the end of a long run
                        print(f"caught: {number}\t{self.breaks[number - 1].name}\t{said}",
                              file=sys.stderr, flush=True)
                    if not result.caught or order < result.order:
                        result.caught, result.order = said, order
                    continue
                changed = f"{now} after {kind}" if now != kind and kind == UNSUPPORTED else \
                    now if now != kind else ELSEWHERE if (
                    broken_report and report and places(report) != places(broken_report)) else ""
                if changed:
                    result.noticed[changed] += 1
                    result.first.setdefault(changed, program.name)


def unit_cases(file: Path | None) -> dict[str, str]:
    """What `region_check_breaks.py` printed: a number, the name and the unit case."""
    if not file:
        return {}
    rows = [line.split("\t") for line in file.read_text(encoding="utf-8").splitlines()]
    return {row[1]: row[2] for row in rows if len(row) == 3 and row[2] != "NOT CAUGHT"}


# How the unit script marks a break that no test can tell from the whole checker today.
NOT_YET = "nothing yet"
# Breaks that can only leave a right program unjudged. No program can get a wrong verdict.
COVERAGE_ONLY = {
    "an alias in an `#if` is overlooked": "it is still known by itself, and then counts as harmful",
}
# Breaks that no program can turn into a wrong verdict, and why. Each reason comes from reading
# the code and is no proof. A program that catches such a break still counts, and it shows that
# the reason is wrong: then take the break out of this list.
#
# A defence against MIR that the compiler builds wrongly has no program, since each program would
# need a fault of the compiler as well. Its unit case changes the MIR, and is the right proof.
FORGED = "a defence against wrong lowering; its unit case changes the MIR"
NO_PAIR = {
    "a callee without a body hides every error": "it only turns a rejection into `unsupported`",
    "an unjudged callee hides every error": "it only turns a rejection into `unsupported`",
    "a callee without a body can undo no error": "a second rule stops it: `mostProvable` adds what such a callee could need itself",
    "no flow: a join": "only the optimizer gives a block parameters, after the check and for scalars",
    "replacing destroys nothing": "lowering destroys the old value with an instruction of its own, which the check reads as well",
    "a value nothing makes is not noticed": "it is a value from a call of a closure, and that call is unsupported itself, or "
                                           "a wrong lowering",
    "a read-only reference becomes a `mut` one": FORGED,
    "a slot without a relation is not noticed": FORGED,
    "an operand that is not followed is not noticed": FORGED,
    "a place is used after its end": FORGED,
    "a constructor without instructions is empty": "a base or a field that a borrow enters leaves at least the instructions that read it",
    # `report/rule_unjudged_override_keeps_argument` is that program: its caller becomes accepted, and rustc accepts it too.
    "callers through a base are not in doubt": "an override that needs more than its base says is wrong itself (LC-9). If it is not "
                                               "judged, the program stays unsupported there, and the caller is right by the base",
    "override: what it takes for granted is not asked": "a polymorphic method cannot have a `requires` clause (GTI-S2049)",
    "the class behind an owner is known when it writes": "`->` borrows the owner as a whole, so whatever comes from the object already "
                                                         "conflicts with the end of the owner",
    "a type that nests too deeply observes nothing":
        "a second rule stops it: `a type whose parts nest too deeply` makes the body unsupported. The break of both, `what is "
        "destroyed below many levels is taken for nothing`, is caught",
    "lifetimes written before a `::` are not missed":
        "a second rule stops it: `a static call through a class with lifetimes`. The break of both, `the lifetimes of a class "
        "that a static method is called through are lost`, is caught",
    "a temporary ends nowhere": "it moves an error to another line of the same statement",
    "verifier: what is needed": "it repeats the solver, so a wrong verdict needs a fault in both",
    "verifier: a caller's lifetime is always needed": "it can only refuse a right solution",
    "verifier: a value is lost by a move only": "it repeats the solver, so a wrong verdict needs a fault in both",
}
# Breaks that need a call through a callable, which is unsupported. The pairs are there.
LATER = {
    "signature: a parameter binds nothing": "calls through a callable are not judged yet; pairs: callable_variance",
    "variance: the outer type does not count": "a callable's signature that names an outer lifetime is not judged yet; pairs: "
                                               "callable_variance",
}


def verdict_of(result: Outcome, unit: str) -> str:
    if result.caught:
        return result.caught
    apart = ", ".join(f"{kind} in {count}" for kind, count in result.noticed.most_common())
    return (unit if unit.startswith(NOT_YET) else "only a unit test" if unit else "nothing") + (
        f" ({apart})" if apart else "" if result.reached else " (no program reaches it)")


def run(args: argparse.Namespace) -> int:
    tree = args.tree.resolve()
    breaks = breaks_of(tree, args.lists)
    _, missing = broken(tree, breaks)
    numbers = [n for n in (args.only or range(1, len(breaks) + 1)) if n not in missing]
    _, recorded = load_rust(args.rust_verdicts) if args.rust_verdicts else ("", None)
    rustc = "recorded" if recorded is not None else args.rustc or shutil.which("rustc")
    if not rustc:
        raise SystemExit("error: rustc is not on PATH")
    chosen, units = programs(args.programs, args.quick), unit_cases(args.unit)
    if args.first:
        early = set(CAUGHT.findall(args.first.read_text(encoding="utf-8")))
        chosen.sort(key=lambda program: program.name not in early)
    with tempfile.TemporaryDirectory(prefix="gti-borrow-breaks-") as scratch:
        harness = Harness((args.compiler or tree / "build-release/gti").resolve(), breaks, numbers,
                          rustc, Path(scratch), recorded, tree / "stdlib")
        with ThreadPoolExecutor(args.jobs) as pool:
            for done, _ in enumerate(pool.map(harness.ask, range(len(chosen)), chosen), 1):
                if done % 200 == 0:
                    print(f"{done} of {len(chosen)} programs, {len(harness.alive())} breaks left",
                          file=sys.stderr, flush=True)
    print(f"{len(chosen)} programs; the whole checker: "
          + ", ".join(f"{kind} {count}" for kind, count in harness.base.most_common()))
    uncaught = waiting = coverage = impossible = 0
    for number in numbers:
        result = harness.results[number]
        unit = units.get(breaks[number - 1].name, "")
        harmless = COVERAGE_ONLY.get(breaks[number - 1].name, "") if not result.caught else ""
        name = breaks[number - 1].name
        never = "" if result.caught or harmless else NO_PAIR.get(name, "")
        soon = "" if result.caught or harmless else LATER.get(name, "")
        later = not result.caught and not harmless and (unit.startswith(NOT_YET) or bool(soon))
        impossible += bool(never)
        coverage += bool(harmless)
        waiting += later
        uncaught += not (result.caught or harmless or later or never)
        print(f"{number}\t{breaks[number - 1].name}\t"
              + (f"coverage only: {harmless}" if harmless else verdict_of(result, unit)
                 + (f"; no program can: {never}" if never else f"; later: {soon}" if soon else "")))
    for number in sorted(missing):
        print(f"{number}\t{breaks[number - 1].name}\tdoes not apply to this version")
    print(f"{len(numbers)} breaks: {len(numbers) - uncaught - waiting - coverage - impossible} caught by a program, {waiting} cannot be "
          f"caught yet, {impossible} that no program can catch, {coverage} coverage only, {uncaught} not caught; {len(missing)} more do not apply")
    if args.json:
        args.json.write_text(json.dumps(
            {number: {"name": breaks[number - 1].name, **vars(result)}
             for number, result in harness.results.items()}, indent=1) + "\n", encoding="utf-8")
    for line in sorted(harness.misjudged):
        print(f"the whole checker is wrong on {line}")
    return 1 if uncaught or harness.misjudged else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, action in (("build", build), ("run", run)):
        command = commands.add_parser(name)
        command.set_defaults(action=action)
        command.add_argument("--tree", type=Path, required=True, help="a checkout with the checker")
        command.add_argument("--lists", nargs="*", default=["region_check_breaks"],
                             help="scripts of the tree that list breaks; the same for build and run")
        command.add_argument("--jobs", type=int, default=6 if name == "build" else 4)
    commands.choices["build"].add_argument(
        "--sources-to", type=Path, metavar="COPY",
        help="only write the broken sources, to a copy of the tree that is built by other means")
    command.add_argument("--compiler", type=Path, help="the broken gti, if it is not in the tree")
    command.add_argument("--rust-verdicts", type=Path, metavar="FILE",
                         help="what `rust_borrow_comparison.py rustc FILE` recorded")
    command.add_argument("--only", type=int, nargs="+", metavar="N", help="these breaks")
    command.add_argument("--programs", action="append", metavar="GLOB",
                         help="over report/NAME and pair/KEY; repeatable")
    command.add_argument("--first", type=Path, metavar="FILE",
                         help="what an earlier run printed: the programs that caught something run first")
    command.add_argument("--quick", action="store_true", help="a few programs of each route")
    command.add_argument("--unit", type=Path, help="the output of region_check_breaks.py")
    command.add_argument("--rustc")
    command.add_argument("--json", type=Path)
    args = parser.parse_args()
    return args.action(args)


if __name__ == "__main__":
    os.environ.pop("GTI_REGION_BREAK", None)
    sys.exit(main())
