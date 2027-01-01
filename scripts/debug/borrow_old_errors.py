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
import hashlib
import subprocess
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIST = Path(__file__).resolve().parent / "borrow_gate/old_errors.json"
CODES = ("GTI-S2017", "GTI-S2018", "GTI-S2019", "GTI-S2022", "GTI-S2045", "GTI-S2067", "GTI-S2081", "GTI-S2093",
         "GTI-S2127", "GTI-S2140")
TEXT = re.compile(r'"((?:\\.|[^"\\\n])*)"')
FUNCTION = re.compile(r"^(?=[A-Za-z_])[^\n;{}]*?(\w+)\((?:[^;{}]*?)\)[^;{}]*\{\s*$", re.M)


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


def reported(source: Path, named: dict[str, dict] | None = None, *, sites: bool = False) -> list[dict]:
    """Each place that reports one of the codes: its function and the fixed parts of its message."""
    found, named = [], named or {}
    for file in sorted([*source.rglob("*.cpp"), *source.rglob("*.h")]):
        if "regions" in file.relative_to(source).parts or file.name == "region_check_diagnostics.cpp":  # The new checker.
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
            entry = {"code": one[1], "function": function, "text": "|".join(parts)}
            if sites:
                entry.update(file=str(file.relative_to(source)), line=text.count("\n", 0, one.start()) + 1,
                             column=one.start() - text.rfind("\n", 0, one.start()),
                             source_sha256=hashlib.sha256(file.read_bytes()).hexdigest(),
                             statement_sha256=hashlib.sha256(text[first:last + 1].encode()).hexdigest())
            found.append(entry)
        for one in re.finditer(r"DiagnosticId::(\w+)", text):
            if one[1] in named:
                function = next((name for start, name in reversed(starts) if start < one.start()), "?")
                entry = {"code": named[one[1]]["code"], "function": function, "text": named[one[1]]["format"]}
                if sites:
                    entry.update(file=str(file.relative_to(source)), line=text.count("\n", 0, one.start()) + 1,
                                 column=one.start() - text.rfind("\n", 0, one.start()), diagnostic_id=one[1],
                                 source_sha256=hashlib.sha256(file.read_bytes()).hexdigest())
                found.append(entry)
    return found


def key(entry: dict) -> tuple[str, str, str]:
    return entry["code"], entry["function"], entry["text"]


def differences(source: list[dict], listed: list[dict]) -> list[str]:
    """What the list lacks, and what it has for nothing."""
    have, want = {key(one) for one in listed}, {key(one) for one in source}
    name = lambda one: f"{one[0]} in {one[1]}: {one[2][:90] or 'a message made elsewhere'}"
    return [f"not in the list: {name(one)}" for one in sorted(want - have)] + \
           [f"no longer reported: {name(one)}" for one in sorted(have - want)]


def site_inventory(source: Path, listed: list[dict]) -> dict:
    """Source-site migration candidates, not authorization to replace a diagnostic."""
    root = source.parents[1]
    entries = reported(source, catalogue(root / "diagnostics"), sites=True)
    result = []
    for entry in entries:
        if entry["code"] not in ("GTI-S2017", "GTI-S2045", "GTI-S2127"):
            continue
        matches = [one for one in listed if key(one) == key(entry)]
        variants = [dict(one, **variant) for one in matches for variant in one.get("messages", [{}])]
        classes = {one.get("class", "unclassified") for one in variants} or {"unclassified"}
        disposition = ("split" if len(classes) > 1 else {"stays": "must_stay", "goes": "candidate_for_regions",
                       "unreachable": "requires_reachability_review"}.get(next(iter(classes)), "needs_proof"))
        coverage = []
        for one in variants:
            mapped = {field: one[field] for field in ("class", "rule", "about", "test", "program", "wrong", "pair", "lines", "verdicts") if field in one}
            inputs = []
            for field, directory, suffix in (("test", root / "tests/ui", ""),
                    ("program", LIST.parent / "old_errors", ".gti"), ("wrong", LIST.parent / "old_errors", ".gti"),
                    ("pair", LIST.parent / "rules_that_stay", "_bad.gti"), ("pair", LIST.parent / "rules_that_stay", "_ok.gti")):
                if field not in one:
                    continue
                file = directory / (one[field] + suffix)
                item = {"role": field, "file": str(file.relative_to(root)) if file.is_relative_to(root) else str(file.relative_to(ROOT))}
                if file.exists():
                    contents = file.read_text()
                    item.update(sha256=hashlib.sha256(file.read_bytes()).hexdigest(),
                                annotated_lines=[number for number, line in enumerate(contents.splitlines(), 1)
                                    if re.search(r"//~\s+ERROR\s+" + re.escape(entry["code"]) + r"\b", line)])
                else:
                    item["missing"] = True
                inputs.append(item)
            mapped["inputs"] = inputs
            mapped["evidence_status"] = "historical_mapping_requires_candidate_replay"
            coverage.append(mapped)
        result.append(entry | {"site": f"{entry['file']}:{entry['line']}:{entry['column']}",
                     "purpose": sorted({one.get("rule", "unclassified") for one in variants}),
                     "disposition": disposition, "coverage": coverage})
    head = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], capture_output=True, text=True)
    return {"schema": 1, "source_commit": head.stdout.strip() if not head.returncode else None,
            "qualification": False, "sites": result,
            "notes": ["Function attribution is lexical; verify each enclosing function before compiler edits.",
                      "Classification maps reviewed metadata to emission sites; production classification must not inspect diagnostic text.",
                      "Historical mappings and verdict counts are not candidate validation."]}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source", type=Path, default=ROOT / "src/compiler")
    parser.add_argument("--inventory", type=Path, help="write source-qualified emission sites and historical coverage mappings")
    args = parser.parse_args()
    if args.inventory:
        args.inventory.write_text(json.dumps(site_inventory(args.source, json.loads(LIST.read_text())["messages"]), indent=2) + "\n")
        return 0
    problems = differences(reported(args.source, catalogue(args.source.parents[1] / "diagnostics")), json.loads(LIST.read_text(encoding="utf-8"))["messages"])
    print("\n".join(problems) or "each message is in the list")
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
