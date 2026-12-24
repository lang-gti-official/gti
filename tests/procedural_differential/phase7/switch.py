#!/usr/bin/env python3
"""RFC 0020 Phase 7, B task 5: engine-switch cases on two compilers. A counted part of the final run (exit 1 if any case fails).

    switch.py GTI CHECK_PY OUT [--old-texts] [--cases switched,records,refused,detached]

Runs S's tests/project/macro_engine_switch/check.py, case by case, each in its own
fresh directory under OUT, with a fresh 64-hex namespace (check.py's own).
check.py is run from a copy in which every shutil.rmtree of a variable path
becomes a move to removed/ (B's charter); nothing else changes.

--old-texts: for a compiler before N's commit 2, the refusal text check.py
expects ("The native macro engine does not support procedural macro 'M': X") is
replaced in the copy by that compiler's own text ("This constexpr call requires
the verified MIR execution profile. Forced AOT macro execution failed: X"), so a
failure there is the reuse, not the wording.

Each case: exit status, seconds, the assertion that failed (if any), and the
last 60 lines of its output, in OUT/<case>.txt; a summary in OUT/summary.txt.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "phase6"))
from project import REMOVED  # noqa: E402  P6_REMOVED, else the SSD folder, else ~/rfc-0020-removed (as every tool)
MOVE = '''
def _set_aside(path, ignore_errors=False):
    import time as _t, shutil as _s
    from pathlib import Path as _P
    path = _P(path)
    if not path.exists():
        return
    target = _P("%s") / "switch-py" / f"{_t.time_ns()}-{path.name}"
    target.parent.mkdir(parents=True, exist_ok=True)
    _s.move(str(path), str(target))
''' % REMOVED
CASES = {"switched": ["switched"], "records": ["records", "interpreter", "aot"],
         "refused": ["refused"], "detached": ["detached"],
         # Cases added to S's check.py after a50a959de (the tied commit has them).
         "failed": ["failed"], "limits": ["limits"], "nested": ["nested"]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("gti", type=Path)
    ap.add_argument("check", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--old-texts", action="store_true")
    ap.add_argument("--cases", default=",".join(CASES))
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    text = a.check.read_text()
    n = text.count("shutil.rmtree(")
    text = text.replace("shutil.rmtree(", "_set_aside(")
    text = text.replace("\ngti = os.path.abspath", MOVE + "\ngti = os.path.abspath", 1)
    if a.old_texts:
        old = ('"error[GTI-S2124]: This constexpr call requires the verified MIR execution profile. '
               'Forced AOT macro execution failed: procedural host: unsupported text producer%.0s"')
        text, k = re.subn(r'^REFUSAL = .*$', lambda _: "REFUSAL = " + old + "  # the name is not in the old text", text, flags=re.M)
        assert k == 1
    copy = a.out / "check.py"
    copy.write_text(text)
    digest = hashlib.sha256(a.gti.read_bytes()).hexdigest()
    lines = [f"gti {a.gti} sha256 {digest}", f"check.py {a.check} sha256 {hashlib.sha256(a.check.read_bytes()).hexdigest()}"
             f" ({n} rmtree calls made moves){'; old refusal text' if a.old_texts else ''}"]
    for case in a.cases.split(","):
        work = a.out / case
        work.mkdir(exist_ok=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith(("GTI_MACRO", "GTI_NATIVE"))}
        started = time.monotonic()
        p = subprocess.run([sys.executable, str(copy), str(a.gti), *CASES[case]], cwd=work, env=env,
                           capture_output=True, text=True, timeout=2400)
        seconds = time.monotonic() - started
        out = p.stdout + p.stderr
        failed = re.findall(r"^(AssertionError.*|\w+Error: .*)$", out, re.M)
        where = re.findall(r'File ".*check.py", line (\d+), in (\w+)', out)
        (a.out / f"{case}.txt").write_text(out)
        verdict = "PASS" if p.returncode == 0 else "FAIL"
        line = f"{case}: {verdict} rc={p.returncode} {seconds:.0f}s"
        if p.returncode:
            line += f" at {where[-1] if where else '?'}: {(failed[-1] if failed else out.strip().splitlines()[-1:])!s:.300}"
        lines.append(line)
        print(line, flush=True)
    failed = [l for l in lines[2:] if " PASS " not in l]
    lines.append(f"switch cases: {len(lines) - 2 - len(failed)} of {len(lines) - 2} pass")
    print(lines[-1], flush=True)
    (a.out / "summary.txt").write_text("\n".join(lines) + "\n")
    return 1 if failed else 0  # a counted part (P7-TOOLS): any case that fails fails the part


if __name__ == "__main__":
    sys.exit(main())
