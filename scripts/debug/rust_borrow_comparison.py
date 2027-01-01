#!/usr/bin/env python3

"""Compare GTI's borrow verdicts with rustc on generated pairs of programs.

`rust_borrow_model.py` builds each case as one GTI and one Rust program that say
the same thing. Both are compiled, and only whether borrowing is the reason for a
rejection is compared:

    agree        both accept, or both reject for borrowing
    UNSOUND?     GTI accepts, Rust rejects
    no relation  both reject; Rust only because a signature lacks a relation
    relation?    GTI accepts, and Rust rejects only for that reason
    too strict   GTI rejects, Rust accepts
    ICE          GTI stops with GTI-B0001
    crash        a signal killed GTI; no list can excuse it
    over limit   GTI passed the limit of time or memory
    restricted   GTI does not let the type hold a borrow at all (RFC 0021, LC-9)
    no verdict   the new checker did not judge the program
    invalid      either compiler rejects for another reason; not compared

A function whose signature lacks a relation is wrong for some caller, not for the caller
in the program, so such a rejection is never counted as unsafe. The Rust programs write
every relation that a store needs. Only routes marked `unrelated` leave one out, and a run
fails if another does. Every function that stores is called, and every route needs a
caller that rustc accepts and one that it rejects. A rejected program has one fault: its
event ends or changes one owner, and a store with two owners has such a program for each.

The new checker has to judge a route marked `required` exactly as rustc does; not judging
one of its programs fails the run too.

`--new gti` names a build with RFC 0021's checker. Its verdicts come from its own report
and stand beside today's; neither replaces the other. A run fails if the new checker
accepts a program that Rust rejects or that misbehaves, if either compiler crashes, or if a
function with rustc's error is accepted in a program that cannot be judged as a whole.
The report runs beside today's checker, so an error of that one can stop a body before the new
one sees all of it. `--enforce` takes the verdict from a compilation in which the new checker
decides alone (`GTI_NATIVE_BORROW_CHECK=1`): from its exit status and its error codes, which is
what users get. `GTI-S2145` means that a lifetime could not be proved. It counts as no verdict,
never as agreement, unless the program has a borrow error as well. The report of a second
compilation in the same mode names the functions. A run fails if the two contradict each other,
and on every internal error. Accepted programs are built and run in the same mode.

`rust_borrow_judged.json` says how many pairs of each shape it judged as rustc does on a
named commit, and which right pairs it rejects; a full run fails if the first number falls
or the second list is not exact. `rust_borrow_without_proof.json` lists the shapes of which
the new checker judges no wrong or no right program yet, and a full run compares it. Only
programs that today's checker accepts can be built, so only those are run.

`rust_borrow_not_generated.json` lists what no pair contains. A full run prints it below the
numbers, and fails once GTI takes a form that it refused.

A program GTI accepts and Rust rejects is also run at -O0 and -O3. A result other
than 0 proves the problem; 0 proves nothing. A sample of the accepted programs, which
includes every shape, also runs under `memory_check.py`; whatever that finds is an
unsound program, even when rustc accepts its twin. A program ends with the status of its
Rust program, or with the one that `rust_borrow_exits.json` gives with a reason, where the
two do not compute the same. Any other status is a wrong value. To know what the check can see at all,
each rejected program of a shape is built again with raw pointers, which no checker
judges. The table says for every shape how many of those it caught.

Every shape, and every choice on an axis within a shape, needs a program rustc accepts and
one it rejects. Every shape and every choice within a group needs one that both compilers
accept and one that both reject. `rust_borrow_one_sided.json` explains the exceptions, and
`rust_borrow_undetected.json` the raw programs that the memory check does not catch.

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
from dataclasses import asdict, dataclass, field, replace
from fnmatch import fnmatchcase
import hashlib
import functools
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Callable

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug.borrow_checker_budget import own_usage
from debug import borrow_replay, region_check
from debug.rust_borrow_model import shapes
from debug.memory_check import BAD_ACCESS, CLEAN, NOT_RUN, WRONG_VALUE, Finding, MemoryCheck
from debug.rust_borrow_model import (BESIDE_UNSAFE, CALLED, FIRST_SET, ROUTES, Case,
                                     beside_unsafe, cases, find_route, group_of, parse_key,
                                     profile, render, render_raw, sample, shape_of, shapes)
from debug.rust_borrow_shapes import partner

ROOT = Path(__file__).resolve().parents[2]
# Where GTI's rule has the error in another function than rustc, with the reason. `rust` and `gti` are
# those functions. A rejection there is the right one.
PLACES = Path(__file__).resolve().parent / "rust_borrow_places.json"
JUDGED = Path(__file__).resolve().parent / "rust_borrow_judged.json"
NOT_GENERATED = Path(__file__).resolve().parent / "rust_borrow_not_generated.json"
REVIEWED = Path(__file__).resolve().parent / "rust_borrow_reviewed.json"
ONE_SIDED = Path(__file__).resolve().parent / "rust_borrow_one_sided.json"
UNDETECTED = Path(__file__).resolve().parent / "rust_borrow_undetected.json"
EXITS = Path(__file__).resolve().parent / "rust_borrow_exits.json"
WITHOUT_PROOF = Path(__file__).resolve().parent / "rust_borrow_without_proof.json"

# Codes GTI uses for a borrow that is unsound or that it cannot prove.
GTI_BORROW = frozenset({"GTI-S2017", "GTI-S2045", "GTI-S2081", "GTI-S2085", "GTI-S2127"})
GTI_ICE = "GTI-B0001"
# With `--enforce`: the new checker decides, and these are its and the frontend's borrow errors.
ENFORCING = "GTI_NATIVE_BORROW_CHECK=1"
ENFORCED_BORROW = frozenset({"GTI-S2017", "GTI-S2045", "GTI-S2085", "GTI-S2127", "GTI-S2141"})
GTI_NO_PROOF = "GTI-S2145"
# Borrow codes for a type that GTI lets hold no borrow, whatever its lifetime is. Such an error does
# not show that the checker sees the fault of a program.
RESTRICTED_STORAGE = re.compile(
    r"Values carrying stored references cannot have global or static storage duration"
    r"|Thread-local storage cannot retain a checked reference")
RUST_BORROW = frozenset({
    "E0106", "E0309", "E0310", "E0373", "E0499", "E0502", "E0503", "E0505", "E0506", "E0515", "E0521",
    "E0597", "E0621", "E0700", "E0712", "E0713", "E0716"})
RUST_LIFETIME = "lifetime may not live long enough"
# A closure or function that needs one lifetime where a trait promises every one.
RUST_NOT_GENERAL = re.compile(r"implementation of `Fn(Mut|Once)?` is not general enough")
# A function pointer for one lifetime where one for every lifetime is needed. A wrong type has
# the same code and first line, but not this note.
RUST_GENERAL = "one type is more general than the other"
# An override that asks more of its caller than the trait. Any other mismatch of a method
# and its trait has the same code and first line, so the note has to name lifetimes.
RUST_OVERRIDE = "method not compatible with trait"
# rustc's other text for it, which speaks of nothing but lifetimes.
RUST_SIGNATURE = "`impl` item signature doesn't match `trait` item signature"
# What rustc says when a signature does not promise what the body needs.
FUNCTION = "a function"
# The task of a program with an async `main`, which rustc's `main` cannot be.
MAIN = {"main_task": "main"}
RUST_RELATION = frozenset({"lifetime", "E0308", "E0106", "E0309", "E0310", "E0521", "E0621", "E0700"})

# Types that may not hold a borrow: a unique allocation, `std::function` over one, and
# library owners whose constraints an object with a reference does not meet.
RESTRICTIONS = re.compile(
    r"Unique allocation cannot retain checked borrowed state"
    r"|Inline polymorphic storage requires one completed payload"
    r"|Move assignment is unavailable for type "
    r"|Raw construction cannot store checked borrowed state"
    r"|std::move requires a movable value, but type 'unknown'"
    r"|Type '.*' does not satisfy concept 'std::(relocatable|storage_element|movable)<")

# Refusals with other codes that are about borrows as well, or about the backend. Any other
# refusal means that the program is not valid GTI, so it compares nothing.
NOT_OURS = re.compile(
    r"Override reference lifetime must use the same borrow origin"
    r"|A consuming method of a class whose cleanup uses its stored references cannot return a borrow"
    r"|This task may still be owned where its owner is destroyed"
    r"|Lambda return types cannot carry borrowed state"
    r"|This argument may carry a borrow, but '[\w:]+' keeps it beyond the call"
    r"|The selected backend does not yet support this valid GTI program")

ACCEPT, REJECT, ICE, OTHER = "accept", "reject", "ice", "other"
CRASHED, OVER_LIMIT = "crash", "over limit"
# The compiler gave no verdict because it did not work.
BROKEN = (ICE, CRASHED, OVER_LIMIT)
# Shapes whose wrong pairs are about a relation that a signature leaves out. They have right
# pairs with the same words, so `unrelated`, which takes a route out of the count, is not for them.
LACKS_RELATION = ("own_storage_given", "callable_owns_list", "lost_need", "constructor_lifetime")
# The decided differences in which GTI refuses what rustc accepts in the same words.
STRICTER_THAN_RUST = ("a task borrows its closure, also when the closure only holds references",)
RESTRICTED, UNSUPPORTED = "restricted", "unsupported"
NOT_REACHED, NOT_JUDGED = "not reached", "not judged"
# The new checker's reason for a body that lowering did not finish.
INCOMPLETE = "a body that was not lowered completely"
# Accepted, but for an error of today's checker in one of the bodies. It is neither: most of
# these programs are right, and one that rustc rejects would be a wrong acceptance.
TAKEN_BACK = "taken back"
# The program compiled and the new checker never saw it. That is no verdict that is missing
# but a hole: after the switch nothing would judge the program. It always fails.
UNCHECKED = "built without a check"
UNCONFIRMED = "bodies not confirmed"
UNCONFIRMED_ACCEPT = f"accepted, {UNCONFIRMED}"
AGREE, UNSOUND, STRICT, CRASH, INVALID = "agree", "UNSOUND?", "too strict", "ICE", "invalid"
NO_VERDICT = "no verdict"
NO_RELATION, RELATION = "no relation", "relation?"
OUTCOMES = (AGREE, NO_RELATION, UNSOUND, RELATION, STRICT, CRASH, CRASHED, OVER_LIMIT,
            RESTRICTED, TAKEN_BACK,
            NO_VERDICT, UNCHECKED, INVALID)
CURRENT, NEW = "today's checker", "the new checker"
TIMEOUT_SECONDS = 20
PAUSE_SECONDS = 5
# A process that passes either limit has crashed; it has given no verdict.
MEMORY_BYTES = 3 << 30


@dataclass
class Verdict:
    kind: str
    codes: list[str] = field(default_factory=list)
    message: str = ""
    # rustc only misses a relation in the signature of a function.
    relation: bool = False
    # What rustc blames: variables of `main`, and "a function" for any other function.
    blamed: list[str] = field(default_factory=list)
    # What the new checker says of the MIR that an internal error of today's compiler left
    # behind. It is no verdict on the program, so nothing here counts it as one.
    beside_error: str = ""
    # The same for a program that today's checker refuses before the new one runs.
    behind_refusal: str = ""
    # The functions with an error in that MIR, if one of the two is a rejection.
    behind_functions: list[str] = field(default_factory=list)
    # The functions with the errors of rustc or the new checker, as `Class::name` or `name`.
    # Older records do not have them, or without the class.
    functions: list[str] = field(default_factory=list)
    # In a program that the new checker cannot judge as a whole, or whose MIR an internal error
    # left behind: the functions with an accepted body, and those with another verdict.
    accepted: list[str] = field(default_factory=list)
    unjudged: list[str] = field(default_factory=list)

    # The verdict of the mode in which the new checker decides alone, and what is wrong if the
    # report of the same mode contradicts it.
    enforced: bool = False
    contradiction: str = ""

    primary_codes: list[str] | None = None
    rejection_sites: list[dict] | None = None
    # How a program that rustc accepts exits, if it was run.
    status: int | None = None


@dataclass
class Result:
    key: str
    outcome: str
    gti: Verdict
    rust: Verdict
    # Exit status by optimization level, for accepted programs that were run.
    runs: dict[str, int] = field(default_factory=dict)
    # The new checker's verdict and how it compares.
    new: Verdict | None = None
    new_outcome: str = ""
    # What the memory check found in the program, and in its twin with raw pointers.
    memory: Finding | None = None
    twin: Finding | None = None
    # The verdicts on the program without inheritance or a virtual call, if the route has one.
    flat: Verdict | None = None
    new_flat: Verdict | None = None
    # rustc's verdict on the same words, for a route with a named difference.
    direct: Verdict | None = None
    # The verdicts on the program with an unrelated `unsafe` block in every body.
    beside: Verdict | None = None
    new_beside: Verdict | None = None
    # Why the Rust program seems to have more than one fault.
    second_fault: str = ""
    approximate: str = ""
    gti_sha256: str = ""
    rust_sha256: str = ""
    executed_sha256: str = ""
    execution: dict[str, dict] = field(default_factory=dict)

    def blamed_as(self, how: str) -> list[str]:
        """The functions with rustc's errors that `blame` finds to be `how` in a program that is not judged.

        A caller can be to blame in GTI where rustc blames the callee, so each needs a look.
        """
        if not self.new or self.rust.kind != REJECT or not (self.new.accepted or self.new.unjudged):
            return []
        blamed = self.rust.functions or (["main"] if self.rust.blamed and FUNCTION not in self.rust.blamed else [])
        return sorted({name for name in blamed if blame(name, self.new) == how})

    @property
    def accepted_wrong(self) -> list[str]:
        return self.blamed_as(ACCEPTED)

    @property
    def rejected_elsewhere(self) -> bool:
        """Both reject it, in different functions, so the new checker may have found something else."""
        return self.other_place and self.agreed_place is None

    @property
    def agreed_place(self) -> dict | None:
        return self.agreed(self.new.functions) if self.other_place else None

    def agreed(self, ours: list[str]) -> dict | None:
        return next((one for one in agreed_places() if fnmatchcase(self.key, one["match"])
                     and ours == ([one["gti"]] if isinstance(one["gti"], str) else one["gti"]) and self.rust.functions == [one["rust"]]), None)

    @property
    def other_place(self) -> bool:
        return bool(self.new and self.new.kind == self.rust.kind == REJECT and self.new.functions
                    and self.rust.functions and not self.meets(self.new.functions))

    def meets(self, ours: list[str]) -> bool:
        return any(same_function(one, theirs) for one in ours for theirs in self.rust.functions)

    @property
    def behind_place(self) -> str:
        """Where a wrong program is rejected behind what stops it, or "" if it is not rejected there."""
        if not self.new or self.rust.kind != REJECT or REJECT not in (self.new.beside_error, self.new.behind_refusal):
            return ""
        ours = self.new.behind_functions
        if not ours or not self.rust.functions:
            return NO_PLACE
        return AT_FAULT if self.meets(ours) else AGREED if self.agreed(ours) else IN_ANOTHER

    @property
    def not_compared(self) -> bool:
        """Both reject it, and one of them does not say where."""
        return bool(self.new and self.new.kind == self.rust.kind == REJECT
                    and not (self.new.functions and self.rust.functions))

    @property
    def misbehaves(self) -> bool:
        return any(status != 0 for status in self.runs.values()) or wrong(self.memory)

    def judged(self, checker: str) -> tuple[Verdict, str]:
        return (self.gti, self.outcome) if checker == CURRENT else (self.new, self.new_outcome)


AT_FAULT, AGREED, IN_ANOTHER, NO_PLACE = ("in the function that rustc blames", "at an agreed place",
                                          "in another function, which proves nothing", "without a place to compare")
ACCEPTED, AMBIGUOUS, NO_BODY, UNJUDGED = "accepted", "ambiguous", "without a body", "unjudged"


def blame(name: str, new: Verdict) -> str:
    """What the new checker says of the function `name` that rustc blames. One accepted body is enough.

    A name that only other classes have is `ambiguous` if one of them is accepted.
    """
    if name in new.accepted:
        return ACCEPTED
    if name in new.unjudged:
        return UNJUDGED
    last = name.rsplit("::", 1)[-1]
    if last in {other.rsplit("::", 1)[-1] for other in new.accepted}:
        return AMBIGUOUS
    return UNJUDGED if last in {other.rsplit("::", 1)[-1] for other in new.unjudged} else NO_BODY


@functools.cache
def agreed_places() -> list[dict]:
    listed = json.loads(PLACES.read_text(encoding="utf-8"))
    if any(not one["reason"] for one in listed):
        raise ValueError("an agreed place needs a reason")
    return listed


def same_function(one: str, other: str) -> bool:
    """Whether both names can be one function. Older records leave out the class."""
    return one == other or ("::" in one) != ("::" in other) and one.rsplit("::", 1)[-1] == other.rsplit("::", 1)[-1]


def wrong(finding: Finding | None) -> bool:
    return finding is not None and finding.kind in (BAD_ACCESS, WRONG_VALUE)


def classify_gti(status: int, output: str) -> Verdict:
    errors = re.findall(r"error\[(GTI-[A-Z]\d+)\]: (.*)", output)
    codes = sorted({code for code, _ in errors})
    message = errors[0][1] if errors else ""
    # Whatever it printed before is not a verdict.
    if status == -1:
        return Verdict(OVER_LIMIT, codes, output)
    if status < 0 or status > 128:  # a shell reports signal 11 as 139
        return Verdict(CRASHED, codes, f"signal {-status if status < 0 else status - 128}")
    if status not in (0, 1, 65):
        return Verdict(ICE, codes, f"unexpected compiler exit status {status}")
    if status == 0 and errors:
        return Verdict(ICE, codes, "error diagnostics with a successful exit status")
    if status == 0 and not errors:
        return Verdict(ACCEPT)
    if GTI_ICE in codes or not errors:
        crash = next((text for code, text in errors if code == GTI_ICE), "no diagnostic")
        return Verdict(ICE, codes, crash)
    if set(codes) <= GTI_BORROW:
        return Verdict(REJECT, codes, message, primary_codes=[code for code, _ in errors])
    foreign = [text for code, text in errors if code not in GTI_BORROW]
    if all(map(RESTRICTIONS.match, foreign)):
        return Verdict(RESTRICTED, codes, foreign[0])
    return Verdict(OTHER, codes, foreign[0])


def judge_new(status: int, output: str, source: str, mir: str | None
              ) -> tuple[Verdict, region_check.Report | None]:
    """The new checker's verdict, from its own report only.

    `output` is that of `gti` with `region_check.ENVIRONMENT`. What today's checker says in
    it is never a verdict; only an internal error counts, since it ends the compilation.
    """
    outcome = classify_gti(status, output)
    if status == 0 and GTI_ICE not in outcome.codes and re.search(r"error\[GTI-", output):
        return Verdict(UNCHECKED, message="error diagnostics with a successful exit status"), None
    if outcome.kind in BROKEN:
        return outcome, None
    # An analysis that fails after its bodies were judged judged a broken program.
    if refused := region_check.refusal(output):
        # Without a program there is nothing that was built without a check.
        # The line repeats the error, in newer compilers with its code, its place and its notes.
        said = refused.removeprefix(region_check.REFUSED_TODAY)
        repeated = any(said == text or said.startswith(f"{text} {code} at ")
                       for code, text in re.findall(r"error\[(GTI-[A-Z]\d+)\]: (.*)", output))
        stopped = status != 0 and repeated and region_check.SUMMARY not in output
        return Verdict(NOT_REACHED if stopped else UNCHECKED, message=refused), None
    if status == 0 and re.search(r"^region-check summary:.* (mir=no|checked=0)\b", output, re.M):
        return Verdict(UNCHECKED), None
    try:
        report = region_check.read(output)
        region_check.check_coverage(report, source, mir)
    except region_check.NotJudged as problem:
        return Verdict(NOT_JUDGED, message=str(problem)), None
    if not report.reached:
        return Verdict(NOT_REACHED), report
    if report.counts["rejected"]:
        return Verdict(REJECT, sorted({r.kind for r in report.rejections}), functions=rejected_functions(report),
                       primary_codes=[r.kind for r in report.rejections]), report
    if report.taken_back:
        return Verdict(TAKEN_BACK, message=report.reasons[0]), report
    kind, message = ACCEPT, ""
    if report.counts["unsupported"]:
        # What today's compiler leaves unfinished says nothing about the new checker.
        kind = UNSUPPORTED
        message = INCOMPLETE if INCOMPLETE in report.reasons else "; ".join(sorted(report.reasons))
    # Without MIR nothing but the report says that every body was checked. A rejection
    # needs no more, because the caller looks at its place or at rustc's verdict.
    if mir is None:
        kind = UNCONFIRMED_ACCEPT if kind == ACCEPT else f"{kind}, {UNCONFIRMED}"
    accepted, unjudged = functions_by_verdict(report) if report.counts["unsupported"] else ([], [])
    return Verdict(kind, message=message, accepted=accepted, unjudged=unjudged), report


def classify_enforced(status: int, output: str) -> Verdict:
    """What a compilation says in which the new checker decides alone. Nothing but the exit
    status and the error codes counts."""
    errors = re.findall(r"error\[(GTI-[A-Z]\d+)\]: (.*)", output)
    codes, found = sorted({code for code, _ in errors}), classify_gti(status, output)
    found.enforced = True
    if found.kind in BROKEN or found.kind == ACCEPT:
        return found
    if status != 65:
        return Verdict(ICE, codes, f"unexpected compiler exit status {status}", enforced=True)
    foreign = [text for code, text in errors if code not in ENFORCED_BORROW | {GTI_NO_PROOF}]
    if foreign:
        found.kind, found.message = RESTRICTED if all(map(RESTRICTIONS.match, foreign)) else OTHER, foreign[0]
        return found
    if all(RESTRICTED_STORAGE.match(text) for _, text in errors):
        found.kind, found.message = RESTRICTED, errors[0][1]
        return found
    if rejected := [(code, text) for code, text in errors if code != GTI_NO_PROOF]:
        return Verdict(REJECT, codes, rejected[0][1], enforced=True, primary_codes=[code for code, _ in errors])
    return Verdict(UNSUPPORTED, codes, errors[0][1], enforced=True)


def judge_enforced(status: int, output: str, reported: tuple[int, str], source: str, mir: str | None) -> Verdict:
    """The enforced verdict, with the functions that the report of the same mode names."""
    verdict = classify_enforced(status, output)
    if verdict.kind not in (ACCEPT, REJECT, UNSUPPORTED):
        return verdict
    again = classify_enforced(*reported)
    if (again.kind, again.codes) != (verdict.kind, verdict.codes):
        verdict.contradiction = f"with a report it says {again.kind} {' '.join(again.codes)}".strip()
        return verdict
    said, _ = judge_new(*reported, source, mir)
    verdict.functions, verdict.accepted, verdict.unjudged = said.functions, said.accepted, said.unjudged
    if verdict.kind == REJECT and not verdict.functions:
        # The frontend refused the program, so no body has a verdict. The place of the error is what is left.
        verdict.functions = functions_at(source, output)
    if said.kind.removesuffix(f", {UNCONFIRMED}") not in {
            ACCEPT: (ACCEPT,), REJECT: (REJECT, NOT_REACHED), UNSUPPORTED: (UNSUPPORTED,)}[verdict.kind]:
        verdict.contradiction = f"its report says {said.kind}: {said.message[:150]}"
    return verdict


# How the methods are called that Rust's traits have instead of GTI's own forms.
RUST_NAMES = {"constructor": "new", "destructor": "drop", "use": "use_"}


def rust_name(body: str) -> str:
    """What the Rust programs call the function of a body, with its class."""
    *classes, name = body.split("::")
    return "::".join([*classes[-1:], RUST_NAMES.get(name, name)])


def rejected_functions(report: region_check.Report) -> list[str]:
    return sorted({rust_name(name) for name, verdict in report.bodies.values() if verdict == "rejected"})


def functions_by_verdict(report: region_check.Report) -> tuple[list[str], list[str]]:
    """The functions with an accepted body, and those with a body that is not. One can be both."""
    found = {(rust_name(name), verdict == "accepted") for name, verdict in report.bodies.values()}
    return tuple(sorted(name for name, accepted in found if accepted == wanted) for wanted in (True, False))


# What the new checker calls the initializers of the program's variables.
INITIALIZER = "module"
GTI_BLOCK = re.compile(
    r"^\s*(?:(?:export|abstract) )*(?:class|struct|interface|for (?:<[^>]*> )?concept) ([\w:]+)[^{;]*\{"
    r"|(?:(?:operator *(\S+?)|(~?\w+))(?:<[^<>(){};]*(?:<[^<>(){};]*>[^<>(){};]*)*>)?\((?:[^(){};]|\((?:[^(){};]|\([^(){};]*\))*\))*\)"
    r"(?: (?:mut|override|const|requires)\b[^{};]*)?(?: ?&&)?(?: ?: ?[^;]*?\))?\s*)\{|[{}]", re.M)


def gti_functions(source: str) -> list[tuple[int, str]]:
    """The same for a GTI program. A closure belongs to the function around it."""
    found, blocks = [], []
    for token in GTI_BLOCK.finditer(source):
        if token[0] == "}":
            blocks[-1:] = []
            if not blocks:
                found.append((token.start() + 1, INITIALIZER))
            continue
        name = token[3] or token[2] and f"operator{token[2]}"
        inside = any(kind == "function" for kind, _ in blocks)
        if name in ("if", "for", "while", "switch", "catch") or inside or not (name or token[1]):
            blocks.append(("", ""))
        elif token[1]:
            blocks.append(("class", token[1].rsplit("::", 1)[-1]))
        else:
            owner = next((own for _, own in reversed(blocks) if own), "")
            name = "drop" if name.startswith("~") else "new" if name == owner else name
            blocks.append(("function", ""))
            found.append((token.start(), f"{owner}::{name}" if owner else name))
    return found


def functions_at(source: str, output: str) -> list[str]:
    """The functions of the entry file in which GTI's errors are."""
    lines = [0, *(at.end() for at in re.finditer("\n", source))]
    starts, found = gti_functions(source), set()
    for line, column in re.findall(r":(\d+):(\d+): error\[GTI-\w+\]:", output):
        if int(line) < len(lines):
            at = lines[int(line) - 1] + int(column) - 1
            found.update([RUST_NAMES.get(name, name) for start, name in starts if start <= at][-1:])
    return sorted(found)


