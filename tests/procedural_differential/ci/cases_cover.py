#!/usr/bin/env python3
"""Every gti-test macro test of the product, fast or slow, ran in exactly one
part and passed there (coordinator, PR 1078 at b0380b459).

    cases_cover.py PREFIX TREE CORPUS_OUT TESTS_OUT PARITY_OUT

The tests are what PREFIX's gti-test lists from TREE (never a list kept
here): fast, `gti-test procedural macro`; slow, `gti-test --root tests/slow
procedural macro`. Their parts, from the gti-test reports (*.jsonl) the
parts wrote:
  on-phase5-corpus  every fast test, in each of its two runs (validation on, off)
  on-parity         the slow parity parts (procedural_ordinary_parity*)
  on-phase5-tests   step 5 (alone-*): every other slow test, one test a run
Each test must be in exactly one of these parts, each run of a part must have
exactly its tests, every result PASS. The named re-runs of on-phase5-tests
(PROJECT, main's macro tests in both engines: Phase 5's exit list) are fast
tests the corpus also runs; they are printed, not counted as their part.
Exit 1 otherwise."""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "phase6"))
import phase5_tests as T  # noqa: E402


def rows(files: list[Path]) -> dict[str, str]:
    out: dict[str, str] = {}
    for f in files:
        for line in f.read_text().splitlines():
            if line.strip():
                r = json.loads(line)
                if r["path"] in out:
                    raise SystemExit(f"FAIL: {r['path']} twice in one run ({f})")
                out[r["path"]] = r["status"]
    return out


def main() -> int:
    prefix, tree, corpus_out, tests_out, parity_out = (Path(x) for x in sys.argv[1:6])
    fast = set(T.listed(prefix, tree, T.CORPUS))
    slow = set(T.listed(prefix, tree, T.SLOW_MACROS))
    why, owner = [], {}
    runs = {}
    for v in ("corpus-validation-1", "corpus-validation-off"):
        runs[f"on-phase5-corpus {v}"] = rows(sorted(corpus_out.glob(f"{v}.jsonl")) + sorted(corpus_out.glob(f"{v}-replaced.jsonl")))
    runs["on-parity"] = rows(sorted(parity_out.glob("parity.jsonl")) + sorted(parity_out.glob("parity-replaced.jsonl")))
    alone_files: dict[str, list[Path]] = {}
    for f in sorted(tests_out.glob("alone-*.jsonl")):
        alone_files.setdefault(re.sub(r"-replaced$", "", f.stem), []).append(f)
    for label, files in alone_files.items():
        got = rows(files)
        if len(got) != 1:
            why.append(f"on-phase5-tests {label}: {len(got)} tests in one alone run, not 1")
        runs[f"on-phase5-tests {label}"] = got
    for run, got in runs.items():
        part = run.split()[0]
        for t, st in got.items():
            if st != "PASS":
                why.append(f"{run}: {t} {st}")
            if owner.setdefault(t, part) != part:
                why.append(f"{t} runs in two parts: {owner[t]} and {part}")
    for run in ("on-phase5-corpus corpus-validation-1", "on-phase5-corpus corpus-validation-off"):
        if set(runs[run]) != fast:
            d = sorted(set(runs[run]) ^ fast)
            why.append(f"{run}: not the fast macro tests ({len(d)} differ: {d[:6]})")
    in_slow = {t for t, p in owner.items() if p in ("on-parity", "on-phase5-tests")}
    if in_slow != slow:
        d = sorted(in_slow ^ slow)
        why.append(f"on-parity and step 5 together are not the slow macro tests ({len(d)} differ: {d[:6]})")
    if fast & slow:
        why.append(f"tests both fast and slow: {sorted(fast & slow)[:6]}")
    unowned = sorted((fast | slow) - set(owner))
    if unowned:
        why.append(f"{len(unowned)} macro tests in no part: {unowned[:8]}")
    extra = sorted(set(owner) - fast - slow)
    if extra:
        why.append(f"{len(extra)} tests run that are not macro tests of the tree: {extra[:8]}")
    named = {}
    for label in ("project", "main-interpreter", "main-aot"):
        files = sorted(tests_out.glob(f"{label}.jsonl")) + sorted(tests_out.glob(f"{label}-replaced.jsonl"))
        named[label] = rows(files) if files else {}
        outside = sorted(set(named[label]) - fast)
        if outside:
            why.append(f"on-phase5-tests {label} runs tests the corpus does not: {outside[:6]}")
    n_alone = sum(p == "on-phase5-tests" for p in owner.values())
    n_parity = sum(p == "on-parity" for p in owner.values())
    print(f"named re-runs of fast tests (Phase 5's exit list, also in the corpus): "
          + ", ".join(f"{k} {len(v)}" for k, v in named.items()))
    for w in why:
        print(f"FAIL: {w}"[:900])
    print(f"macro tests: {len(fast)} fast in on-phase5-corpus (two runs), {len(slow)} slow: {n_parity} in on-parity, "
          f"{n_alone} alone in on-phase5-tests; " + ("each in exactly one part: PASS" if not why else "NOT A PASS"))
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main())
