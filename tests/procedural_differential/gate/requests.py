#!/usr/bin/env python3
"""Every probe case must have produced a macro request under the
interpreter: a compiler that runs nothing makes every case "SAME" (both
engines fail alike), so SAME counts only with a request tuple.

    requests.py --run2 LOG      (probes/run2.py output: lifted, p38)
    requests.py --repros LOG    (repros/f285/run.py output, prefixed)

    ... --expect FILE           the exact cases the log must hold, one per
                                line (repros: "<dir prefix>/<name>"); a
                                missing, extra or repeated case blocks
                                (verifier V14 finding 2: a cut log passed)

Exit 1 if any case has no interpreter request tuple, there are no cases at
all, or the cases are not exactly the expected ones."""
import argparse, re, sys
from pathlib import Path

TAG = re.compile(r"^(?:(\S+): )?(SAME|IMPROVED|EXCUSED|DIFF|NONDET|NOTRUN|FAULT) (\S+)\s*$")
# Verifier V39: each case's engines line, one verdict per run.
ENGINES: dict[str, str] = {}
NOTRUN: list[str] = []
TUPLE = re.compile(r"\(\s*'\d+'")
REPEATED: list[str] = []


def cases(text: str, repros: bool) -> dict:
    """case -> the interpreter's line (None if it never appeared)."""
    out, cur = {}, None
    for line in text.splitlines():
        m = TAG.match(line)
        if m:
            cur = (m.group(1) + "/" if m.group(1) else "") + m.group(3)
            if cur in out:
                REPEATED.append(cur)
            out[cur] = None
            if m.group(2) in ("NOTRUN", "FAULT"):
                # FAULT (verifier V44): native did not finish, host
                # unavailable again when rerun alone.
                NOTRUN.append(cur)
            continue
        if cur is not None and (e := re.match(r"\s*engines: (.*)$",
                                              line.split(": ", 1)[1] if repros and ": " in line else line)):
            ENGINES[cur] = e.group(1)
            continue
        if cur is None or out[cur] is not None:
            continue
        body = line.split(": ", 1)[1] if repros and ": " in line else line
        s = body.strip()
        # run2 SAME: "[(...)] out=..."; run2 DIFF: "interpreter [...]";
        # repros: "interpreter (...)".
        if s.startswith("interpreter") or (not repros and s.startswith("[")):
            out[cur] = s
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--run2", type=Path)
    g.add_argument("--repros", type=Path)
    ap.add_argument("--expect", type=Path)
    a = ap.parse_args()
    f = a.run2 or a.repros
    cs = cases(f.read_text(), bool(a.repros))
    bad = [k for k, v in cs.items() if not v or not TUPLE.search(v)]
    for k in bad:
        print(f"BLOCKER: no interpreter request: {k}: {cs[k]}")
    print(f"requests: {len(cs)} cases, {len(bad)} without a request")
    # Which engine ran each case (verifier V39): every case needs its
    # engines line, and no run in it may be another engine's.
    unchecked = [k for k in cs if k not in ENGINES]
    notrun = sorted(set(NOTRUN) | {k for k, v in ENGINES.items() if "NOT RUN" in v or "FAULT" in v})
    for k in unchecked:
        print(f"BLOCKER: no engine check for {k} (a runner before V39?)")
    for k in notrun:
        print(f"BLOCKER: not run: {k}: {ENGINES.get(k)}")
    print(f"requests: {len(cs) - len(unchecked) - len(notrun)} of {len(cs)} cases ran under the engines asked for")
    wrong = bool(REPEATED) or bool(unchecked) or bool(notrun)
    for k in REPEATED:
        print(f"BLOCKER: case repeated in the log: {k}")
    if a.expect:
        want = [l.strip() for l in a.expect.read_text().splitlines() if l.strip()]
        for k in sorted(set(want) - set(cs)):
            print(f"BLOCKER: expected case missing from the log: {k}")
        for k in sorted(set(cs) - set(want)):
            print(f"BLOCKER: case not expected: {k}")
        wrong |= set(want) != set(cs) or len(want) != len(set(want)) or not want
        print(f"requests: {len(set(want) & set(cs))} of {len(want)} expected cases present")
    return 1 if bad or not cs or wrong else 0


if __name__ == "__main__":
    sys.exit(main())