def rust_functions(source: str) -> list[tuple[int, str]]:
    """Where each function starts, and its name with the class or trait that it is in."""
    found, blocks = [], []  # the class of every open brace, or "" for another one
    for token in re.finditer(r"^(?:(thread_local! \{) )?static \w+:|^\s*(?:unsafe )?impl\b([^{;]*)\{|\btrait (\w+)[^{;]*\{|\bfn (\w+)|[{}]", source, re.M):
        if token[0] == "}":
            blocks[-1:] = []
        elif token[0].startswith(("static", "thread_local!")):  # what starts a variable is in no function
            blocks += [""] * bool(token[1])
            found.append((token.start(), INITIALIZER))
        elif token[4]:
            owner = next((name for name in reversed(blocks) if name), "")
            found.append((token.start(), f"{owner}::{token[4]}" if owner else token[4]))
        else:
            # `impl<'a> Trait<X> for path::Type<'a>` is about `Type`.
            head = re.sub(r"^\s*<(?:[^<>]|<[^<>]*>)*>", "", (token[2] or "").replace("->", "  "))
            named = re.match(r"[&'\w\s]*?\b(?:\w+::)*(\w+)\s*(?:<|$|where\b)", re.split(r"\bfor\b(?!\s*<)", head)[-1].strip())
            blocks.append(token[3] or (named[1] if named else ""))
    return found


