#!/usr/bin/env python3
"""RFC 0020 Phase 7: the verifier's sets v89, v90 and v91 as counted parts of
the final run (P7-TOOLS). The set scripts here are byte copies of the
verifier's (phase4/review/verifier/v89_deadassign.py, v90_size.py,
v91_frame.py); this script runs one and judges its rows.

    counted_sets.py SET GTI OUT [--tree TREE] [--cases a,b]

SET is v89_deadassign, v90_size or v91_frame. v89 reads its template from
TREE/tests/slow/project/procedural_ordinary_parity (the tied tree).

A part passes only if:
  1. the rows are exactly the cases pinned.json names (all of them, or with
     --cases those; --cases is for a rehearsal only), and each row's kind is
     the pinned one for this host (linux overrides where the verifier found
     the VM differs); a crash row also has the pinned exit codes;
  2. no row differs between the engines, times out or crashes unpinned
     (those kinds are never pinned);
  3. every native diagnostic is in a class of native_texts (not the wording
     before Phase 7, not a "could not run" in no class), and a "limit" row's
     native diagnostic is a native limit (L-2 to L-5); the interpreter prints
     no native failure;
  4. v90 and v91: no row takes more than 10 s of native wall time (the
     verifier's rule for the tied build), crash rows apart;
  5. the default namespace is untouched (the sets switch storage off).
Exit 1 otherwise.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "phase6"))
import native_texts as NT  # noqa: E402
import project as P  # noqa: E402

SETS = ("v89_deadassign", "v90_size", "v91_frame")
NATIVE_SECONDS = 10.0


def judge(name: str, rows: list[dict], total: str | None, pins: dict, host: str, chosen: set[str] | None) -> list[str]:
    why = []
    want = dict(pins["cases"])
    want.update(pins.get(host, {}))
    if chosen:
        want = {k: v for k, v in want.items() if k in chosen}
    got = {r["case"]: r for r in rows}
    if sorted(got) != sorted(want):
        why.append(f"rows {sorted(set(got) ^ set(want))} are not the pinned cases ({len(got)} rows, {len(want)} pinned)")
    if total is None:
        why.append("no TOTAL line: the set did not finish")
    for case, r in got.items():
        pin = want.get(case)
        if pin is None:
            continue
        if r["kind"] != pin["kind"]:
            why.append(f"{case}: {r['kind']}, pinned {pin['kind']}")
        if "exits" in pin and [r["interpreter"]["exit"], r["aot"]["exit"]] != pin["exits"]:
            why.append(f"{case}: exits {[r['interpreter']['exit'], r['aot']['exit']]}, pinned {pin['exits']}")
        classes = []
        for line in r["aot"]["diag"]:
            try:
                f = NT.product_failure(line)
            except NT.Unknown as e:
                why.append(f"{case}: native: {e}")
                continue
            if f is not None:
                classes.append(f.kind)
        for line in r["interpreter"]["diag"]:
            try:
                if NT.parse(line, product=True) is not None:
                    why.append(f"{case}: the interpreter printed a native failure: {line[:200]}")
            except NT.Unknown as e:
                why.append(f"{case}: interpreter: {e}")
        if r["kind"] == "limit" and "limit" not in classes:
            why.append(f"{case}: a limit row without a native limit text: {r['aot']['diag'][:1]}")
        if name != "v89_deadassign" and r["kind"] != "crash" and isinstance(r["aot"].get("seconds"), (int, float)) \
                and r["aot"]["seconds"] > NATIVE_SECONDS:
            why.append(f"{case}: {r['aot']['seconds']} s of native wall time, more than {NATIVE_SECONDS:.0f}")
    return why


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("set", choices=SETS)
    ap.add_argument("gti", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--tree", type=Path, help="the product's tree (v89's template)")
    ap.add_argument("--cases", default="", help="a rehearsal: these cases only")
    a = ap.parse_args()
    if a.set == "v89_deadassign" and not a.tree:
        ap.error("v89_deadassign needs --tree")
    a.out.mkdir(parents=True)
    pins = json.loads((HERE / "pinned.json").read_text())["sets"][a.set]
    host = "linux" if sys.platform.startswith("linux") else "macos"
    chosen = {c for c in a.cases.split(",") if c} or None
    cmd = [sys.executable, "-I", str(HERE / f"{a.set}.py"), str(a.gti)]
    if a.set == "v89_deadassign":
        cmd.append(str(a.tree / "tests/slow/project/procedural_ordinary_parity"))
    cmd += [str(a.out / "work"), *sorted(chosen or [])]
    env = {k: v for k, v in os.environ.items() if not k.startswith(("GTI_NATIVE_MACRO", "GTI_MACRO_ENGINE"))}
    watch = P.Watch()
    with open(a.out / f"{a.set}.jsonl", "w") as out, open(a.out / f"{a.set}.err", "w") as err:
        rc = subprocess.run(cmd, env=env, stdout=out, stderr=err).returncode
    w = watch.finish()
    lines = (a.out / f"{a.set}.jsonl").read_text().splitlines()
    rows = [json.loads(l) for l in lines if l.startswith("{")]
    total = next((l for l in lines if l.startswith("TOTAL ")), None)
    why = ([f"the set exited {rc}"] if rc else []) + judge(a.set, rows, total, pins, host, chosen)
    if w["default_changed"] or w["not_moved"]:
        why.append(f"the default namespace changed or namespaces were not moved: {w}")
    for x in why:
        print(f"FAIL: {x}"[:600])
    print(f"{a.set}: {len(rows)} rows, {total or 'no total'}, host {host}: {'FAILS' if why else 'every row as pinned'}")
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main())
