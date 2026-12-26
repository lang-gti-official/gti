#!/usr/bin/env python3
"""Which of today's errors about borrows and ownership does the new checker replace?

A code isn't enough to say: GTI-S2017 is reported for a borrow that ends too
early and for `mut int& w` of a value that isn't `mut`. The new checker decides
the first and knows nothing of the second. `borrow_gate/old_errors.json` says it
for each message:

    stays    another rule, such as mutability, types, moves or initialization
    goes     a rule about borrows, and the new checker has decided programs of it
    unclear  a rule about borrows, but no program of it has a verdict yet

This compares the list with the compiler's source. A message that the list
doesn't have, and an entry whose message is gone, are problems.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIST = Path(__file__).resolve().parent / "borrow_gate/old_errors.json"
CODES = ("GTI-S2017", "GTI-S2018", "GTI-S2019", "GTI-S2022", "GTI-S2045", "GTI-S2067", "GTI-S2081", "GTI-S2093",
         "GTI-S2127", "GTI-S2140")
TEXT = re.compile(r'"((?:\\.|[^"\\\n])*)"')
FUNCTION = re.compile(r"^[A-Za-z_][^\n;{}]*?(\w+)\((?:[^;{}]*?)\)[^;{}]*\{\s*$", re.M)


def boundary(text: str, position: int, forward: bool) -> int:
    """The end of the statement on one side of `position`. A `;` in a text doesn't end it."""
    while True:
        if forward:
            position = text.find(";", position + 1)
        else:
            position = max(text.rfind(end, 0, position) for end in (";", "}\n", "{\n"))
        if position < 0 or text[position] != ";" or text.count('"', text.rfind("\n", 0, position) + 1, position) % 2 == 0:
            return position


def catalogue(folder: Path) -> dict[str, dict]:
    """The errors with one of the codes that the compiler reports by a name instead of the code."""
    named = {}
    for file in folder.glob("*.json"):
        open_entries = [json.loads(file.read_text(encoding="utf-8"))]
        while open_entries:
            one = open_entries.pop()
            if isinstance(one, dict) and one.get("code") in CODES:
                named[one["id"]] = one
            if isinstance(one, (dict, list)):
                open_entries += one.values() if isinstance(one, dict) else one
    return named


def reported(source: Path, named: dict[str, dict] | None = None) -> list[dict]:
    """Each place that reports one of the codes: its function and the fixed parts of its message."""
    found, named = [], named or {}
    for file in sorted([*source.rglob("*.cpp"), *source.rglob("*.h")]):
        if "regions" in file.relative_to(source).parts:
            continue
        text = file.read_text(encoding="utf-8")
        starts = [(one.start(), one[1]) for one in FUNCTION.finditer(text)]
        for one in re.finditer('"(' + "|".join(CODES) + ')"', text):
            first, last = boundary(text, one.start(), False), boundary(text, one.end(), True)
            if re.search(r"[=!]=\s*$", text[first:one.start()]):
                continue  # Compares a code, reports nothing.
            parts, end = [], None
            for part in TEXT.finditer(text, first, last):
                if part[1].startswith("GTI-"):
                    continue
                if end is not None and not text[end:part.start()].strip():
                    parts[-1] += part[1]  # Neighbours are one text.
                else:
                    parts.append(part[1])
                end = part.end()
            function = next((name for start, name in reversed(starts) if start < one.start()), "?")
            found.append({"code": one[1], "function": function, "text": "|".join(parts)})
        for one in re.finditer(r"DiagnosticId::(\w+)", text):
            if one[1] in named:
                function = next((name for start, name in reversed(starts) if start < one.start()), "?")
                found.append({"code": named[one[1]]["code"], "function": function, "text": named[one[1]]["format"]})
    return found


def key(entry: dict) -> tuple[str, str, str]:
    return entry["code"], entry["function"], entry["text"]


def differences(source: list[dict], listed: list[dict]) -> list[str]:
    """What the list lacks, and what it has for nothing."""
    have, want = {key(one) for one in listed}, {key(one) for one in source}
    name = lambda one: f"{one[0]} in {one[1]}: {one[2][:90] or 'a message made elsewhere'}"
    return [f"not in the list: {name(one)}" for one in sorted(want - have)] + \
           [f"no longer reported: {name(one)}" for one in sorted(have - want)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source", type=Path, default=ROOT / "src/compiler")
    args = parser.parse_args()
    problems = differences(reported(args.source, catalogue(args.source.parents[1] / "diagnostics")), json.loads(LIST.read_text(encoding="utf-8"))["messages"])
    print("\n".join(problems) or "each message is in the list")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