def classify_rust(status: int, output: str, source: str = "") -> Verdict:
    if status == 0:
        return Verdict(ACCEPT)
    if status < 0:
        return Verdict(OTHER, [], output if status == -1 else f"signal {-status}")
    # Each error with its own notes: the note of one says nothing about the next.
    blocks = re.split(r"^(?=error(?:\[E\d+\])?: )", output, flags=re.M)[1:]
    errors, foreign = [], []
    for block in blocks:
        code, text = re.match(r"error(?:\[(E\d+)\])?: (.*)", block).groups(default="")
        if text.startswith(("aborting due to", "could not compile")):
            continue
        errors.append((code, text))
        if not (code in RUST_BORROW or not code and RUST_LIFETIME in text
                or not code and RUST_NOT_GENERAL.fullmatch(text)
                or text == RUST_OVERRIDE and "lifetime mismatch" in block
                or text == RUST_SIGNATURE and "the lifetime requirements from the" in block
                or code == "E0308" and RUST_GENERAL in block):
            foreign.append(text)
    codes = sorted({code or "lifetime" for code, _ in errors})
    if foreign or not errors:
        return Verdict(OTHER, codes, foreign[0] if foreign else "no diagnostic")
    start = re.search(r"^(async fn main_task|fn main)\(\)", source, re.M)
    before_main = source.count("\n", 0, start.start() if start else 0)
    blamed, functions, sites = set(), set(), []
    starts = [((source.count("\n", 0, at) + 1, at - source.rfind("\n", 0, at)), name)
              for at, name in rust_functions(source)]
    # Only the place of the error itself, never that of a note.
    for code, text, line, column in re.findall(r"^error(?:\[(E\d+)\])?: (.*)\n *--> [^:\n]+:(\d+):(\d+)$",
                                 output, re.M):
        sites.append({"file": {"source": "entry", "sha256": digest(source)}, "code": code or "lifetime",
                      "line": int(line), "column": int(column)})
        # This message names a trait, not a variable.
        name = None if RUST_NOT_GENERAL.fullmatch(text) else re.search(r"`\*?(\w+)", text)
        blamed.add(FUNCTION if int(line) <= before_main else name[1] if name else "main")
        functions.update([MAIN.get(name, name) for start, name in starts if start <= (int(line), int(column))][-1:])
    return Verdict(REJECT, codes, errors[0][1], blamed=sorted(blamed), functions=sorted(functions),
                   relation=blamed == {FUNCTION} and set(codes) <= RUST_RELATION,
                   primary_codes=[code or "lifetime" for code, _ in errors],
                   rejection_sites=sites if len(sites) == len(errors) else None)


def marked_lines(output: str, mark: str) -> list[str]:
    """The report that the compiler wrote with this mark, without the mark."""
    return [line.removeprefix(mark) for line in output.splitlines()
            if line.startswith((mark + "summary", mark + "body", mark + "reject", mark + "unsupported", mark + "total",
                                mark + "NO MIR", mark + "taken"))]


def judge_beside_error(output: str, mark: str = "beside-error ") -> Verdict:
    """The new checker on MIR that an internal error left behind, with the kind "" without one.

    With the mark `past-refusal ` it is the MIR of a program that today's checker refuses.
    """
    marked = marked_lines(output, mark)
    if not marked:
        return Verdict("")
    if marked == ["NO MIR"]:
        return Verdict("no MIR")
    try:
        report = region_check.read("\n".join(f"region-check {line}" for line in marked))
    except region_check.NotJudged:
        return Verdict(NOT_JUDGED)
    if not report.reached:
        return Verdict(NOT_REACHED)
    if report.counts["rejected"]:
        return Verdict(REJECT, functions=rejected_functions(report))
    if report.counts["unsupported"]:
        accepted, unjudged = functions_by_verdict(report)
        return Verdict(UNSUPPORTED, accepted=accepted, unjudged=unjudged)
    return Verdict(ACCEPT)


def outcome(gti: Verdict, rust: Verdict) -> str:
    if rust.kind == OTHER:
        return INVALID
    if gti.kind == ICE:
        return CRASH
    if gti.kind in BROKEN:
        return gti.kind
    if gti.kind == OTHER:
        return INVALID
    if gti.kind == RESTRICTED:
        return RESTRICTED
    if gti.kind in (UNCHECKED, TAKEN_BACK):
        return gti.kind
    # An acceptance that nothing confirms agrees with nothing, but it can still be wrong.
    if gti.kind == UNCONFIRMED_ACCEPT and rust.kind == REJECT:
        return RELATION if rust.relation else UNSOUND
    if gti.kind not in (ACCEPT, REJECT):
        return NO_VERDICT
    if rust.relation:
        return RELATION if gti.kind == ACCEPT else NO_RELATION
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


def wait_while_paused() -> None:
    """Start nothing while the file that `GTI_SWEEP_PAUSE` names exists.

    Another task that needs the machine creates the file, and removes it when it is done.
    """
    pause = os.environ.get("GTI_SWEEP_PAUSE")
    while pause and os.path.exists(pause):
        time.sleep(PAUSE_SECONDS)


def invoke(command: list[str], cwd: Path, seconds: int = 0) -> tuple[int, str]:
    """The exit status and the output, or -1 and which limit the process passed."""
    wait_while_paused()
    seconds = seconds or TIMEOUT_SECONDS
    with tempfile.TemporaryFile() as output:
        process = subprocess.Popen(command, cwd=cwd, stdin=subprocess.DEVNULL, stdout=output,
                                   stderr=output, start_new_session=True)
        deadline, passed, delay = time.monotonic() + seconds, "", 0.001
        try:
            while process.poll() is None and not passed:
                if time.monotonic() > deadline:
                    passed = f"stopped after {seconds} s"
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


def invoke_with(compiler: str, before: list[str] | None = None) -> Callable[[list[str], Path], tuple[int, str]]:
    """`invoke` that adds what the compiler needs for the program: arguments, and the environment `before` it."""
    def start(command: list[str], cwd: Path) -> tuple[int, str]:
        if command[0] == compiler:
            source = (cwd / command[1]).read_text(encoding="utf-8")
            command = [*(before or []), *command, *profile(source)]
        return invoke(command, cwd)
    return start


@dataclass
class Tools:
    compiler: str
    rustc: str
    work: Path
    new: str = ""
    memory: MemoryCheck | None = None
    # rustc's verdicts by the hash of the program, if another machine ran rustc.
    recorded: dict[str, Verdict] | None = None
    # Where to keep them, if this machine is that other one.
    asked: dict[str, Verdict] | None = None
    execute_accepted: bool = False
    library: str = ""
    new_library: str = ""
    # The verdict of `new` is what it says when it decides alone.
    enforce: bool = False
    memory_enforced: MemoryCheck | None = None

    @property
    def enforcing(self) -> list[str]:
        return ["/usr/bin/env", "-u", "GTI_REGION_CHECK", ENFORCING,
                *([f"GTI_STDLIB_PATH={self.new_library}"] if self.new_library else [])]


# The variables whose end the memory check has to be told about.
WATCHED = ("o", "p", "local", "c", "x", "own")


def digest(source: str) -> str:
    return hashlib.sha256(source.encode("utf-8")).hexdigest()


def judge_rust(name: str, source: str, tools: Tools) -> Verdict:
    key = digest(source)
    if tools.recorded is not None:
        if key not in tools.recorded:
            raise ValueError(f"no recorded verdict of rustc on {name}; run `rustc` again")
        return tools.recorded[key]
    if tools.asked is not None and key in tools.asked:
        return tools.asked[key]
    file, metadata = tools.work / f"{name}.rs", tools.work / f"{name}.rmeta"
    file.write_text(source, encoding="utf-8")
    verdict = classify_rust(*invoke(
        [tools.rustc, "--edition", "2021", "--crate-name", "pair", "--emit",
         f"metadata={metadata}", file.name], tools.work), source)
    metadata.unlink(missing_ok=True)
    if tools.asked is not None:
        tools.asked[key] = verdict
    return verdict


def rust_status(name: str, source: str, tools: Tools) -> int | None:
    """How the program exits, if rustc accepts it. None if it does not or nobody ran it."""
    verdict = judge_rust(name, source, tools)
    if verdict.kind == ACCEPT and verdict.status is None and tools.recorded is None:
        # rustc names its object files after the crate, so two programs need two directories.
        with tempfile.TemporaryDirectory(dir=tools.work) as folder:
            Path(folder, "pair.rs").write_text(source, encoding="utf-8")
            status, _ = invoke([tools.rustc, "--edition", "2021", "--crate-name", "pair", "-o",
                                "pair", "pair.rs"], Path(folder))
            if status == 0:
                ended, _ = invoke([str(Path(folder, "pair"))], tools.work)
                verdict.status = ended if ended >= 0 else None
    return verdict.status


@functools.cache
def listed_exits() -> list[dict]:
    listed = json.loads(EXITS.read_text(encoding="utf-8"))
    if any(set(one) != {"match", "status", "reason"} or type(one["status"]) is not int
           or not one["reason"].strip() for one in listed):
        raise ValueError("a listed exit needs a match, a status and a reason")
    return listed


def right_status(case: Case, tools: Tools) -> int | None:
    """How the GTI program exits if nothing is wrong, or None if nobody knows.

    A program that rustc rejects should give what it gives without its event.
    """
    if listed := next((one for one in listed_exits() if fnmatchcase(case.key, one["match"])), None):
        return listed["status"]
    name, source = borrow_replay.program_name(case.key), render(case).rust
    if judge_rust(name, source, tools).kind == ACCEPT:
        return rust_status(name, source, tools)  # None too if functions have no body here
    source = render(replace(case, event="none")).rust
    if tools.recorded is not None and digest(source) not in tools.recorded:
        return 0
    return rust_status(f"{name}-quiet", source, tools) or 0


def second_fault(case: Case, rust: Verdict, tools: Tools) -> str:
    """Why the program seems to have more than one fault, or "".

    Two faults may be about one variable, so the names that rustc gives do not tell. Two
    kinds of error do, and so does an error that is there without the event.
    """
    if rust.kind != REJECT or fnmatchcase(case.route, "closure_results.*_type_wrong"):
        return ""  # In these, one closure does not fit a type, and rustc says it of the closure and of what it borrows.
    if len(rust.blamed) > 1:
        return f"rustc blames {', '.join(rust.blamed)}"
    if len(rust.codes) > 1:
        return f"rustc reports {', '.join(rust.codes)}"
    route = find_route(case.route)
    if case.event == "none" or route.inner or route.never or route.unrelated:
        return ""
    quiet = replace(case, event="none")
    alone = judge_rust(quiet.key.replace("/", "-") + "-quiet-" + case.event,
                       render(quiet).rust, tools)
    if alone.kind == REJECT:
        return f"rustc reports {', '.join(alone.codes)} without the event"
    return ""


