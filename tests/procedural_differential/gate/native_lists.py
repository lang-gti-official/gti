#!/usr/bin/env python3
"""PROFILE=native summary lists (verifier V58 approval, condition C2): each
part's counts, then the full IMPROVEMENT and KNOWN lists the verifier
rules on, read from the parts' own reports in O.

    native_lists.py O PARTS_DIR_OF_PARSE_RUNS [--parts a,b,...]

Every part named in native-parts.txt (or in --parts: the hosted run, whose
plan leaves out real, lifted and parse) must have its report; one that is
missing or unreadable blocks (exit 1). Prints one line per count and per
listed row; the caller stamps them."""
import json, re, sys
from pathlib import Path

O, PARSE = Path(sys.argv[1]), Path(sys.argv[2])
GATE = Path(__file__).resolve().parent
PARTS = (sys.argv[sys.argv.index("--parts") + 1].split(",") if "--parts" in sys.argv else
         [l.strip() for l in (GATE / "native-parts.txt").read_text().splitlines()
          if l.strip() and not l.startswith("#")])
CORPUS = ("full", "limits", "determinism", "ibasefull")
TAGS = re.compile(r"^(?:(\S+): )?(SAME|IMPROVED|EXCUSED|DIFF|NONDET|NOTRUN|FAULT) (\S+)\s*$")
bad, improvement, known, preexisting = 0, [], [], []


def tags(text: str, part: str) -> dict:
    out = {}
    for line in text.splitlines():
        if m := TAGS.match(line):
            out[m.group(2)] = out.get(m.group(2), 0) + 1
            if m.group(2) == "IMPROVED":
                improvement.append(f"{part} {m.group(1) + '/' if m.group(1) else ''}{m.group(3)}: native completes "
                                   "a 1/2 refusal (the program's run-time value checked)")
    return out


for part in PARTS:
    try:
        if part in CORPUS:
            counts, n = {}, 0
            for f in sorted((O / part).glob("*/report.json")):
                r = json.loads(f.read_text())
                for v, c in r["counts"].items():
                    counts[v] = counts.get(v, 0) + c
                for name, rec in r["report"].items():
                    n += 1
                    if rec["verdict"] == "improvement":
                        improvement.append(f"{part}: {name}: {'; '.join(rec['why'])}")
                    elif rec["verdict"] == "known":
                        # Verifier ruling (08b068ab8 limits): limits after a
                        # pre-existing front-end error are listed apart.
                        pre = [w for w in rec["why"] if ": PREEXISTING: " in w]
                        rest = [w for w in rec["why"] if ": PREEXISTING: " not in w]
                        if pre:
                            preexisting.append(f"{part}: {name}: {'; '.join(pre)}")
                        if rest:
                            known.append(f"{part}: {name}: {'; '.join(rest)}")
            if not n:
                raise FileNotFoundError(f"{O / part}/*/report.json")
            print(f"counts: {part}: {n} programs, " + ", ".join(f"{v} {c}" for v, c in counts.items()))
        elif part == "depthfull":
            n, ex, nk, ni = 0, 0, 0, 0
            for f in sorted((O / part).glob("*/report.json")):
                for name, rec in json.loads(f.read_text())["report"].items():
                    n += 1
                    ex += bool(rec.get("excused"))
                    for note in rec.get("notes", []):
                        if ": EXCUSED: " in note:
                            continue
                        if "completes where" in note:
                            ni += 1
                            improvement.append(f"depthfull: {name}: {note}")
                        else:
                            nk += 1
                            known.append(f"depthfull: {name}: {note}")
            if not n:
                raise FileNotFoundError(f"{O / part}/*/report.json")
            print(f"counts: depthfull: {n} programs, {ex} with EXCUSED depths, {ni} improvement notes, {nk} known notes")
        elif part in ("p38", "lifted"):
            c = tags((O / f"{part}.log").read_text(), part)
            print(f"counts: {part}: " + ", ".join(f"{k} {v}" for k, v in sorted(c.items())))
        elif part == "repros":
            c = tags((O / "repros.txt").read_text(), "repros")
            print("counts: repros: " + ", ".join(f"{k} {v}" for k, v in sorted(c.items())))
        elif part in ("syntax", "syntaxops"):
            s = json.loads((O / part / "summary.json").read_text())
            print(f"counts: {part}: {s['classes']}")
        elif part == "parse":
            for m in ("failing", "clean"):
                s = json.loads((PARSE / m / "summary.json").read_text())
                print(f"counts: parse {m}: {s['inputs']} inputs, match {s['match']}, diff {s['diff']}, "
                      f"nondet {s['nondet']}, unchecked {s.get('unchecked', 0)}")
        else:  # real, forcednative, isolation: their own last line
            log = {"real": "real.log", "forcednative": "forcednative.log", "isolation": "isolation.log"}[part]
            lines = [l for l in (O / log).read_text().splitlines() if l.strip()]
            print(f"counts: {part}: {lines[-1][:300] if lines else '(empty log)'}")
    except (OSError, KeyError, ValueError) as e:
        print(f"BLOCKER: {part}: no readable report ({type(e).__name__}: {e})")
        bad += 1
print(f"IMPROVEMENT list: {len(improvement)} rows")
for x in improvement:
    print(f"IMPROVEMENT {x}")
print(f"PREEXISTING list: {len(preexisting)} rows")
for x in preexisting:
    print(f"PREEXISTING {x}")
print(f"KNOWN list: {len(known)} rows")
for x in known:
    print(f"KNOWN {x}")
sys.exit(1 if bad else 0)
