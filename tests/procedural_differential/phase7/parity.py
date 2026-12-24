#!/usr/bin/env python3
"""RFC 0020 Phase 7: the slow tier's parity parts as a counted part of the
final run (P7-TOOLS, the verifier's R-3).

    parity.py PREFIX TREE OUT [--jobs J] [--sample]

Runs `gti-test --root tests/slow procedural_ordinary_parity` from TREE (the
product's own tree) with PREFIX's gti-test, gti and gti_lsp, the macro engine
unset (native, the default), in a private namespace. --list must name exactly
the 13 parity parts of the tied tree and every one must PASS (a skip is a
failure); the default namespace must stay untouched. --sample runs the first
part only, a rehearsal. Exit 1 otherwise.
"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "phase6"))
import phase5_tests as T  # noqa: E402  (gti_test: list, run, every one PASS)
import project as P  # noqa: E402

# gti-test --root tests/slow procedural_ordinary_parity --list on the tied tree d25bf8862.
PARTS = 13


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("prefix", type=Path)
    ap.add_argument("tree", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--sample", action="store_true")
    a = ap.parse_args()
    a.out.mkdir(parents=True)
    for k in [k for k in os.environ if k.startswith(("GTI_NATIVE_MACRO", "GTI_MACRO_ENGINE"))]:
        del os.environ[k]
    watch = P.Watch()
    try:
        ns = P.new_namespace("parity")
        selectors = ["--root", "tests/slow",
                     "procedural_ordinary_parity/" if a.sample else "procedural_ordinary_parity"]
        why = T.gti_test(a.prefix, a.tree, selectors, a.out, a.jobs, "parity",
                         {"GTI_MACRO_CACHE_NAMESPACE": ns}, None if a.sample else PARTS)
    finally:
        P.retire_mine()
    w = watch.finish()
    if w["default_changed"] or w["not_moved"]:
        why.append(f"the default namespace changed or namespaces were not moved: {w['not_moved']}")
    for x in why:
        print(f"FAIL: {x}"[:900])
    print(f"parity parts: {'FAILS' if why else 'every part PASS'}")
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main())
