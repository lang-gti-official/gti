"""Reads the report of RFC 0021's borrow checker while it runs beside today's.

With `GTI_REGION_CHECK=all` in its environment, `gti` prints a summary, a line for
every body it checked, one for every rejection and a total. Only a complete report counts. Anything less
raises `NotJudged`, and no caller may use the outcome of the compilation instead:
that is the verdict of the other checker.
"""

from __future__ import annotations

from dataclasses import dataclass, field, replace
import os
import re
import hashlib
from pathlib import Path

ENVIRONMENT = "GTI_REGION_CHECK=all"
# The reports stand beside the earlier checker, which has to be asked for. Every script that
# reads them gets it for the compilers that it starts. One that measures the lifetime check
# itself names `GTI_NATIVE_BORROW_CHECK=1` for them.
os.environ.setdefault("GTI_NATIVE_BORROW_CHECK", "0")
VERDICTS = ("accepted", "rejected", "unsupported")
SUMMARY = "region-check summary:"
TOTAL = "region-check total:"
BODY = re.compile(r"region-check body (.*) \[(\d+ \d+)\]: (\w+) \S+=\S+( \S+=\S+)*")
REJECTION = "region-check reject:"
REASON = re.compile(r"region-check unsupported: (.*): \d+ bodies")
# Today's checker can leave the MIR of a body that it refuses incomplete, so the new one takes
# its acceptance of such a body back.
TAKEN_BACK = "today's checker reported an error"
# What it puts before the error of today's compiler that left it no program.
REFUSED_TODAY = "refused today: "
# Bodies without anything to check: empty ones, and the compiler's own call of `main`.
SKIPPED = ("skipped-empty", "skipped-startup")
# Bodies that another object or analysis has. Older versions do not count them.
ELSEWHERE = "skipped-omitted"
CONSTANT = re.compile(r"region-check constant only: (.*) \((.*):\d+\) x\d+")
STARTUP_KIND = "7"
INSTANCE_KINDS = ("3", "4", "5")  # functions, constructors and destructors
# A function of the program itself that is not generic, so it always has a body. `int(` is
# the signature in a callable's type.
FUNCTION = re.compile(r"^(?!async\b|extern\b|return\b|else\b)[A-Za-z_][\w:<>&*, ]* (?!(?:int|bool|void|char)\()(\w+)"
                      r"\([^;{}]*\)(?: requires [^;{}]*)? \{(?!\})", re.M)  # an empty body has nothing to check


class NotJudged(Exception):
    """The checker did not say what it thinks of the program."""


@dataclass(frozen=True)
class Rejection:
    kind: str
    function: str
    file: str
    line: int | None
    body: str = ""
    column: int = 0
    borrow_line: int = 0
    borrow_column: int = 0
    borrow_file: str = ""


@dataclass
class Report:
    # False when an earlier error left nothing to check.
    reached: bool
    counts: dict[str, int]
    # Name and verdict of the bodies it lists, by address.
    bodies: dict[str, tuple[str, str]] = field(default_factory=dict)
    # Kind, function, file and line of every rejection. An unknown line is None.
    rejections: list[Rejection] = field(default_factory=list)
    # Why bodies are unsupported.
    reasons: list[str] = field(default_factory=list)
    # What the total says of the bodies without a verdict: all, empty and omitted ones.
    program: int = 0
    empty: int = 0
    omitted: int = 0
    startup: int = 0
    incomplete: int = 0
    other_instances: dict[str, dict[str, str]] = field(default_factory=dict)
    missing_constants: list[dict[str, str]] = field(default_factory=list)
    # Bodies that only the evaluation of a constant uses: name, and the file where it is written.
    constant_only: list[tuple[str, str]] = field(default_factory=list)
    # Address -> compilation qualifier. Kept separate from names, which may repeat.
    proofs: dict[str, str] = field(default_factory=dict)
    instances: dict[str, dict[str, str]] = field(default_factory=dict)

    @property
    def taken_back(self) -> bool:
        """Whether the program would be accepted but for an error of today's checker."""
        return bool(self.counts["unsupported"] and not self.counts["rejected"] and self.reasons
                    and all(reason.startswith(TAKEN_BACK) for reason in self.reasons))