def judge_gti(name: str, source: str, tools: Tools) -> tuple[Verdict, Verdict | None]:
    """What today's checker says and, if there is one, the new one."""
    file, mir = tools.work / f"{name}.gti", tools.work / f"{name}.mir"
    file.write_text(source, encoding="utf-8")
    status, output = invoke(["/usr/bin/env", "-u", "GTI_REGION_CHECK",
                             *([f"GTI_STDLIB_PATH={tools.library}"] if tools.library else []),
                             tools.compiler, file.name, *profile(source), "--emit-mir", "-o", os.devnull], tools.work)
    gti = classify_gti(status, output)
    if gti.kind == REJECT:
        library = Path(tools.library) if tools.library else None
        try:
            gti.rejection_sites = [
                {"file": region_check.source_identity(site, file, library), "line": int(line),
                 "column": int(column), "code": code}
                for site, line, column, code in re.findall(
                    r"^([^\n]+?):(\d+):(\d+): error\[(GTI-\w+)\]:", output, re.M)]
        except (OSError, ValueError):
            gti.rejection_sites = None
    if not tools.new:
        return gti, None
    if tools.enforce:
        arguments = [tools.new, file.name, *profile(source), "--emit-mir", "-o"]
        plain = invoke([*tools.enforcing, *arguments, os.devnull], tools.work)
        reported = invoke([*tools.enforcing, region_check.ENVIRONMENT, *arguments, mir.name], tools.work)
        new = judge_enforced(*plain, reported, source, mir.read_text(encoding="utf-8") if mir.exists() else None)
        mir.unlink(missing_ok=True)
        try:
            new.rejection_sites = region_check.rejection_evidence(
                region_check.read(reported[1]), file, Path(tools.new_library) if tools.new_library else None)
        except (region_check.NotJudged, ValueError, OSError):
            new.rejection_sites = None
        return gti, new
    def ask(words: str) -> tuple[int, str]:
        return invoke(["/usr/bin/env", region_check.ENVIRONMENT + words, *([f"GTI_STDLIB_PATH={tools.new_library}"] if tools.new_library else []), tools.new, file.name, *profile(source), "--emit-mir", "-o", mir.name], tools.work)

    # `past-refusals` makes the check an analysis of its own. The verdict is that of the build's.
    status, output = ask(",beside-errors")
    new, _ = judge_new(status, output, source,
                       mir.read_text(encoding="utf-8") if mir.exists() else None)
    try:
        new.rejection_sites = region_check.rejection_evidence(region_check.read(output), file,
                                                             Path(tools.new_library) if tools.new_library else None)
    except (region_check.NotJudged, ValueError, OSError):
        new.rejection_sites = None
    refused, broken = Verdict(""), judge_beside_error(output)
    if new.kind in (NOT_REACHED, TAKEN_BACK) or new.kind == ICE and broken.kind in ("", "no MIR"):
        _, output = ask(",past-refusals,beside-errors")
        if "unknown value" in output:  # An older check does not take the two words together.
            _, output = ask(",past-refusals")
        refused = judge_beside_error(output, "past-refusal ")
        broken = judge_beside_error(output) if new.kind != ICE or not broken.kind else broken
    new.behind_refusal, new.beside_error = refused.kind, broken.kind
    new.behind_functions = broken.functions or refused.functions
    if broken.kind:
        new.accepted, new.unjudged = broken.accepted, broken.unjudged
    mir.unlink(missing_ok=True)
    return gti, new


def judge_rust_side(case: Case, tools: Tools) -> tuple[Verdict, str, Verdict | None]:
    """All that rustc says for `case`: of the program, of a second fault, of the same words."""
    name = borrow_replay.program_name(case.key)
    rust = judge_rust(name, render(case).rust, tools)
    if tools.asked is not None:
        rust_status(name, render(case).rust, tools)
        right_status(case, tools)
    direct = find_route(case.route).direct
    return rust, second_fault(case, rust, tools), direct and judge_rust(
        f"{name}-direct", render(case, route=direct).rust, tools)


def compare(case: Case, tools: Tools, run_memory: bool = False) -> Result:
    program, name, work = render(case), borrow_replay.program_name(case.key), tools.work
    gti, new = judge_gti(name, program.gti, tools)
    rust, fault, direct = judge_rust_side(case, tools)
    result = Result(case.key, outcome(gti, rust), gti, rust, direct=direct, second_fault=fault)
    if new:
        result.new, result.new_outcome = new, outcome(new, rust)
    if flat := find_route(case.route).flat:
        result.flat, result.new_flat = judge_gti(f"{name}-flat", render(case, route=flat).gti, tools)
    if shape_of(case) in BESIDE_UNSAFE:
        result.beside, result.new_beside = judge_gti(
            f"{name}-unsafe", beside_unsafe(program.gti), tools)
    # A program that leaves out bodies is judged, and the one that has them is run.
    whole, runs_file = program.gti, work / f"{name}.gti"
    if linked := find_route(case.route).linked:
        whole, runs_file = render(case, route=linked).gti, work / f"{name}-linked.gti"
        runs_file.write_text(whole, encoding="utf-8")
    result.approximate = shapes().get(shape_of(case), "")
    result.gti_sha256, result.rust_sha256 = digest(program.gti), digest(program.rust)
    result.executed_sha256 = digest(whole)
    if tools.execute_accepted:
        for label, compiler, library, verdict in (("previous", tools.compiler, tools.library, gti), ("candidate", tools.new, tools.new_library, new)):
            if not compiler or not verdict or verdict.kind != ACCEPT:
                continue
            result.execution[label] = {}
            for level in borrow_replay.LEVELS:
                binary = work / f"{name}-{label}-{level}"
                binary.unlink(missing_ok=True)
                status, output = invoke(["/usr/bin/env", "-u", "GTI_REGION_CHECK",
                                         *([f"GTI_STDLIB_PATH={library}"] if library else []),
                                         compiler, runs_file.name, *profile(whole), "-" + level, "-o", str(binary)], work)
                code = invoke([str(binary)], work)[0] if status == 0 and binary.is_file() else None
                result.execution[label][level] = {"build_status": status, "run_status": code, "message": output[-1000:]}
                binary.unlink(missing_ok=True)
    if tools.enforce and result.new_outcome == UNSOUND:
        for level in ("-O0", "-O3"):
            binary = work / f"{name}{level}"
            status, output = invoke([*tools.enforcing, tools.new, runs_file.name, *profile(whole), level, "-o", str(binary)], work)
            if status != 0:
                later = classify_enforced(status, output)
                if later.kind != ICE or later.codes:
                    result.new, result.new_outcome = later, outcome(later, rust)
                result.runs.clear()
                break
            result.runs[level] = invoke([str(binary)], work)[0]
            binary.unlink(missing_ok=True)
    elif result.outcome == UNSOUND and not tools.execute_accepted:
        for level in ("-O0", "-O3"):
            binary = work / f"{name}{level}"
            status, output = invoke([tools.compiler, runs_file.name, *profile(whole), level, "-o", str(binary)],
                                    work)
            if status != 0:
                # Borrow checking passed and a later stage did not. Without a diagnostic of GTI, only
                # the build failed, say for a missing C function: the program stays accepted.
                later = classify_gti(status, output)
                if later.kind != ICE or later.codes:
                    result.gti, result.outcome = later, outcome(later, rust)
                result.runs.clear()
                break
            result.runs[level] = invoke([str(binary)], work)[0]
            binary.unlink(missing_ok=True)
    if tools.memory and run_memory:
        enforced = tools.enforce and result.new and result.new.kind == ACCEPT
        if enforced or result.gti.kind == ACCEPT:
            result.memory = (tools.memory_enforced if enforced else tools.memory).run(
                name, whole, WATCHED, right_status(case, tools))
            if wrong(result.memory):
                if result.gti.kind == ACCEPT:
                    result.outcome = UNSOUND
                if result.new and result.new.kind.startswith(ACCEPT):
                    result.new_outcome = UNSOUND
        # A shape's own use may be only the container, which reads nothing that ended.
        # A missing relation makes a function wrong for another caller, not this program.
        unsafe = rust.kind == REJECT and not rust.relation
        if unsafe and case.use == "value" and (raw := render_raw(case)):
            result.twin = tools.memory.run(f"{name}-raw", raw, WATCHED, right_status(case, tools))
    return result


@dataclass
class Entry:
    match: str
    outcome: str
    reason: str
    issue: int | None = None
    # A program that compiles once the repair is in the compiler. From then on the entry
    # explains nothing, and leaving it in the list fails the run.
    until: str = ""
    # The reason also holds for the new checker. Only an entry with `until` may say so.
    new: bool = False
    used: int = 0


def load_reviewed(path: Path) -> list[Entry]:
    entries = [Entry(**item) for item in json.loads(path.read_text(encoding="utf-8"))]
    for entry in entries:
        if entry.outcome not in (UNSOUND, RELATION, STRICT, CRASH, INVALID):
            raise ValueError(f"{entry.match}: unknown outcome {entry.outcome!r}")
        if not entry.reason.strip():
            raise ValueError(f"{entry.match}: a reviewed difference needs a reason")
        if entry.new and not entry.until:
            raise ValueError(f"{entry.match}: what the new checker accepts needs the program that ends the excuse")
    return entries


def judged_by_shape(results: list[Result]) -> dict[str, list[int]]:
    """By shape: wrong pairs that the new checker rejects, of how many; right ones that it accepts, of how many.

    A rejection in another function than rustc's is none."""
    counts: dict[str, list[int]] = defaultdict(lambda: [0, 0, 0, 0])
    for result in results:
        if result.rust.kind in (REJECT, ACCEPT):
            at = 0 if result.rust.kind == REJECT else 2
            row = counts[shape_of(parse_key(result.key))]
            row[at] += bool(result.new) and result.new.kind == result.rust.kind and not result.rejected_elsewhere
            row[at + 1] += 1
    return dict(counts)


def pairs_since(counts: dict[str, list[int]], recorded: dict) -> str:
    """How the pairs of this run differ from those of the recorded one."""
    before, now = ({shape: row[1] + row[3] for shape, row in rows.items()} for rows in (recorded["shapes"], counts))
    changed = [f"{now.get(s, 0) - before.get(s, 0):+} {s}" for s in sorted({*before, *now})
               if now.get(s, 0) != before.get(s, 0)]
    return f"{sum(before.values())} on {recorded['commit']}" + "".join(f", {text}" for text in changed)


def without_verdict(results: list[Result]) -> dict[str, dict[str, list[str]]]:
    """By shape and cause: the wrong pairs of which nothing shows whether the new checker sees the fault.

    None of them is a pass. Once the checker decides alone, each has to be an error.
    """
    found: dict[str, dict[str, list[str]]] = defaultdict(lambda: defaultdict(list))
    for result in results:
        new = result.new
        if not new or result.rust.kind != REJECT or new.kind in (ACCEPT, REJECT):
            continue
        behind = new.behind_refusal or new.beside_error
        if behind in (ACCEPT, REJECT):
            continue
        # A stop that hides the verdict is named by its code, and a reason of the checker by itself.
        stop = next(iter(re.findall(r"GTI-\w+", new.message)), "") or " ".join(new.codes) or "no code"
        cause = ("unsupported" if new.kind.startswith(UNSUPPORTED) else f"unsupported behind {stop}" if behind.startswith(UNSUPPORTED)
                 else f"nothing behind {stop}")
        found[shape_of(parse_key(result.key))][cause].append(result.key)
    return {shape: dict(causes) for shape, causes in found.items()}


def check_without_verdict(results: list[Result], recorded: dict[str, dict[str, int]]) -> list[str]:
    """A wrong pair that newly has no verdict fails the run, and so does a count that is too high by now."""
    found, failures = without_verdict(results), []
    for shape in sorted({*found, *recorded}):
        now, before = found.get(shape, {}), recorded.get(shape, {})
        for cause in sorted({*now, *before}):
            count, known = len(now.get(cause, [])), before.get(cause, 0)
            if count > known:
                failures.append(f"{count - known} more wrong pairs of {shape} without a verdict, {cause}: {count}, not {known}, such as {now[cause][-1]}")
            elif count < known:
                failures.append(f"stale count of wrong pairs of {shape} without a verdict, {cause}: {count}, not {known}")
    return failures


