"""The verifier's probe sets, and F's past-the-end family, in the charge
corpus (coordinator, 2026-12-20).

verifier_corpus.json holds each case of the named review/verifier/ probe
files as a charge program: the probe's prelude with its declarations
exported exactly as the verifier's harness (vharness.py) exports them, and
the probe's helper body unchanged. The probe's hand value is kept for the
record; the charge sweep compares the engines at every budget and needs no
value. Each source file's sha256 is recorded, so a probe that changes after
import is visible.

    python3 verifier_corpus.py VERIFIER_DIR F_DIR          # regenerate the JSON
    python3 verifier_corpus.py VERIFIER_DIR F_DIR --check  # the JSON matches

VERIFIER_DIR is review/verifier/; F_DIR is F's corpus directory
(f/replmv/final8/corpus: v57_past.py, v57b_past.py, v57c_past.py, the
TASK V57 family F handed over for the gate, same case shape).

Regenerating reads the probe files only. Each probe is run with a stub
`vharness` module whose main() records the case table instead of compiling.
"""
import hashlib, json, os, re, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).parent
DATA = HERE / "verifier_corpus.json"
# The coordinator's lists of 2026-12-20: the v55* and v56 sets, then the
# five the verifier asked for (it drops its own duplicate samples of them).
SETS = ["v55_unst", "v55b_addr", "v55c_null", "v55d_live", "v55e_arr", "v55f_mv", "v56_mv",
        "v13_names", "v13_min", "v53b_ref", "v51b_more", "v54b_swap"]
# F's index/past-the-end family (TASK V57), from F_DIR.
F_SETS = ["v57_past", "v57b_past", "v57c_past"]
# PROFILE=native only (verifier V58 G5, coordinator 2026-12-20): the
# verifier's own past-the-end sets, from VERIFIER_DIR, kept apart from the
# charge corpus ("native_programs") so the earlier profiles' corpus, plan
# and SAMPLED five do not change. Named <set>_<case> like the rest; a name
# that collides with any other program is renamed with a "_v" suffix.
NATIVE_SETS = ["v57v_past", "v57vb_past", "v57vc_past"]  # v57vc: verifier V58 approval, condition C3
STUB = ("import json, os\n"
        "def main(cs):\n"
        "    json.dump({n: list(c) for n, c in cs.items()}, open(os.environ['VOUT'], 'w'))\n")


def export(prelude: str) -> list[str]:
    # vharness.case: re.sub(r'(?m)^(class|enum|constexpr)', r'export \1', pre)
    return [re.sub(r"(?m)^(class|enum|constexpr)", r"export \1", prelude)]


def extract(vdir: Path, fdir: Path) -> dict:
    out = {"sources": {}, "programs": {}, "native_programs": {}}
    with tempfile.TemporaryDirectory() as t:
        (Path(t) / "vharness.py").write_text(STUB)
        for s, src in ([(s, vdir / f"{s}.py") for s in SETS] + [(s, fdir / f"{s}.py") for s in F_SETS]
                       + [(s, vdir / f"{s}.py") for s in NATIVE_SETS]):
            out["sources"][s] = hashlib.sha256(src.read_bytes()).hexdigest()
            vout = Path(t) / f"{s}.json"
            code = (f"import sys, runpy; sys.path[:0] = [{t!r}, {str(src.parent)!r}]; "
                    f"sys.argv = [{str(src)!r}, 'gti', 'tree']; "
                    f"runpy.run_path({str(src)!r}, run_name='__main__')")
            subprocess.run([sys.executable, "-B", "-c", code], check=True,
                           env=dict(os.environ, VOUT=str(vout), PYTHONDONTWRITEBYTECODE="1"))
            into = out["native_programs"] if s in NATIVE_SETS else out["programs"]
            for n, (pre, body, want) in json.loads(vout.read_text()).items():
                name = f"{s}_{n}"
                while name in out["programs"] or name in out["native_programs"]:
                    name += "_v"
                into[name] = {"decls": export(pre), "body": body, "value": want}
    return out


def load() -> dict:
    """{program: (decls, body)} in the recorded order."""
    d = json.loads(DATA.read_text())
    return {k: (v["decls"], v["body"]) for k, v in d["programs"].items()}


def load_native() -> dict:
    """PROFILE=native's extra programs (NATIVE_SETS), {program: (decls, body)}."""
    d = json.loads(DATA.read_text())
    return {k: (v["decls"], v["body"]) for k, v in d.get("native_programs", {}).items()}


if __name__ == "__main__":
    vdir, fdir = Path(sys.argv[1]), Path(sys.argv[2])
    new = json.dumps(extract(vdir, fdir), indent=1, sort_keys=False) + "\n"
    if "--check" in sys.argv:
        same = DATA.exists() and DATA.read_text() == new
        print("verifier corpus matches" if same else "verifier corpus DIFFERS from the probes")
        sys.exit(0 if same else 1)
    DATA.write_text(new)
    d = json.loads(new)
    print(f"{len(d['programs'])} charge programs and {len(d['native_programs'])} PROFILE=native programs "
          f"from {len(SETS) + len(F_SETS) + len(NATIVE_SETS)} probe files")
