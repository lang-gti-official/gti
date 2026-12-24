"""Differential coverage for a call whose receiver is a member of a pointer's
element referent: both engines charge the referent's path once."""
import os
from pathlib import Path
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut int z=42; unsafe { return read(&z)==42; }"
write = "mut int n=41; unsafe { int* p=&n; *p=42; } return n==42;"


def compare(tag, code, steps, failure=0, *args):
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                             capture_output=True, text=True, env=env, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            if failure == 4:
                # The evaluator words the limit by where it falls; both
                # engines' diagnostics are compared below.
                assert ("Constant MIR execution-step limit exceeded." in log or
                        "Procedural constexpr-steps limit exceeded." in log), log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            elif failure == 1:
                assert "Constant destruction requires an available source body." in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert diagnostics[0] == diagnostics[1], diagnostics


# Through p->e the receiver of an operator is a member of an array element
# that p designates; the other operand is the same member, another element's
# member through a second pointer, a part of the same element, or the member
# reached directly from the array.
original = original.replace("constexpr int* stale", "class Oe { public: mut int v = 7; constexpr Oe() {} constexpr bool operator==(Oe& o) { return this.v == o.v; } constexpr int operator-(Oe& o) { return this.v - o.v; } };\nclass Oa { public: mut Oe e{}; mut Oe[2] f = {Oe(), Oe()}; constexpr Oa() {} };\nconstexpr int* stale")
compare("operator-element-same", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; return p->e == p->e; }", 209)
compare("operator-element-two", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; mut Oa* q=&k[0]; return p->e == q->e; }", 216)
compare("operator-element-part", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[0]; return p->e - p->f[1] == 0; }", 227)
compare("operator-element-one", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; return p->e == k[0].e; }", 213)

# The receiver is an element of an array member below the referent (p->f[i]):
# a constant index, a variable one, and indexes below and past the array,
# which fail at the receiver's index check.
compare("operator-index-lt", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[1]; mut Oa* q=&k[0]; return p->f[0] - q->e == 0; }", 234)
compare("operator-index-same", "mut Oa[2] k = {Oa(), Oa()}; unsafe { mut Oa* p=&k[0]; return p->f[1] == p->e; }", 223)
compare("operator-index-var", "mut Oa[2] k = {Oa(), Oa()}; mut int j = 1; unsafe { mut Oa* p=&k[1]; return p->f[j] == k[0].f[0]; }", 244)
compare("operator-index-neg", "mut Oa[2] k = {Oa(), Oa()}; mut int j = -1; unsafe { mut Oa* p=&k[1]; return p->f[j] == p->e; }", 147, 5)
compare("operator-index-past", "mut Oa[2] k = {Oa(), Oa()}; mut int j = 2; unsafe { mut Oa* p=&k[1]; return p->f[j] == p->e; }", 148, 5)