def check_judged(results: list[Result], recorded: dict) -> list[str]:
    """What the new checker judged as rustc does on the recorded commit and no longer does, and new wrong rejections."""
    counts, failures = judged_by_shape(results), []
    for shape, row in recorded["shapes"].items():
        now = counts.get(shape, [0, 0, 0, 0])
        for at, what in ((0, "rejected wrong"), (2, "accepted right")):
            if now[at] < row[at]:
                failures.append(f"fewer {what} pairs of {shape}: {now[at]} of {now[at + 1]}, "
                                f"and on {recorded['commit']} {row[at]} of {row[at + 1]}")
    rejected = [r.key for r in results if r.new_outcome == STRICT]
    listed = recorded["too_strict"]
    if any(not entry["reason"] for entry in listed):
        raise ValueError("a listed wrong rejection needs a reason")
    failures += [f"{NEW} rejects a right pair that is not on the list: {key}" for key in rejected
                 if not any(fnmatchcase(key, entry["match"]) for entry in listed)]
    failures += [f"stale entry of a wrong rejection: {entry['match']}" for entry in listed
                 if not any(fnmatchcase(key, entry["match"]) for key in rejected)]
    return failures + check_without_verdict(results, recorded.get("without_verdict", {}))


def not_counted(results: list[Result]) -> list[str]:
    """What would otherwise only be a number in a column."""
    found = [f"rustc refuses it for a reason that is not about borrows: {r.key}: {r.rust.message[:110]}"
             for r in results if r.rust.kind == OTHER]
    found += [f"the report of {NEW} contradicts itself or the program: {r.key}: {r.new.message[:110]}"
              for r in results if r.new and NOT_JUDGED in (r.new.kind, r.new.beside_error)]
    # No verdict of the checker on the program, but the same mistake as one.
    recorded = json.loads(JUDGED.read_text(encoding="utf-8"))
    for listed, rust, new, what in (("accepted_behind", REJECT, ACCEPT, "accepts the MIR of a wrong program"),
                                    ("rejected_behind", ACCEPT, REJECT, "rejects the MIR of a right program")):
        with_new = [r for r in results if r.new and r.rust.kind == rust]
        hidden = [r.key for r in with_new if new in (r.new.beside_error, r.new.behind_refusal)]
        found += [f"{NEW} {what} that today's compiler stops: {key}" for key in hidden
                  if not any(fnmatchcase(key, one["match"]) for one in recorded[listed])]
        found += [f"stale entry in {listed} of {JUDGED.name}: {one['match']}" for one in recorded[listed]
                  if any(fnmatchcase(r.key, one["match"]) for r in with_new)
                  and not any(fnmatchcase(key, one["match"]) for key in hidden)]
    # A right program that misbehaves is compiled wrongly, or both checkers and rustc's twin miss its fault.
    return found + [f"rustc accepts it, and the program misbehaves: {r.key}" for r in results
                    if r.rust.kind == ACCEPT and r.misbehaves]


def not_gti(results: list[Result], entries: list[Entry]) -> list[str]:
    """The pairs whose program GTI refuses for a reason of its own: a mistake in the generator."""
    return [f"not valid GTI, so it compares nothing: {r.key}: {r.gti.message[:110]}" for r in results
            if r.gti.kind == OTHER and not NOT_OURS.match(r.gti.message)
            and not (r.outcome == INVALID and explain(r, entries))]


def expired(entries: list[Entry], tools: Tools) -> list[Entry]:
    """The entries whose repair one of the compilers has."""
    found = []
    for number, entry in enumerate(entries):
        if entry.until:
            file = tools.work / f"until-{number}.gti"
            file.write_text(entry.until, encoding="utf-8")
            # Under today's checks alone: the question is what the compiler can do.
            found += [entry] * any(
                invoke([compiler, file.name, "--emit-mir", "-o", os.devnull], tools.work)[0] == 0
                for compiler in {tools.compiler, tools.new} - {""})
    return found


def opened(listed: dict, compiler: str | list[str], work: Path) -> list[str]:
    """The refused forms that the compiler takes now, or refuses for another reason."""
    compiler = [compiler] if isinstance(compiler, str) else compiler
    found = []
    for number, entry in enumerate(listed["refused"]):
        file = work / f"refused-{number}.gti"
        file.write_text(entry["program"], encoding="utf-8")
        status, output = invoke([*compiler, file.name, *profile(entry["program"]), "--emit-mir", "-o", os.devnull], work)
        codes = sorted(set(re.findall(r"error\[([^\]]+)\]", output)))
        if status == 0 or codes != entry["codes"]:
            found.append(f"no pair contains {entry['form']}, and GTI "
                         + (f"refuses it for another reason now ({' '.join(codes) or 'no error'})" if status else "takes it now"))
    return found


def analyses(results: list[Result]) -> str:
    if any(r.new and r.new.enforced for r in results):
        return (f"  {NEW} decided alone, and its verdicts are the exit status and the error codes. "
                f"{sum(bool(r.new.contradiction) for r in results)} contradict its report")
    own = sum(r.new.kind not in BROKEN and r.new.kind != NOT_REACHED for r in results if r.new)
    beside = sum(bool(r.new.beside_error) and not r.new.behind_refusal for r in results if r.new)
    second = sum(bool(r.new.behind_refusal) for r in results if r.new)
    return (f"  {own} of {len(results)} pairs have their verdict from the build's own analysis. No verdicts: {beside} are read beside "
            f"an internal error, {second} in a second analysis without today's borrow errors")


def left_out(results: list[Result], checkers: list[str]) -> list[str]:
    """What a check leaves out or a list excuses, with the number of pairs. Nothing is left out silently."""
    lines: list[str] = []

    def count(what: str, found: list[Result], why: str = "") -> None:
        if found:
            lines.append(f"  {len(found):>5}  {what}" + (f": {why}" if why else "") + f"\n         {found[0].key}")

    routes = {r.key: find_route(parse_key(r.key).route) for r in results}
    wrong_ones = [r for r in results if r.rust.kind == REJECT]
    called = [r for r in results if parse_key(r.key).use == CALLED]
    count("not asked whether both kinds are there: the same program as another one", called)
    count("not asked whether both kinds are there: a route that is wrong for any caller",
          [r for r in results if routes[r.key].unrelated and parse_key(r.key).use != CALLED])
    single = {r.key for r in wrong_ones if len(r.rust.blamed) <= 1 and len(r.rust.codes) <= 1}
    quiet = {r.key for r in wrong_ones if parse_key(r.key).event == "none"}
    count("not asked whether the error is there without the event: the pair has no event",
          [r for r in wrong_ones if r.key in single & quiet])
    count("not asked whether the error is there without the event: the route is wrong without one",
          [r for r in wrong_ones if r.key in single - quiet and (
              routes[r.key].inner or routes[r.key].never or routes[r.key].unrelated)])
    count("the Rust program lacks a relation, as the route wants", [r for r in wrong_ones if r.rust.relation and routes[r.key].unrelated])
    count("the Rust program lacks a relation, as the shape wants",
          [r for r in wrong_ones if r.rust.relation and not routes[r.key].unrelated and shape_of(parse_key(r.key)) in LACKS_RELATION])
    count("an internal error in only one of the two forms, with an issue",
          [r for r in results if any((checker, r.key) in CRASHES_IN_ONE_FORM for checker in checkers)])
    count(f"{CURRENT} accepts it, and it did not run, because it did not build", [r for r in results if r.outcome == UNSOUND and not r.runs])
    if NEW not in checkers:
        return lines
    recorded = json.loads(JUDGED.read_text(encoding="utf-8"))
    for name, what, found in (
            ("too_strict", "right, and rejected", [r for r in results if r.new_outcome == STRICT]),
            ("accepted_behind", "wrong, and accepted behind a stop",
             [r for r in wrong_ones if ACCEPT in (r.new.beside_error, r.new.behind_refusal)]),
            ("rejected_behind", "right, and rejected behind a stop",
             [r for r in results if r.rust.kind == ACCEPT and REJECT in (r.new.beside_error, r.new.behind_refusal)])):
        for entry in recorded[name]:
            count(f"on the list, {what}, {entry['match']}", [r for r in found if fnmatchcase(r.key, entry["match"])], entry["reason"])
    count("wrong, and both reject it, but one of them does not say where", [r for r in results if r.not_compared])
    count("wrong, and also rejected in a function that rustc does not blame", [
        r for r in wrong_ones if r.new.kind == REJECT and not r.other_place
        and not all(any(same_function(ours, theirs) for theirs in r.rust.functions) for ours in r.new.functions)])
    for place in (AT_FAULT, AGREED, IN_ANOTHER, NO_PLACE):
        count(f"wrong, and rejected behind a stop {place}", [r for r in results if r.behind_place == place])
    unknown = [r for r in results if r.new.kind not in (ACCEPT, REJECT) and not r.new.kind.startswith(UNSUPPORTED)
               and r.new.beside_error in ("", "no MIR") and r.new.behind_refusal in ("", "no MIR")]
    for kind in (REJECT, ACCEPT):
        count(f"rustc says {kind}, and nothing shows what {NEW} would say", [r for r in unknown if r.rust.kind == kind])
    return lines


def print_not_generated(listed: dict) -> None:
    print("  no pair contains, so nothing above speaks for:")
    for entry in sorted(listed["not_generated"], key=lambda entry: entry["part"]):
        print(f"    {entry['part']}: {entry['form']}" + (f". {entry['known']}" if entry.get("known") else ""))
    print("  GTI refuses, so there is nothing to compare: " + "; ".join(e["form"] for e in listed["refused"]))


def excused(result: Result, entries: list[Entry]) -> bool:
    """Whether a reviewed reason, whose end is known, covers what the new checker accepts."""
    return any(entry.new and entry.outcome == result.new_outcome and fnmatchcase(result.key, entry.match)
               for entry in entries)


def explain(result: Result, entries: list[Entry]) -> Entry | None:
    for entry in entries:
        if entry.outcome == result.outcome and fnmatchcase(result.key, entry.match):
            entry.used += 1
            return entry
    return None


AXES = ("owner", "holder", "control", "use")


def one_sided(results: list[Result], checker: str) -> list[tuple[str, str]]:
    """What lacks one of the two kinds: (where, kind).

    With `rustc` the programs themselves are judged; otherwise what a checker and rustc
    agree on. A dimension with one kind would pass a checker that never looks at it.
    """
    seen: dict[str, set[str]] = defaultdict(set)
    refused = {parse_key(r.key).route for r in results if r.rust.kind == REJECT} if checker == "rustc" else set()
    for result in results:
        case = parse_key(result.key)
        shape, route = shape_of(case), find_route(case.route)
        if case.use == CALLED:  # the same program as another one, so it adds no kind
            continue
        if route.unrelated:  # wrong for any caller, so it says nothing about the others
            continue
        verdict, agreement = ((result.rust, AGREE) if checker == "rustc"
                              else result.judged(checker))
        # The full product varies everything, so there the variant is no shape.
        level = shape if checker == "rustc" else group_of(shape)
        for where in (shape, *(f"{level}: {axis} {getattr(case, axis)}" for axis in AXES)):
            seen[where] |= {verdict.kind} if agreement == AGREE or (
                agreement == NO_RELATION and shape in LACKS_RELATION and verdict.kind == REJECT) else set()
        if checker == "rustc":  # a caller that is right and one that is wrong
            seen[f"route {route.twin or case.route}"] |= {verdict.kind} | (
                {ACCEPT} if route.never or route.inner else set()) | ({REJECT} if partner(case.route) in refused else set())
    return [(where, kind) for where, kinds in seen.items()
            for kind in (ACCEPT, REJECT) if kind not in kinds]


@dataclass
class OneSided:
    """A reviewed reason why `where` has no program of this kind."""
    where: str
    checker: str
    missing: str
    reason: str
    issue: int | None = None
    # What the new checker has to learn before this can go. Empty for a reason that stays.
    open: str = ""


def load_one_sided(path: Path) -> list[OneSided]:
    entries = [OneSided(**item) for item in json.loads(path.read_text(encoding="utf-8"))]
    for entry in entries:
        if entry.checker not in ("rustc", CURRENT, NEW) or entry.missing not in (ACCEPT, REJECT) \
                or not entry.reason.strip():
            raise ValueError(f"{entry.where}: names no checker, kind or reason")
    return entries