def accepts(report: Report, function: str) -> bool:
    """Whether every checked body of this name is accepted, whatever the rest of the program gets."""
    verdicts = {verdict for name, verdict in report.bodies.values() if name == function}
    return verdicts == {"accepted"}


def refusal(output: str) -> str:
    """Why the checker says itself that it did not judge the program, or ""."""
    found = re.search(r"^region-check NOT JUDGED:? *(.*)$", output, re.M)
    return (found[1] or "no reason given") if found else ""


def _numbers(line: str) -> dict[str, str]:
    pairs = re.findall(r"(\S+)=(\S+)", line)
    if len(dict(pairs)) != len(pairs):
        raise NotJudged("repeated report field")
    return dict(pairs)


def _count(numbers: dict[str, str], name: str) -> int:
    if not re.fullmatch(r"\d+", numbers.get(name, "")):
        raise NotJudged(f"the report has no readable count `{name}`")
    return int(numbers[name])


def split(output: str) -> list[str]:
    """The reports of a build with several targets, each with the lines up to the next one."""
    parts = re.split(r"^(?=region-check summary:)", output, flags=re.M)
    return parts[1:]


def read(output: str) -> Report:
    """The only report in the output, if it is whole and agrees with itself."""
    lines = [line for line in output.splitlines() if line.startswith("region-check ")]
    summaries = [line for line in lines if line.startswith(SUMMARY)]
    totals = [line for line in lines if line.startswith(TOTAL)]
    if len(summaries) != 1 or len(totals) != 1:
        raise NotJudged(f"{len(summaries)} summaries and {len(totals)} totals, not one of each")
    summary, total = _numbers(summaries[0]), _numbers(totals[0])
    if summary.get("mir") not in ("yes", "no"):
        raise NotJudged("the summary does not say whether there was a program to check")
    reached = summary["mir"] == "yes"
    counts = {name: _count(total, name) for name in VERDICTS}
    count = _count(total, "bodies")
    if count != sum(counts.values()) or count != _count(summary, "checked") \
            or any(counts[name] != _count(summary, name) for name in VERDICTS):
        raise NotJudged("the numbers of the report contradict each other")
    if reached != bool(count):
        raise NotJudged("a program without bodies was judged" if reached
                        else "bodies were judged without a program")
    # The last number of the line shows that it was not cut off.
    if "verify-us" not in total:
        raise NotJudged("the total is cut off")
    whole, skipped = _count(total, "program"), sum(
        _count(total, name) for name in SKIPPED + ((ELSEWHERE,) if ELSEWHERE in total else ()))
    if whole != count + skipped:
        raise NotJudged(f"the program has {whole} bodies; {count} were checked and {skipped} "
                        "had nothing to check")
    report = Report(reached, counts)
    report.reasons = [found[1] for line in lines if (found := REASON.fullmatch(line))]
    report.program, report.empty = whole, _count(total, "skipped-empty")
    report.omitted = _count(total, ELSEWHERE) if ELSEWHERE in total else 0
    report.startup = _count(total, "skipped-startup")
    report.incomplete = _count(total, "incomplete") if "incomplete" in total else 0
    if total.get("unaccounted", "0") != "0":
        raise NotJudged("unaccounted instance inventory")
    report.constant_only = [(found[1], found[2]) for line in lines if (found := CONSTANT.fullmatch(line))]
    current_body = ""
    for index, line in enumerate(lines):
        if line.startswith("region-check origin:"):
            if not index or not lines[index - 1].startswith(REJECTION):
                raise NotJudged("origin is not adjacent to a rejection")
            origin = _numbers(line).get("borrow-file", "")
            if origin != "-" and not re.fullmatch(r"(?:[0-9a-f]{2})+", origin):
                raise NotJudged("malformed borrow origin")
            report.rejections[-1] = replace(report.rejections[-1], borrow_file=origin)
        if line.startswith(REJECTION):
            place = _numbers(line)
            if not place.get("kind") or not place.get("function"):
                raise NotJudged(f"unreadable: {line}")
            report.rejections.append(Rejection(place["kind"], place["function"],
                                               (re.search(r" file=(.*)$", line)[1] if " file=" in line else ""),
                                               _count(place, "line") or None, current_body, int(place.get("column", "0")),
                                               int(place.get("borrow-line", "0")), int(place.get("borrow-column", "0"))))
        if line.startswith(("region-check instance:", "region-check other-instance:")):
            facts = _numbers(line)
            address = f"{_count(facts, 'body-kind')} {_count(facts, 'body-owner')}"
            if address in report.instances or address in report.other_instances:
                raise NotJudged("repeated instance identity")
            for key in ("file", "instance"):
                value = facts.get(key, "")
                if value != "-" and not re.fullmatch(r"(?:[0-9a-f]{2})+", value):
                    raise NotJudged("malformed instance identity")
            _count(facts, "offset")
            if any(facts.get(key) not in ("yes", "no") for key in ("constant", "omitted")):
                raise NotJudged("missing instance declaration facts")
            judged = line.startswith("region-check instance:")
            coverage = facts.get("coverage")
            if (judged and coverage != "judged") or (not judged and coverage not in ("empty", "external", "startup", "omitted", "unjudged")):
                raise NotJudged("instance coverage marker contradicts record kind")
            if (facts["omitted"] == "yes") != (coverage == "omitted"):
                raise NotJudged("omitted instance flag contradicts coverage")
            generic_arguments(facts)  # Optional in older reports; malformed is never unknown.
            (report.instances if judged else report.other_instances)[address] = facts
        if line.startswith("region-check missing-constant:"):
            facts = _numbers(line)
            if not re.fullmatch(r"(?:[0-9a-f]{2})+", facts.get("file", "")):
                raise NotJudged("missing constant has no source identity")
            _count(facts, "offset")
            report.missing_constants.append(facts)
        if line.startswith("region-check proof:"):
            proof = _numbers(line)
            address = f"{_count(proof, 'body-kind')} {_count(proof, 'body-owner')}"
            qualifier = proof.get("compilation", "")
            if address in report.proofs or address not in report.bodies or proof.get("verdict") != report.bodies[address][1]:
                raise NotJudged("repeated or contradictory body proof identity")
            if qualifier != "-" and not re.fullmatch(r"(?:[0-9a-f]{2})+", qualifier):
                raise NotJudged("malformed compilation qualifier")
            report.proofs[address] = qualifier
        if not line.startswith("region-check body "):
            continue
        found = BODY.fullmatch(line)
        if not found or found[2] in report.bodies:
            raise NotJudged(f"unreadable or repeated: {line}")
        report.bodies[found[2]] = found[1], found[3]
        current_body = found[2]
    # Older/synthetic reports may put rejection lines before bodies. Infer only
    # an unambiguous identity; duplicate names never borrow another body's proof.
    rejections = []
    for rejection in report.rejections:
        candidates = [address for address, (name, verdict) in report.bodies.items()
                      if name.replace(" ", "-") == rejection.function and verdict == "rejected"]
        body = rejection.body if rejection.body in candidates else candidates[0] if len(candidates) == 1 else ""
        rejections.append(Rejection(rejection.kind, rejection.function, rejection.file, rejection.line, body, rejection.column, rejection.borrow_line, rejection.borrow_column, rejection.borrow_file))
    if report.instances or report.other_instances:
        audit_instances(report, complete=False)
    report.rejections = rejections
    if report.proofs and report.proofs.keys() != report.bodies.keys():
        raise NotJudged("body proof identities do not cover the listed bodies")
    if report.proofs:
        if len(set(report.proofs.values())) != 1:
            raise NotJudged("one report contains several compilation qualifiers")
        rejected_bodies = {address for address, (_, verdict) in report.bodies.items() if verdict == "rejected"}
        if rejected_bodies != {rejection.body for rejection in report.rejections}:
            raise NotJudged("rejection identities do not cover the rejected bodies")
    listed = [verdict for _, verdict in report.bodies.values()]
    # With another value than `all` the accepted bodies are only counted.
    accepted = {0, counts["accepted"]} if len(listed) < count else {counts["accepted"]}
    if any(verdict not in VERDICTS for verdict in listed) \
            or listed.count("accepted") not in accepted \
            or any(listed.count(name) != counts[name] for name in VERDICTS[1:]):
        raise NotJudged(f"{len(listed)} bodies are listed and the total counts {count}")
    rejected = {name.replace(" ", "-") for name, verdict in report.bodies.values()
                if verdict == "rejected"}
    if rejected != {rejection.function for rejection in report.rejections}:
        raise NotJudged("the rejections do not name the rejected bodies")
    return report


