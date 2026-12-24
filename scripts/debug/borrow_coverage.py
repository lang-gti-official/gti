#!/usr/bin/env python3

"""Which forms of borrows in the MIR does no generated program contain?

    python3 scripts/debug/borrow_coverage.py --compiler build/gti [--json FILE] [--only GLOB]

`rust_borrow_comparison.py` proves nothing about what its programs do not contain. This
script emits the MIR of its programs and of a corpus, `tests/ui` and `examples`, and lists
each form that occurs in the corpus and in no shape, with the function where it occurs.
`Not in the corpus either` lists the names in `include/gti/mir.h` that neither one uses.
At the end it lists the programs of the corpus that only the new checker accepts.

A form is an instruction, operand, loan or terminator that creates, moves, copies, stores or
ends a borrow, without the types and names in it. Only bodies written in the program itself
count, since every program contains many bodies of the library.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from fnmatch import fnmatchcase
import json
from pathlib import Path
import re
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from debug import region_check
from debug import rust_borrow_model as model
from debug.rust_borrow_comparison import GTI_BORROW, invoke

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "include/gti/mir.h"
ENUMS = {"operand": "MirOperandKind", "root": "MirPlaceRootKind", "projection": "MirProjectionKind",
         "loan": "MirLoanKind", "terminator": "MirTerminatorKind", "instruction": "MirInstructionKind"}
# Kinds that are about borrows whatever their operands are.
ALWAYS = {"borrow", "activate-borrow", "end-borrow", "park-range-cursor", "restore-range-cursor"}


def names_of(header: str) -> dict[str, list[str]]:
    """The names in each MIR enumeration, by number."""
    result = {}
    for short, name in ENUMS.items():
        body = re.search(rf"enum class {name} \{{(.*?)\}};", header, re.S)[1]
        body = re.sub(r"//.*", "", body)
        result[short] = [item.strip() for item in body.split(",") if item.strip() not in ("", "Count")]
    return result


def dashed(name: str) -> str:
    return re.sub(r"(?<!^)(?=[A-Z])", "-", name).lower()


@dataclass
class Body:
    kind: int
    owner: int
    places: dict[str, tuple[str, bool]] = field(default_factory=dict)
    values: dict[str, bool] = field(default_factory=dict)
    loans: dict[str, str] = field(default_factory=dict)
    lines: list[str] = field(default_factory=list)


def carries(line: str) -> bool:
    """Whether the type is a borrow or holds one: `ownership` and `containsBorrowedState`."""
    traits = re.search(r"traits\(([\d,]+)\)", line)
    if not traits:
        return False
    items = traits[1].split(",")
    return items[0] == "1" or items[6] == "1"


def bodies(mir: str, names: dict[str, list[str]], wanted=None) -> list[Body]:
    """The bodies, or only those whose kind and owner are `wanted`."""
    result: list[Body] = []
    if wanted is not None:  # nearly all of the text is about the library
        parts = re.split(r"^(?=body kind=)", mir, flags=re.M)
        mir = "".join(part for part in parts if (found := re.match(r"body kind=(\d+) owner=(\d+)", part))
                      and (int(found[1]), int(found[2])) in wanted)
    for line in mir.splitlines():
        if found := re.match(r"body kind=(\d+) owner=(\d+)", line):
            result.append(Body(int(found[1]), int(found[2])))
        elif not result:
            continue
        elif found := re.match(r"  p(\d+) .*? root=(\d+) .*?projections=\[(.*?)\] type=", line):
            steps = [names["projection"][int(kind)] for kind in re.findall(r"projection\((\d+)", found[3])]
            place = ".".join([names["root"][int(found[2])], *steps])
            result[-1].places[found[1]] = place, carries(line)
        elif found := re.match(r"  %(\d+) ", line):
            result[-1].values[found[1]] = carries(line)
        elif found := re.match(r"  loan(\d+) ", line):
            result[-1].loans[found[1]] = line
        elif re.match(r"    (i\d+|term) ", line):
            result[-1].lines.append(line)
    return result


def loan_form(line: str, body: Body, names: dict[str, list[str]]) -> str:
    def number(key: str) -> str:
        found = re.search(rf" {key}=(?:loan|p|v)?(\d+)", line)
        return found[1] if found else "0"

    parts = [names["loan"][int(number("kind"))], "mut" if number("access") == "1" else "shared",
             "of " + body.places.get(number("source"), ("nothing", False))[0]]
    for key, text in (("parent", "reborrow"), ("stored-dependency", "of a stored borrow"),
                      ("two-phase", "two-phase"), ("lifecycle-bound", "lifecycle"),
                      ("entry", "entry"), ("escapes", "escapes")):
        parts += [text] if number(key) != "0" else []
    return " ".join(parts)


def operand_forms(line: str, body: Body, names: dict[str, list[str]]) -> tuple[list[str], bool]:
    forms, borrowed = [], False
    for kind, value, place, loan in re.findall(r"operand\((\d+);value=(\d+);place=(\d+);loan=(\d+)", line):
        form, held = names["operand"][int(kind)], loan != "0" or body.values.get(value, False)
        if place != "0":
            text, by_place = body.places.get(place, ("nothing", False))
            form, held = f"{form} {text}", held or by_place
        forms += [form] if held else []
        borrowed |= held
    return forms, borrowed


def forms_of(body: Body, names: dict[str, list[str]]) -> set[str]:
    result = {"loan: " + loan_form(line, body, names) for line in body.loans.values()}
    for line in body.lines:
        operands, borrowed = operand_forms(line, body, names)
        attribute = dict(re.findall(r" ([a-z-]+)=([^ ]*)", line))
        if line.startswith("    term "):
            name = names["terminator"][int(line.split()[1])]
            if operands:
                result |= {f"terminator: {name} with {operand}" for operand in operands}
            continue
        name = line.split()[1]
        target = attribute.get("destination", "-")
        place, held = body.places.get(target, ("", False))
        borrowed |= held or body.values.get(attribute.get("result", "-"), False)
        borrowed |= attribute.get("loan", "-") not in ("-", "0")
        if not borrowed and name not in ALWAYS:
            continue
        operation = [name] + [attribute[key] for key in ("operation", "intrinsic")
                              if attribute.get(key, "none") != "none"]
        if attribute.get("call-input-role", "-") != "-":
            operation += [attribute["call-input-role"], attribute["call-input-kind"]]
        operation += [text for key, text in (
            ("dispatch", "virtual"), ("restores-reference", "restores a reference"),
            ("unsafe-operation", "unsafe"), ("dependent-text", "dependent text"),
            ("element-cleanup", "cleans elements")) if attribute.get(key, "-") not in ("-", "0", "none")]
        if attribute.get("closure-capture-modes", "[]") != "[]":
            modes = sorted(set(attribute["closure-capture-modes"].strip("[]").split(",")))
            operation.append("captures " + "+".join(modes))
        if attribute.get("payload-extraction", "-") != "-":
            operation.append("payload " + attribute["payload-extraction"])
        result.add("instruction: " + " ".join(operation))
        result |= {f"operand: {name} {operand}" for operand in operands}
        if held:
            result.add(f"destination: {name} {place}")
    return result


def written_in(source: str, report: str) -> dict[tuple[int, int], str]:
    """The bodies whose function is in the program's own text, from the checker's report."""
    result = {}
    for name, kind, owner in re.findall(r"^region-check body (\S.*?) \[(\d+) (\d+)\]:", report, re.M):
        parts = [part for part in re.split(r"::", name) if part]
        own = parts[-1] not in ("fields", "module") and all(
            part in ("constructor", "destructor") or re.search(rf"\b{re.escape(part)}\b", source)
            for part in parts)
        # A library function may be named in the text too; it is defined only if it is
        # followed by a parameter list and a body or its class is.
        if own and (len(parts) > 1 and re.search(rf"\b(class|struct|interface) {re.escape(parts[-2])}\b", source)
                    or len(parts) == 1 and re.search(rf"\b{re.escape(name)}(<[^()]*>)?\([^;]*?\)[^;]*?\{{", source)
                    or parts[-1].startswith(("lambda", "operator()"))):
            result[int(kind), int(owner)] = name
    return result


def only_new_accepts(output: str) -> bool:
    """Whether today's checker refuses the program and the new one accepts all of it."""
    try:
        report = region_check.read(output)
    except region_check.NotJudged:
        return False
    return (any(code in output for code in GTI_BORROW) and "GTI-B0001" not in output
            and report.reached and report.counts["accepted"] > 0
            and not report.counts["rejected"] and not report.counts["unsupported"])