def check_kinds(results: list[Result], checkers: list[str], complete: bool) -> list[str]:
    """The failures of the rule that everything needs both kinds."""
    reviewed = {(e.where, e.missing, e.checker): e for e in load_one_sided(ONE_SIDED)}
    failures, used = [], set()
    for checker in ("rustc", *checkers):
        for where, kind in one_sided(results, checker):
            if (where, kind, checker) in reviewed:
                used.add((where, kind, checker))
                continue
            what = "rustc" if checker == "rustc" else f"{checker} and rustc both"
            failures.append(f"one-sided: {where}: no program that {what} {kind}")
    if waits := Counter(entry.open for key, entry in reviewed.items() if entry.open and key in used):
        print(f"open work: {waits.total()} places have only one kind of program that the new checker judges as rustc does: "
              + ", ".join(f"{number} {what}" for what, number in waits.most_common()))
    if complete:
        failures += [f"stale one-sided entry: {where} ({checker}, {kind})"
                     for where, kind, checker in reviewed
                     if checker in ("rustc", *checkers) and (where, kind, checker) not in used]
    return failures


# Pairs where only the program with inheritance, or only the one without, is an internal
# error, with the issue about it.
CRASHES_IN_ONE_FORM = {
    (checker, key): issue for checker in (CURRENT, NEW) for key, issue in {
        "field/nested/virtual_store.local_through_interface/if/write_after_use/whole": 1383,
    }.items()}


def flat_differences(results: list[Result]) -> list[str]:
    """Programs that inheritance or a virtual call makes a checker judge differently.

    An internal error of only one form is a difference too, unless an issue is listed for it.
    The form without inheritance is judged against rustc as well: where the other form gets
    no verdict, nothing else would show that it is accepted wrongly.
    """
    failures = []
    for result in results:
        for checker, verdict, flat in ((CURRENT, result.gti, result.flat),
                                       (NEW, result.new, result.new_flat)):
            if not (verdict and flat):
                continue
            if flat.kind.startswith(ACCEPT) and result.rust.kind == REJECT \
                    and not verdict.kind.startswith(ACCEPT):
                failures.append(f"inheritance: {checker} accepts the program without it, which "
                                f"rustc rejects: {result.key}")
            kinds = {verdict.kind, flat.kind}
            issue = CRASHES_IN_ONE_FORM.get((checker, result.key))
            crash = not kinds.isdisjoint(BROKEN) and len(kinds) == 2
            if kinds == {ACCEPT, REJECT} or crash and not issue:
                failures.append(f"inheritance: {checker} says {verdict.kind}, and {flat.kind} "
                                f"without it: {result.key}")
            elif issue and not crash:
                failures.append(f"inheritance: no crash of {checker} in only one form, but "
                                f"#{issue} is listed: {result.key}")
    return failures


def unsafe_blocks(results: list[Result], checker: str) -> tuple[str, list[str]]:
    """How many verdicts an unrelated `unsafe` block left alone, and the keys of the others."""
    pairs = [(r.key, r.gti, r.beside) if checker == CURRENT else (r.key, r.new, r.new_beside)
             for r in results if r.beside]
    both = [(key, a.kind == b.kind) for key, a, b in pairs if {a.kind, b.kind} <= {ACCEPT, REJECT}]
    changed = [key for key, same in both if not same]
    return (f"{len(both) - len(changed)} of {len(both)} judged, "
            f"{len(pairs) - len(both)} not judged"), changed


def unjudged(results: list[Result]) -> list[str]:
    """Lines that say why the new checker did not judge programs, by rustc's verdict."""
    counts: dict[str, Counter[str]] = defaultdict(Counter)
    for result in results:
        verdict = result.new
        if verdict and result.rust.kind in (ACCEPT, REJECT) and verdict.kind not in (ACCEPT, REJECT):
            reason = INCOMPLETE if verdict.message == INCOMPLETE else verdict.kind
            counts[reason][result.rust.kind] += 1
    return [f"  {reason}: {number[REJECT]} that rustc rejects, {number[ACCEPT]} that it accepts"
            for reason, number in sorted(counts.items())]


def rejections_by_rule(results: list[Result], checker: str) -> str:
    """How many programs that rustc accepts are rejected, and how many of them a decided rule of GTI accepts.

    No rule asks for any of these rejections. All of them are wrong."""
    named: Counter[str] = Counter()
    others = 0
    for result in results:
        if result.judged(checker)[1] == STRICT:
            route = find_route(parse_key(result.key).route)
            if route and route.difference:
                named[route.difference] += 1
            else:
                others += 1
    return "; ".join([str(others), *(f"and {count} against GTI's own rule `{name}`"
                                     for name, count in sorted(named.items()))])


def named_differences(results: list[Result]) -> tuple[list[str], list[str]]:
    """Lines that count the decided differences between the languages, and failures.

    A program differs when rustc accepts what the rule means and rejects the same words. Were
    it the other way round, the Rust text would not mean what the rule says, unless GTI's rule
    is the stricter one.
    """
    routes: dict[tuple[str, str], list[Result]] = {}
    for result in results:
        if result.direct:
            route = find_route(parse_key(result.key).route)
            routes.setdefault((route.difference, parse_key(result.key).route), []).append(result)
    lines, failures = [], []
    for (name, route), group in routes.items():
        stricter = name in STRICTER_THAN_RUST
        differ = [r for r in group if (r.rust.kind, r.direct.kind) == ((REJECT, ACCEPT) if stricter else (ACCEPT, REJECT))]
        codes = sorted({code for r in differ for code in r.direct.codes})
        counts = ", ".join(f"{checker} accepts {sum(r.judged(checker)[0].kind == ACCEPT for r in differ)}"
                           for checker in (CURRENT, NEW) if checker == CURRENT or group[0].new)
        what = "refused in GTI, accepted by rustc" if stricter else " ".join(codes)
        lines.append(f"  {name}: {route}: {len(differ)} of {len(group)}, {what}; {counts}")
        if (stricter or any(r.rust.kind == ACCEPT for r in group)) and not differ:
            failures.append(f"no difference: rustc accepts the same words too: {route}")
        failures += [f"the Rust text is not what the rule means: {r.key}" for r in group
                     if (r.rust.kind, r.direct.kind) not in
                     (((REJECT, ACCEPT),) if stricter else ((ACCEPT, REJECT), (ACCEPT, ACCEPT), (REJECT, REJECT)))]
    return lines, failures


def check_undetected(results: list[Result], complete: bool, all_ran: bool = False) -> list[str]:
    """Failures of the rule that whatever the memory check misses has a written reason.

    An entry covers the `routes` that it names with one of its `events`. A name may be
    a glob for routes that the reason is equally true for. Every name has to be needed,
    which for a route of the first set shows only if all its cases ran.
    """
    entries = json.loads(UNDETECTED.read_text(encoding="utf-8"))
    if any(not entry["reason"].strip() for entry in entries):
        raise ValueError("an undetected shape needs a reason")
    missed = [r for r in results if r.twin and r.twin.kind != NOT_RUN and not wrong(r.twin)]
    failures, used = [], set()
    for result in missed:
        event = parse_key(result.key).event
        found = next(((index, name) for index, e in enumerate(entries) if event in e["events"]
                      for name in e["routes"] if fnmatchcase(parse_key(result.key).route, name)),
                     None)
        used.add(found)
        if found is None:
            failures.append(f"the memory check misses {result.key} and nothing says why")
    if complete:
        failures += [f"stale undetected entry: {name} ({', '.join(entry['events'])})"
                     for index, entry in enumerate(entries) for name in entry["routes"]
                     if (index, name) not in used and (all_ran or name not in ROUTES)]
    return failures


def check_exits(results: list[Result], complete: bool) -> list[str]:
    """Failures of the rule that a listed exit is needed, and that rustc's program gives another."""
    return [f"stale listed exit: {one['match']}" for one in listed_exits()
            if complete and not any(fnmatchcase(r.key, one["match"]) and r.memory and r.memory.kind != NOT_RUN
                                    and r.rust.status != one["status"] for r in results)]


def acceptances(results: list[Result], checker: str) -> str:
    """How many programs that rustc rejects a checker accepts, and of how many it judged."""
    verdicts = [r.judged(checker)[0].kind for r in results if r.rust.kind == REJECT]
    judged = [kind for kind in verdicts if kind in (ACCEPT, REJECT, UNCONFIRMED_ACCEPT)]
    back = f", {verdicts.count(TAKEN_BACK)} accepted and TAKEN BACK" if TAKEN_BACK in verdicts else ""
    if verdicts and not judged:
        return f"JUDGED NONE of {len(verdicts)}" + back
    accepted = sum(kind.startswith(ACCEPT) for kind in judged)
    return f"{accepted} of {len(judged)} judged" + (
        f", {len(verdicts) - len(judged)} not judged" if len(judged) < len(verdicts) else "") + back


def found_now(result: Result) -> str:
    """What must not wait for the end of a long run, or ""."""
    found = [f"{checker} accepts it and rustc does not" for checker, kind in
             ((CURRENT, result.outcome), (NEW, result.new_outcome)) if kind in (UNSOUND, RELATION)]
    if result.accepted_wrong:
        found.append(f"{NEW} accepts `{'`, `'.join(result.accepted_wrong)}` in a program that it does not judge, "
                     "and rustc's error is there")
    if ambiguous := result.blamed_as(AMBIGUOUS):
        found.append(f"rustc's error is in `{'`, `'.join(ambiguous)}`, and {NEW} accepts a function of that name "
                     "in another class")
    found += crashes(result)
    if result.new_outcome == UNCHECKED:
        found.append(UNCHECKED)
    if result.new_outcome == TAKEN_BACK and result.rust.kind == REJECT:
        found.append(f"{NEW} accepts it but for today's error, and rustc does not")
    for checker in (CURRENT, NEW) if result.new else (CURRENT,):
        if result.beside and unsafe_blocks([result], checker)[1]:
            found.append(f"an unrelated unsafe block changes the verdict of {checker}")
    if result.second_fault:
        found.append(f"two faults: {result.second_fault}")
    return "; ".join(found)


def crashes(result: Result) -> list[str]:
    """What fails every run: a killed compiler, and what only the new checker causes: an internal
    error, or a compilation over the limit of time or memory."""
    return [f"crash of {checker} ({result.judged(checker)[0].message})" for checker in
            ((CURRENT, NEW) if result.new else (CURRENT,)) if result.judged(checker)[1] == CRASHED] + (
        [f"an internal error {'of' if result.new.enforced else 'only with'} {NEW}: {result.new.message[:110]}"]
        if result.new_outcome == CRASH and (result.new.enforced or result.outcome != CRASH) else []) + (
        [f"over the limit of time or memory only with {NEW}"]
        if result.new_outcome == OVER_LIMIT != result.outcome else [])


def unproven(results: list[Result]) -> dict[str, set[str]]:
    """The shapes with programs of a kind, of which the new checker judges none as rustc does.

    A rejection in another function than rustc's shows nothing about the fault.
    """
    present: dict[str, set[str]] = {REJECT: set(), ACCEPT: set()}
    proven: dict[str, set[str]] = {REJECT: set(), ACCEPT: set()}
    for result in results:
        if result.new and result.rust.kind in present:
            shape = shape_of(parse_key(result.key))
            present[result.rust.kind].add(shape)
            if result.new.kind == result.rust.kind and not result.rejected_elsewhere:
                proven[result.rust.kind].add(shape)
    return {kind: present[kind] - proven[kind] for kind in present}


def check_proof(results: list[Result]) -> list[str]:
    """Failures of the rule that a shape without proof is listed with what has to come first."""
    listed = json.loads(WITHOUT_PROOF.read_text(encoding="utf-8"))
    failures = []
    for kind, name, what in ((REJECT, "no_wrong_pair_rejected", "rejects no wrong pair at the place of its fault"),
                             (ACCEPT, "no_right_pair_accepted", "accepts no right pair")):
        if any(not entry["first"] for entry in listed[name]):
            raise ValueError("a shape without proof needs what has to come first")
        known, now = {entry["shape"] for entry in listed[name]}, unproven(results)[kind]
        failures += [f"without proof: {NEW} {what}: {shape}" for shape in sorted(now - known)]
        failures += [f"stale entry without proof: {name}: {shape}" for shape in sorted(known - now)]
    return failures


class Progress:
    """Writes each result when it is there: to `<json>l`, and what is wrong to the output."""

    def __init__(self, count: int, json_file: str | None):
        self.count, self.done, self.lock = count, 0, threading.Lock()
        self.file = Path(json_file + "l") if json_file else None
        if self.file:
            self.file.write_text("", encoding="utf-8")

    def __call__(self, result: Result) -> Result:
        with self.lock:
            self.done += 1
            if self.file:
                with self.file.open("a", encoding="utf-8") as lines:
                    print(json.dumps(asdict(result)), file=lines)
            if found := found_now(result):
                print(f"found: {result.key}: {found}", flush=True)
            if self.done % 100 == 0:
                print(f"{self.done} of {self.count} pairs done", flush=True)
        return result