@dataclass(frozen=True)
class Emitted:
    """The bodies of a `--emit-mir` file by address, without the compiler's own call of `main`."""
    work: frozenset[str]     # contain an instruction or return a value
    empty: frozenset[str]    # defined in the program, without either


# In the MIR an instance with parameters is followed by its body, and says who defines it.
INSTANCE = re.compile(r"^(?:function|constructor|destructor) @\d+ .* definition=(\w+) ", re.M)


def emitted_bodies(mir: str) -> Emitted:
    parts = re.split(r"^(?=body kind=\d+ owner=\d+ )", mir, flags=re.M)
    if len(parts) < 2:
        raise NotJudged("the MIR of the program has no body")
    work, empty = set(), set()
    for before, part in zip(parts, parts[1:]):
        kind, owner = re.match(r"body kind=(\d+) owner=(\d+) ", part).groups()
        if kind == STARTUP_KIND:
            continue
        if re.search(r"^ *i\d+ |^ *term .* value=v", part, re.M):
            work.add(f"{kind} {owner}")
            continue
        defined = INSTANCE.findall(before)[-1:] if kind in INSTANCE_KINDS else ["source"]
        if not defined:
            raise NotJudged(f"the MIR does not say who defines [{kind} {owner}]")
        if defined == ["source"]:
            empty.add(f"{kind} {owner}")
    return Emitted(frozenset(work), frozenset(empty))


