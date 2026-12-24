"""Reads the report of RFC 0021's borrow checker while it runs beside today's.

With `GTI_REGION_CHECK=all` in its environment, `gti` prints a summary, a line for
every body it checked and a total. Only a complete report counts. Anything less
raises `NotJudged`, and no caller may use the outcome of the compilation instead:
that is the verdict of the other checker.
"""

from __future__ import annotations

from dataclasses import dataclass, field
import re

ENVIRONMENT = "GTI_REGION_CHECK=all"
VERDICTS = ("accepted", "rejected", "unsupported")
SUMMARY = "region-check summary:"
TOTAL = "region-check total:"
BODY = re.compile(r"region-check body (.*) \[(\d+ \d+)\]: (\w+) \S+=\S+( \S+=\S+)*")
ERROR = re.compile(r"  error(?: at line (\d+))?: ")
# The field of the total that counts the bodies the program has with anything in them.
PROGRAM_BODIES = "program-bodies"
# A function of the program itself that is not generic, so it always has a body.
FUNCTION = re.compile(r"^(?!async\b|extern\b|return\b|else\b)[A-Za-z_][\w:<>&*, ]* (\w+)"
                      r"\([^;{}]*\)(?: requires [^;{}]*)? \{", re.M)


class NotJudged(Exception):
    """The checker did not say what it thinks of the program."""


@dataclass
class Report:
    # False when an earlier error left nothing to check.
    reached: bool
    counts: dict[str, int]
    # How many bodies the program has, if the total says so.
    program_bodies: int | None
    # Name and verdict of the bodies it lists, by address.
    bodies: dict[str, tuple[str, str]] = field(default_factory=dict)
    # The body and, if it is known, the line of every error in a rejected body.
    errors: list[tuple[str, int | None]] = field(default_factory=list)


def _numbers(line: str) -> dict[str, str]:
    return dict(re.findall(r"(\S+)=(\S+)", line))


def _count(numbers: dict[str, str], name: str) -> int:
    if not re.fullmatch(r"\d+", numbers.get(name, "")):
        raise NotJudged(f"the report has no readable count `{name}`")
    return int(numbers[name])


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
    whole = _count(total, PROGRAM_BODIES) if PROGRAM_BODIES in total else None
    if whole not in (None, count):
        raise NotJudged(f"{count} bodies were checked and the program has {whole}")
    report = Report(reached, counts, whole)
    name = None
    for line in output.splitlines():
        if (error := ERROR.match(line)) and name:
            report.errors.append((name, int(error[1]) if error[1] else None))
        if line.startswith("region-check "):
            name = None
        if not line.startswith("region-check body "):
            continue
        found = BODY.fullmatch(line)
        if not found or found[2] in report.bodies:
            raise NotJudged(f"unreadable or repeated: {line}")
        report.bodies[found[2]] = found[1], found[3]
        name = found[1] if found[3] == "rejected" else None
    listed = [verdict for _, verdict in report.bodies.values()]
    # With another value than `all` the accepted bodies are only counted.
    accepted = {0, counts["accepted"]} if len(listed) < count else {counts["accepted"]}
    if any(verdict not in VERDICTS for verdict in listed) \
            or listed.count("accepted") not in accepted \
            or any(listed.count(name) != counts[name] for name in VERDICTS[1:]):
        raise NotJudged(f"{len(listed)} bodies are listed and the total counts {count}")
    return report


def expected_bodies(mir: str) -> set[str]:
    """Addresses of the bodies of a `--emit-mir` file that contain any work."""
    parts = re.split(r"^(?=body kind=\d+ owner=\d+ )", mir, flags=re.M)[1:]
    if not parts:
        raise NotJudged("the MIR of the program has no body")
    return {" ".join(re.match(r"body kind=(\d+) owner=(\d+) ", part).groups())
            for part in parts if re.search(r"^ *i\d+ |^ *term .* value=v", part, re.M)}


def check_coverage(report: Report, source: str, mir: str | None,
                   need_count: bool = True) -> None:
    """Refuses a report that leaves out a body of the program.

    The total must say how many bodies the program has. That is the checker's own
    word, so the MIR that today's checker writes and the plain functions of the source
    are compared too. There is no MIR for a program today's checker refuses.
    """
    if not report.reached:
        if mir is not None:
            raise NotJudged("the checker says it had no program, and there is one")
        return
    if need_count and report.program_bodies is None:
        raise NotJudged(f"the total has no {PROGRAM_BODIES}")
    if len(report.bodies) != sum(report.counts.values()):
        raise NotJudged("the accepted bodies are not listed")
    if mir is not None and (missing := expected_bodies(mir) - report.bodies.keys()):
        raise NotJudged(f"{len(missing)} bodies were not checked, first [{min(missing)}]")
    names = {name for name, _ in report.bodies.values()}
    if missing := set(FUNCTION.findall(source)) - names:
        raise NotJudged(f"`{min(missing)}` was not checked")