def table(results: list[Result], checker: str) -> None:
    by_shape: dict[str, list[Result]] = defaultdict(list)
    for result in results:
        by_shape[shape_of(parse_key(result.key))].append(result)
    print(f"\n{checker}:\n  {'':<24}{'both':>7}{'both':>8}" + "".join(
        f"{name.split()[0]:>12}" for name in OUTCOMES[1:]) + "  wrong programs accepted")
    print(f"  {'shape':<24}{'accept':>7}{'reject':>8}")
    for shape, approximate in shapes().items():
        members = by_shape.get(shape, [])
        if not members:
            continue
        counts = Counter(m.judged(checker)[1] for m in members)
        agreed = Counter(m.rust.kind for m in members if m.judged(checker)[1] == AGREE)
        print(f"  {shape + (' ~' if approximate else ''):<24}{agreed[ACCEPT]:>7}"
              f"{agreed[REJECT]:>8}" + "".join(f"{counts[name]:>12}" for name in OUTCOMES[1:])
              + f"  {acceptances(members, checker)}")
    if any(shapes()[shape] for shape in by_shape):
        print("  ~ the Rust program has another structure; agreement there proves nothing")


def memory_table(results: list[Result]) -> None:
    print("\nmemory check:\n"
          "  accepted programs that ran, those that were wrong, and those not run; then the twins\n"
          "  with raw pointers of rejected programs: caught, not run, and the missed by event")
    print(f"  {'shape':<24}{'ran':>5}{'wrong':>7}{'not run':>9}{'caught':>12}{'not run':>9}  missed")
    for shape in shapes():
        members = [r for r in results if shape_of(parse_key(r.key)) == shape]
        ran = [r.memory for r in members if r.memory and r.memory.kind != NOT_RUN]
        skipped = sum(r.memory is not None and r.memory.kind == NOT_RUN for r in members)
        twins = [r for r in members if r.twin]
        built = [r for r in twins if r.twin.kind != NOT_RUN]
        if not ran and not twins and not skipped:
            continue
        caught = sum(wrong(r.twin) for r in built)
        missed = Counter(parse_key(r.key).event for r in built if not wrong(r.twin))
        print(f"  {shape:<24}{len(ran):>5}{sum(map(wrong, ran)):>7}{skipped:>9}"
              f"{f'{caught} of {len(built)}' if built else 'unknown':>12}{len(twins) - len(built):>9}"
              f"  {', '.join(f'{event} {count}' for event, count in missed.most_common())}"
              + ("" if caught else "  CANNOT SEE THIS SHAPE"))
    partly = sum(bool(r.memory and r.memory.detail and r.memory.kind == CLEAN) for r in results)
    if partly:
        print(f"  {partly} accepted programs ran without watching every variable")


def find_clang(args: argparse.Namespace) -> str | None:
    """clang of the LLVM that `gti` was built with; another one may not read its IR."""
    if args.clang:
        return shutil.which(args.clang)
    cache = Path(args.compiler).resolve().parent / "CMakeCache.txt"
    if cache.exists() and (found := re.search(r"^LLVM_DIR:\w+=(.*)$",
                                               cache.read_text(encoding="utf-8"), re.M)):
        return shutil.which(str(Path(found[1]).parents[2] / "bin" / "clang"))
    return None


def audit_classes(record: dict, reviewed: bool = False) -> list[str]:
    """Disposition tags for completed comparison evidence; never a gate qualification."""
    tags = []
    for side in ("gti", "new", "rust"):
        kind = (record.get(side) or {}).get("kind", "missing")
        if kind not in (ACCEPT, REJECT):
            tags.append(f"{side}:{kind}")
    if record.get("approximate"):
        tags.append("structural_approximation_requires_audit")
    if record.get("elsewhere") or record.get("agreed_place") or record.get("not_compared"):
        tags.append("rejection_placement_requires_exact_review")
    if record.get("accepted_wrong"):
        tags.append("accepted_wrong_body")
    candidate, reference = (record.get("new") or {}).get("kind"), record.get("rust", {}).get("kind")
    if candidate in (ACCEPT, REJECT) and reference in (ACCEPT, REJECT) and candidate != reference and not reviewed:
        tags.append("candidate_rust_disagreement_requires_review")
    previous = record.get("gti", {}).get("kind")
    if previous in (ACCEPT, REJECT) and candidate in (ACCEPT, REJECT) and previous != candidate:
        tags.append("old_new_difference_requires_audit")
    tags.extend(borrow_replay.rejection_problems(record))
    tags.extend(borrow_replay.execution_problems(record))
    return sorted(set(tags)) or ["completed_exact_comparison"]


def comparison_record(result: Result) -> dict:
    return asdict(result) | {"elsewhere": result.rejected_elsewhere, "accepted_wrong": result.accepted_wrong,
                            "agreed_place": result.agreed_place, "not_compared": result.not_compared}


def record_rust(args: argparse.Namespace) -> int:
    """Writes what rustc says of every selected program, for a run on a machine without it."""
    rustc = shutil.which(args.rustc)
    if rustc is None:
        print(f"{args.rustc} not found", file=sys.stderr)
        return 2
    version = invoke([rustc, "--version"], ROOT)[1].strip()
    file = Path(args.file)
    verdicts: dict[str, Verdict] = {}
    if file.exists():
        known, verdicts = load_rust(file)
        if known != version:
            raise ValueError(f"{file} is from {known}, not {version}")
    before = len(verdicts)

    selected = [c for c in cases() if any(fnmatchcase(c.key, only) for only in args.only)]
    with tempfile.TemporaryDirectory(prefix="gti-rust-") as temporary:
        tools = Tools("", rustc, Path(temporary), asked=verdicts)
        with ThreadPoolExecutor(args.jobs) as pool:
            list(pool.map(lambda case: judge_rust_side(case, tools), selected))
    file.write_text(json.dumps({"rustc": version, "verdicts": {
        key: asdict(verdict) for key, verdict in sorted(verdicts.items())}}) + "\n",
        encoding="utf-8")
    print(f"{len(selected)} pairs, {len(verdicts)} programs, {len(verdicts) - before} new; {version}")
    return 0


def load_rust(file: Path) -> tuple[str, dict[str, Verdict]]:
    stored = json.loads(file.read_text(encoding="utf-8"))
    return stored["rustc"], {key: Verdict(**verdict) for key, verdict in stored["verdicts"].items()}