def of_the_library(file: str) -> bool:
    return file.startswith("<") or "/stdlib/" in file


def functions(source: str) -> set[str]:
    """The functions of a source that have a body whatever the program calls."""
    return set(FUNCTION.findall(source))


def generic_arguments(facts: dict[str, str]) -> bool | None:
    """Whether actual generic type arguments carry slots; independent of judgment."""
    keys = {"generic-arguments", "lifetime-arguments", "arguments-complete"}
    if not keys & facts.keys():
        return None
    if not keys <= facts.keys() or facts["arguments-complete"] not in ("yes", "no"):
        raise NotJudged("incomplete generic argument metadata")
    total = _count(facts, "generic-arguments")
    borrowed = _count(facts, "lifetime-arguments")
    if borrowed > total:
        raise NotJudged("lifetime arguments exceed generic arguments")
    return bool(borrowed) if facts["arguments-complete"] == "yes" else None


def audit_instances(report: Report, complete: bool = True) -> None:
    """Reconcile judged and explicitly skipped inventory; external declarations are outside program counts."""
    if report.instances.keys() != report.bodies.keys():
        raise NotJudged("judged instance facts do not match body inventory")
    if report.other_instances.keys() & report.bodies.keys():
        raise NotJudged("judged and other instance inventories overlap")
    counts = {kind: sum(f["coverage"] == kind for f in report.other_instances.values())
              for kind in ("empty", "startup", "external", "omitted", "unjudged")}
    if (counts["empty"], counts["startup"], counts["omitted"]) != (report.empty, report.startup, report.omitted):
        raise NotJudged("empty/startup/omitted instance counts contradict totals")
    if any((f["coverage"] == "startup") != (address.split()[0] == STARTUP_KIND)
           for address, f in report.other_instances.items()):
        raise NotJudged("startup coverage contradicts its body kind")
    if any(f["coverage"] in ("external", "omitted") and address.split()[0] not in INSTANCE_KINDS
           for address, f in report.other_instances.items()):
        raise NotJudged("external/omitted coverage requires a callable instance")
    if report.program != len(report.instances) + counts["empty"] + counts["startup"] + counts["omitted"] + counts["unjudged"]:
        raise NotJudged("instance inventory does not reconcile with program count")
    if complete:
        if counts["unjudged"]:
            raise NotJudged("explicit unjudged instances remain")
        if counts["omitted"]:
            raise NotJudged("explicit omitted instances lack independent judgment")
        if report.incomplete:
            raise NotJudged("incomplete bodies remain")
        if report.missing_constants:
            raise NotJudged("constant evaluations lack their own instance judgment")