def program_forms(compiler: str, path: Path, work: Path, names,
                  disputed: list[Path]) -> dict[str, str] | None:
    """Each form in the program's own bodies with one function that has it."""
    target = work / (re.sub(r"\W+", "-", str(path)) + ".mir")
    status, output = invoke(["/usr/bin/env", "GTI_REGION_CHECK=all", compiler, str(path),
                             "--emit-mir", "-o", str(target)], path.parent)
    if only_new_accepts(output):
        disputed.append(path)
    if not target.exists():
        return None
    mir = target.read_text(encoding="utf-8")
    target.unlink()
    own = written_in(path.read_text(encoding="utf-8"), output)
    result: dict[str, str] = {}
    for body in bodies(mir, names, own):
        for form in forms_of(body, names):
            result.setdefault(form, own[body.kind, body.owner])
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compiler", required=True, help="a build with the checker of RFC 0021")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--only", action="append", help="only these pairs (all shapes and a sample otherwise)")
    parser.add_argument("--corpus", nargs="*", default=["tests/ui", "examples"])
    parser.add_argument("--json", type=Path, help="write everything that was found")
    parser.add_argument("--limit", type=int, default=0, help="print only the forms in most programs")
    arguments = parser.parse_args()
    compiler = str(Path(arguments.compiler).resolve())
    names = names_of(HEADER.read_text(encoding="utf-8"))
    cases = [case for case in model.cases() if case.route not in model.ROUTES]
    cases += sorted(model.sample(list(model.cases())) - set(cases), key=lambda case: case.key)
    if arguments.only:
        cases = [case for case in cases if any(fnmatchcase(case.key, glob) for glob in arguments.only)]
    corpus = [path for part in arguments.corpus for path in sorted((ROOT / part).rglob("*.gti"))]
    disputed: list[Path] = []
    with tempfile.TemporaryDirectory(prefix="gti-coverage-") as directory:
        work = Path(directory)
        programs = work / "programs"
        programs.mkdir()

        def shape(case):
            path = programs / (case.key.replace("/", "-") + ".gti")
            path.write_text(model.render(case).gti, encoding="utf-8")
            return model.shape_of(case), program_forms(compiler, path, work, names, [])

        with ThreadPoolExecutor(arguments.jobs) as pool:
            shapes = list(pool.map(shape, cases))
            others = list(zip(corpus, pool.map(lambda path: program_forms(compiler, path, work, names, disputed), corpus)))
    reached: dict[str, set[str]] = defaultdict(set)
    for name, forms in shapes:
        for form in forms or ():
            reached[form].add(name)
    seen: dict[str, list[str]] = defaultdict(list)
    for path, forms in others:
        for form, function in (forms or {}).items():
            seen[form].append(f"{path.relative_to(ROOT)}: {function}")
    if arguments.json:
        arguments.json.write_text(json.dumps(
            {"shapes": {form: sorted(by) for form, by in sorted(reached.items())},
             "corpus": dict(sorted(seen.items())),
             "only the new checker accepts": sorted(str(path.relative_to(ROOT)) for path in disputed)}, indent=1) + "\n", encoding="utf-8")
    missing = sorted(set(seen) - set(reached), key=lambda form: (-len(seen[form]), form))
    print(f"{len(shapes)} generated programs, {sum(f is None for _, f in shapes)} without MIR; "
          f"{len(others)} in the corpus, {sum(f is None for _, f in others)} without MIR")
    print(f"{len(seen)} forms in the corpus, {len(missing)} of them in no shape; "
          f"{len(set(reached) - set(seen))} only in shapes")
    for form in missing[:arguments.limit or None]:
        print(f"  {len(seen[form]):4} {form}\n         {seen[form][0]}")
    text = "\n".join([*reached, *seen])
    print("Not in the corpus either:")
    for short, items in names.items():
        absent = [item for item in items if not re.search(
            rf"\b{re.escape(dashed(item) if short == 'instruction' else item)}\b", text)]
        print(f"  {ENUMS[short]}: {', '.join(absent) or 'none'}")
    print(f"{len(disputed)} programs of the corpus that today's checker refuses and the new one "
          "accepts; look at each, no rustc has judged them:")
    for path in sorted(disputed):
        print(f"  {path.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