def run(args: argparse.Namespace) -> int:
    if getattr(args, "enforce", False) and not args.new:
        print("--enforce is about the compiler that --new names", file=sys.stderr)
        return 2
    version, recorded = load_rust(Path(args.rust_verdicts)) if args.rust_verdicts else ("", None)
    rustc = "recorded" if args.rust_verdicts else shutil.which(args.rustc)
    if rustc is None:
        print(f"{args.rustc} not found; this comparison needs rustc", file=sys.stderr)
        return 2
    compiler = str(Path(args.compiler).resolve())
    execution = getattr(args, "execute_accepted", False)
    reviews = borrow_replay.load_reviews(getattr(args, "replay_reviews", None))
    def provenance() -> dict:
        if execution and args.new and args.library and args.new_library and args.rust_verdicts:
            return borrow_replay.inputs(compiler, args.new, args.library, args.new_library, args.rust_verdicts)
        return {}
    context = provenance()
    if reviews and not context:
        raise ValueError("replay reviews require both compilers, libraries, recorded Rust verdicts and execution")
    clang = find_clang(args) if args.memory != "none" else None
    if clang is None and args.memory != "none":
        print("no clang of the LLVM that built the compiler; give --clang, or --memory none",
              file=sys.stderr)
        return 2
    selected = [case for case in cases()
                if any(fnmatchcase(case.key, pattern) for pattern in args.only)]
    if getattr(args, "keys", None):
        keys = set(Path(args.keys).read_text(encoding="utf-8").split())
        if unknown := keys - {case.key for case in selected}:
            print(f"no such pair, or `--only` leaves it out: {min(unknown)}", file=sys.stderr)
            return 2
        selected = [case for case in selected if case.key in keys]
    if args.sample:
        chosen = sample(selected)
        selected = [case for case in selected if case in chosen]
    if not selected:
        print("no case matches", file=sys.stderr)
        return 2
    first = args.first or []
    selected.sort(key=lambda case: next((n for n, pattern in enumerate(first)
                                         if fnmatchcase(case.key, pattern)), len(first)))
    if getattr(args, "wrong_first", False):
        if recorded is None:
            raise ValueError("--wrong-first needs --rust-verdicts")
        selected.sort(key=lambda case: recorded[digest(render(case).rust)].kind != REJECT)
    keep = Path(args.keep).resolve() if args.keep else None
    if keep:
        keep.mkdir(parents=True, exist_ok=True)
    checkers = [CURRENT, *([NEW] if args.new else [])]
    with tempfile.TemporaryDirectory(prefix="gti-rust-") as temporary:
        work = keep or Path(temporary)
        tools = Tools(compiler, rustc, work, str(Path(args.new).resolve()) if args.new else "",
                      MemoryCheck(compiler, clang, work, invoke_with(compiler)) if clang else None, recorded)
        tools.execute_accepted = getattr(args, "execute_accepted", False)
        tools.library, tools.new_library = getattr(args, "library", "") or "", getattr(args, "new_library", "") or ""
        tools.enforce = getattr(args, "enforce", False)
        if tools.enforce and clang:
            tools.memory_enforced = MemoryCheck(tools.new, clang, work, invoke_with(tools.new, tools.enforcing))
        checked = set(selected) if args.memory == "all" else sample(selected)
        listed = load_reviewed(REVIEWED) if REVIEWED.exists() else []
        over = expired(listed, tools)
        unwritten = json.loads(NOT_GENERATED.read_text(encoding="utf-8"))
        open_forms = opened(unwritten, [*(tools.enforcing if tools.enforce else []), tools.new or compiler], work) if args.only == ["*"] and not getattr(args, "keys", None) else []
        with ThreadPoolExecutor(args.jobs) as pool:
            progress = Progress(len(selected), args.json)
            results = list(pool.map(lambda c: progress(compare(c, tools, c in checked)), selected))

    entries = [entry for entry in listed if entry not in over]
    differences = [r for r in results if r.outcome in (UNSOUND, RELATION, STRICT, CRASH, CRASHED, OVER_LIMIT)]
    explained = {id(r): explain(r, entries) for r in differences}
    unexplained = [r for r in differences if explained[id(r)] is None]
    counts = Counter(r.outcome for r in results)
    print(f"{len(results)} pairs; {version or invoke([rustc, '--version'], ROOT)[1].strip()}")
    if args.new and args.only == ["*"] and not getattr(args, "keys", None):
        print("  " + pairs_since(judged_by_shape(results), json.loads(JUDGED.read_text(encoding="utf-8"))))
    print(f"  {'':<14}" + "".join(f"{checker:>18}" for checker in checkers))
    for name in OUTCOMES:
        print(f"  {name:<14}" + "".join(
            f"{sum(r.judged(checker)[1] == name for r in results):>18}" for checker in checkers))
    for checker in checkers:
        judged = [r for r in results if r.rust.kind in (ACCEPT, REJECT)
                  and r.judged(checker)[0].kind in (ACCEPT, REJECT)]
        agreed = sum(r.judged(checker)[1] in (AGREE, NO_RELATION) for r in judged)
        print(f"  the verdict of rustc from {checker}: {agreed} of {len(judged)} judged, "
              f"{len(results) - len(judged)} not judged")
        print(f"  programs rustc rejects that {checker} accepts: {acceptances(results, checker)}")
        print(f"  programs rustc accepts that {checker} rejects: "
              f"{rejections_by_rule(results, checker)}")
    if args.only == ["*"] and not getattr(args, "keys", None):
        print_not_generated(unwritten)
    for checker in checkers:
        pairs = [(r.gti, r.flat) if checker == CURRENT else (r.new, r.new_flat)
                 for r in results if r.flat]
        both = sum({a.kind, b.kind} <= {ACCEPT, REJECT} for a, b in pairs)
        same = sum(a.kind == b.kind for a, b in pairs if {a.kind, b.kind} <= {ACCEPT, REJECT})
        if pairs:
            without = [replace(r, gti=r.flat, new=r.new_flat) for r in results if r.flat]
            print(f"  programs rustc rejects that {checker} accepts without inheritance: "
                  f"{acceptances(without, checker)}")
            print(f"  the same verdict without inheritance from {checker}: {same} of {both}"
                  f" judged, {len(pairs) - both} not judged")
    unsafe_failures = []
    for checker in checkers:
        if any(r.beside for r in results):
            line, changed = unsafe_blocks(results, checker)
            print(f"  the same verdict beside an unrelated unsafe block from {checker}: {line}")
            told = [f"an unrelated unsafe block changes the verdict of {checker}: {key}"
                    for key in changed]
            if checker == checkers[-1]:  # beside a new checker, today's only gets a list
                unsafe_failures = told
            elif told:
                print("    " + "\n    ".join(told))
    proven = sum(r.misbehaves for r in results)
    print(f"  {proven} accepted programs misbehave when they run")
    for checker in checkers:
        table(results, checker)
    if clang:
        memory_table(results)
        print(f"  {len(checked)} of {len(selected)} cases are in the sample")
        for r in results:
            if wrong(r.memory):
                print(f"  {r.memory.kind} ({r.memory.detail}): {r.key}")
    known = Counter((r.outcome, e.issue, e.reason) for r in differences
                    if (e := explained[id(r)]) is not None)
    if args.new:
        print(analyses(results))
        silent = Counter(cause.split()[0] for causes in without_verdict(results).values() for cause, keys in causes.items() for _ in keys)
        print(f"  OPEN, not passes: {silent['nothing']} wrong pairs without any verdict, {silent['unsupported']} unsupported")
        print(f"\nwhy {NEW} did not judge:")
        print("\n".join(unjudged(results)))
        beside = Counter((r.rust.kind, r.new.beside_error) for r in results if r.new.beside_error)
        if beside:
            print(f"\nNOT VERDICTS: {NEW} on MIR beside an internal error of today's compiler:")
            for (rust, said), count in sorted(beside.items()):
                print(f"  {count:>5}  rustc {rust}, {NEW} {said}")
        behind = Counter((r.rust.kind, r.new.behind_refusal) for r in results if r.new.behind_refusal)
        if behind:
            print(f"\nNOT VERDICTS: {NEW} on the MIR of programs that today's checker refuses first:")
            for (rust, said), count in sorted(behind.items()):
                print(f"  {count:>5}  rustc {rust}, {NEW} {said}")
    named, wrongly_named = named_differences(results)
    if named:
        print("\ndecided differences, valid in GTI and refused by rustc in the same words unless a line says otherwise:")
        print("\n".join(named))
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
        failed = sum(m.misbehaves for m in members)
        print(f"\n{kind}: {route} / {event}: {len(members)} pairs"
              + (f", {failed} misbehave" if failed else ""))
        print("   holders: " + ", ".join(f"{k} {v}" for k, v in sorted(holders.items())))
        first = members[0]
        print(f"   {first.key}\n   GTI  {' '.join(first.gti.codes) or 'accepts'} "
              f"{first.gti.message[:110]}\n   Rust {' '.join(first.rust.codes) or 'accepts'} "
              f"{first.rust.message[:110]}")
    if counts[INVALID]:
        reasons = Counter((r.gti.message if r.gti.kind == OTHER else "rust: " + r.rust.message)[:100]
                          for r in results if r.outcome == INVALID)
        print("\nnot compared:")
        for reason, count in reasons.most_common():
            example = next(r.key for r in results if r.outcome == INVALID and reason in
                          (r.gti.message[:100], ("rust: " + r.rust.message)[:100]))
            print(f"  {count:>5}  {reason}\n         {example}")
    if omitted := left_out(results, checkers):
        print("\nleft out of a check, or excused by a list:")
        print("\n".join(omitted))
    for how, meaning in ((AMBIGUOUS, f"{NEW} accepts a function of that name in another class"),
                         (NO_BODY, "no function of the GTI program has that name, so nothing compares it")):
        if unknown := [r for r in results if r.blamed_as(how)]:
            print(f"\n{len(unknown)} wrong pairs whose blamed function is {how}: {meaning}")
            for r in unknown:
                print(f"  {r.key}: {', '.join(r.blamed_as(how))}")
    for checker in checkers:
        if slow := [r.key for r in results if r.judged(checker)[1] == OVER_LIMIT]:
            print(f"\n{len(slow)} programs over the limit of time or memory with {checker}:")
            print("\n".join(f"  {key}" for key in slow))
    if agreed := Counter(r.agreed_place["match"] for r in results if r.agreed_place):
        print(f"\n{agreed.total()} wrong pairs that {NEW} rejects in another function than rustc, where GTI's rule has the error:")
        for match, count in agreed.items():
            entry = next(one for one in agreed_places() if one["match"] == match)
            print(f"  {count:>5}  {match}: {entry['reason']}" + (f"\n         OPEN: {entry['open']}" if "open" in entry else ""))
    if elsewhere := [r for r in results if r.rejected_elsewhere]:
        print(f"\n{len(elsewhere)} wrong pairs that {NEW} rejects in another function than rustc, which proves nothing:")
        for r in elsewhere:
            print(f"  {r.key}: {', '.join(r.new.functions)}, not {', '.join(r.rust.functions)}")
    print(f"\n{len(differences)} differences, {len(unexplained)} unexplained")
    complete = args.only == ["*"] and not getattr(args, "keys", None)
    # A selection of cases may lack a kind that the shape has, and so may a sample of the
    # first set.
    whole = [r for r in results if not args.sample or shape_of(parse_key(r.key)) != FIRST_SET]
    kinds = check_kinds(whole, checkers, complete) if complete or args.kinds else []
    if clang:
        kinds += check_undetected(results, complete, args.memory == "all" and not args.sample)
        kinds += check_exits(results, complete and not args.sample)
    kinds += [f"the repair is in the compiler, so remove the reviewed entry {entry.match} (#{entry.issue}): "
              "what it excused must be rejected now" for entry in over]
    # The reviewed list is about today's checker. The new one may accept none of these, but
    # for an entry that says so and ends by itself.
    approved = set()
    if getattr(args, "decisions", None):
        from debug.borrow_gate import load_decisions, decision_matches
        decisions = load_decisions(Path(args.decisions))
        for result in results:
            decision = decisions.get(result.key)
            if not decision:
                continue
            program = render(parse_key(result.key))
            actual = asdict(result) | {"elsewhere": result.rejected_elsewhere, "accepted_wrong": result.accepted_wrong}
            if decision_matches(actual, decision, program.gti, program.rust):
                approved.add(result.key)
            else:
                kinds.append(f"reviewed decision does not match completed comparison: {result.key}")
    kinds += [f"{r.new_outcome} {NEW} accepts {r.key}" for r in results
              if r.new_outcome in (UNSOUND, RELATION) and not excused(r, entries) and r.key not in approved]
    if named_excuses := [r.key for r in results if excused(r, entries)]:
        print(f"\n{len(named_excuses)} wrong pairs that {NEW} accepts for a reviewed reason that ends by itself:")
        print("\n".join(f"  {key}" for key in named_excuses))
    # The program is not accepted only because another body is not judged yet.
    kinds += [f"{NEW} accepts the wrong `{'`, `'.join(r.accepted_wrong)}` in a program that it does not judge: {r.key}"
              for r in results if r.accepted_wrong]
    kinds += [f"ambiguous, one of the functions `{'`, `'.join(r.blamed_as(AMBIGUOUS))}` is accepted: {r.key}"
              for r in results if r.blamed_as(AMBIGUOUS)]
    kinds += [f"{found}: {r.key}" for r in results for found in crashes(r)]
    kinds += not_gti(results, entries) + not_counted(results) + open_forms
    if args.new and complete and not args.sample:
        kinds += [f"stale entry of an agreed place: {one['match']}" for one in agreed_places()
                  if not any(r.agreed_place is one for r in results)]
        kinds += check_proof(results) + check_judged(results, json.loads(JUDGED.read_text(encoding="utf-8")))
    kinds += [f"record rustc's verdict again, it does not name the function with the error: {r.key}"
              for r in results if r.new and r.new.accepted and FUNCTION in r.rust.blamed and not r.rust.functions]
    kinds += [f"{NEW} accepts it but for today's error, and rustc does not: {r.key}"
              for r in results if r.new_outcome == TAKEN_BACK and r.rust.kind == REJECT]
    kinds += [f"required: {NEW} says {r.new.kind} and rustc {r.rust.kind}: {r.key}"
              for r in results if r.new and r.new.kind != r.rust.kind
              and find_route(parse_key(r.key).route).required
              and not (r.key in approved and decisions[r.key].get("compatibility_review", "").strip())]
    kinds += [f"the enforced verdict of {NEW}, {r.new.kind}, contradicts its report: {r.key}: {r.new.contradiction}"
              for r in results if r.new and r.new.contradiction]
    kinds += [f"{UNCHECKED}: {r.key}" for r in results if r.new_outcome == UNCHECKED]
    # A checker that sees only one of two faults would still be right about the program.
    kinds += [f"two faults: {r.second_fault}: {r.key}" for r in results if r.second_fault]
    kinds += flat_differences(results) + wrongly_named + unsafe_failures
    kinds += [f"the Rust program lacks a relation: {r.key}" for r in results
              if r.rust.relation and not find_route(parse_key(r.key).route).unrelated
              and shape_of(parse_key(r.key)) not in LACKS_RELATION]
    records = []
    if context and context != provenance():
        kinds.append("replay inputs changed while comparing")
    for result in results:
        record = comparison_record(result)
        tags = audit_classes(record, result.key in approved)
        record["audit_classes"] = tags
        if execution:
            audit = borrow_replay.assess(record, context, tags, reviews.get(result.key))
            record["replay"] = audit
            kinds += [f"audit unresolved {tag}: {result.key}" for tag in audit["unresolved"]]
        records.append(record)
    if reviews and complete and not args.sample:
        kinds += [f"stale replay review: {key}" for key in sorted(reviews.keys() - {r.key for r in results})]
    if args.json:
        Path(args.json).write_text(json.dumps(records, indent=1) + "\n", encoding="utf-8")
    if getattr(args, "problems", None):
        Path(args.problems).write_text(json.dumps(kinds) + "\n", encoding="utf-8")
    if kinds:
        print("\n".join(kinds))
    if args.check is None:
        return 1 if kinds else 0
    failing = [r for r in unexplained if args.check == "all"
               or r.outcome in (UNSOUND, RELATION)]
    print(f"{len(failing)} of them fail --check {args.check}")
    # Only a full run can tell that an entry has become unnecessary.
    stale = [e for e in entries
             if not e.used and (args.check == "all" or e.outcome in (UNSOUND, RELATION))
             ] if complete and not args.sample else []
    for entry in stale:
        print(f"stale reviewed entry: {entry.match} ({entry.outcome})")
    return 1 if failing or stale or kinds else 0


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
    runner.add_argument("--rust-verdicts", metavar="FILE",
                        help="use the verdicts that `rustc FILE` wrote instead of rustc")
    runner.add_argument("--execute-accepted", action="store_true", help="build and run every exactly accepted case at O0 and O3")
    runner.add_argument("--replay-reviews", type=Path, help="reviewed source-specific explanations and exit oracles")
    runner.add_argument("--library", help="previous compiler standard library")
    runner.add_argument("--new-library", help="candidate standard library")
    runner.add_argument("--new", help="a gti with RFC 0021's checker; it is reported separately")
    runner.add_argument("--enforce", action="store_true",
                        help="take the verdict of --new from the mode in which its checker decides alone")
    runner.add_argument("--memory", choices=("sample", "all", "none"), default="sample",
                        help="which accepted programs run under AddressSanitizer")
    runner.add_argument("--clang", help="clang for the memory check")
    runner.add_argument("--only", action="append", help="glob over case keys; repeatable")
    runner.add_argument("--keys", metavar="FILE", help="only the pairs whose keys this file lists")
    runner.add_argument("--first", action="append",
                        help="glob over case keys to run before the others; repeatable, in order")
    runner.add_argument("--wrong-first", action="store_true",
                        help="run what rustc rejects before the others, by --rust-verdicts")
    runner.add_argument("--sample", action="store_true",
                        help="of the first set only the cases that cover each pair of choices")
    runner.add_argument("--kinds", action="store_true",
                        help="check for both kinds although --only leaves cases out")
    runner.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 2))
    runner.add_argument("--keep", help="write the programs to this directory")
    runner.add_argument("--json", help="write every result to this file")
    runner.add_argument("--decisions", type=Path, help="exact reviewed language decisions; never excuses process failures")
    runner.add_argument("--problems", metavar="FILE", help="write what fails the run to this file")
    runner.add_argument("--all", action="store_true", help="also list explained differences")
    runner.add_argument("--check", choices=("unsound", "all"),
                        help="fail on an unexplained difference of this kind, or a stale entry")
    runner.set_defaults(handler=run)
    recorder = commands.add_parser("rustc", help="write rustc's verdicts for a run elsewhere")
    recorder.add_argument("file", help="it is extended if it exists")
    recorder.add_argument("--rustc", default="rustc")
    recorder.add_argument("--only", action="append")
    recorder.add_argument("--jobs", type=int, default=3)
    recorder.set_defaults(handler=record_rust)
    viewer = commands.add_parser("show", help="print one pair")
    viewer.add_argument("key")
    viewer.set_defaults(handler=show)
    args = parser.parse_args()
    if args.command != "show" and not args.only:
        args.only = ["*"]
    return args.handler(args)


if __name__ == "__main__":
    raise SystemExit(main())