def left_out(report: Report) -> str:
    """Bodies of the program that the checker itself says it has no verdict for, or ""."""
    if report.omitted:
        return f"{report.omitted} omitted bodies lack independent judgments"
    if report.incomplete:
        return f"{report.incomplete} incomplete bodies remain"
    if report.missing_constants:
        return f"{len(report.missing_constants)} constants lack instance judgments"
    if own := sorted({name for name, file in report.constant_only if not of_the_library(file)}):
        return f"used in constants only and never judged: {', '.join(own)}"
    return ""


def check_coverage(report: Report, source: str, mir: str | None) -> None:
    """Refuses a report that leaves out a body of the program.

    `read` compared the bodies with the number the total states. That is the checker's
    own word, so the MIR that today's checker writes and the plain functions of the
    source are compared too. There is no MIR for a program today's checker refuses.
    """
    if not report.reached:
        if mir is not None:
            raise NotJudged("the checker says it had no program, and there is one")
        return
    if len(report.bodies) != sum(report.counts.values()):
        raise NotJudged("the accepted bodies are not listed")
    if mir is not None:
        emitted, judged = emitted_bodies(mir), report.bodies.keys()
        if missing := emitted.work - judged:
            raise NotJudged(f"{len(missing)} bodies were not checked, first [{min(missing)}]")
        # The check also judges instances that nothing reaches, which this MIR leaves out.
        if len(emitted.empty - judged) > report.empty:
            raise NotJudged(f"the MIR has {len(emitted.empty - judged)} bodies without code, "
                            f"and the checker skipped {report.empty}")
    names = {name for name, _ in report.bodies.values()}
    if missing := functions(source) - names:
        raise NotJudged(f"`{min(missing)}` was not checked")
    # A rejection stands, whatever else has no verdict.
    if not report.counts["rejected"] and (said := left_out(report)):
        raise NotJudged(said)


def source_identity(name: str, entry: Path, library: Path | None) -> dict:
    if not name or name == "-":
        return {"source": "-"}
    path = Path(name)
    path = (entry.parent / path).resolve() if not path.is_absolute() else path.resolve()
    if path == entry.resolve():
        label = "entry"
    elif library and path.is_relative_to(library.resolve()):
        label = "stdlib/" + str(path.relative_to(library.resolve()))
    elif path.is_relative_to(entry.parent.resolve()):
        label = "input/" + str(path.relative_to(entry.parent.resolve()))
    else:
        raise ValueError("rejection source is outside pinned inputs")
    return {"source": label, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def rejection_evidence(report: Report, entry: Path, library: Path | None = None) -> list[dict]:
    """Portable rejection identity with exact contents for entry and imported sources."""
    def source(name: str) -> dict:
        return source_identity(name, entry, library)
    def identity(r: Rejection) -> dict:
        facts = report.instances.get(r.body, {})
        if (facts.get("coverage") != "judged" or facts.get("instance", "-") == "-" or
                facts.get("file", "-") == "-" or report.bodies.get(r.body, ("", ""))[1] != "rejected"):
            raise ValueError("a rejected instance lacks its own judgment or declaration")
        declaration = source(bytes.fromhex(facts["file"]).decode())
        instance = bytes.fromhex(facts["instance"]).decode()
        # Callable identities are already persistent. Storage names may
        # include an invocation-local source path.
        raw = bytes.fromhex(facts["file"]).decode()
        return {"body": r.body, "declaration": declaration, "offset": int(facts["offset"]),
                "constant": facts["constant"], "instance": instance.replace(raw, declaration["source"])}
    return [{"kind": r.kind, "function": r.function, "line": r.line, "column": r.column,
             "identity": identity(r),
             "borrow_line": r.borrow_line, "borrow_column": r.borrow_column,
             "file": source(r.file), "borrow_file": source(bytes.fromhex(r.borrow_file).decode() if r.borrow_file not in ("", "-") else "-")}
            for r in report.rejections]
