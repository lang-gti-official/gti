"""Rebuild after a one-body edit and hold its per-body work to recorded bounds."""
import re
import subprocess
import sys

# The work this edit cost when the bounds were last lowered, plus about a
# quarter for differences between hosts. One body changed; no signature,
# layout or callee contract did. The target is therefore a handful of each
# count however large the program is: the edited body and whatever its
# changed facts reach. Lower a bound when a change reduces the work. Raising
# one needs its reason in the pull request.
BOUNDS = {
    "function bodies analysed": 486,  # measured 389
    "generic instance analyses": 199,  # measured 159
    "functions lowered to HIR": 178,  # measured 142
    "MIR bodies lowered": 348,  # measured 278
    "MIR program passes": 5,  # measured 4
    "MIR bodies checked": 785,  # measured 628
    "LLVM functions emitted": 201,  # measured 161
}

PATTERN = re.compile(
    r"gti: work: analysed (\d+) function bodies "
    r"\((\d+) generic instance analyses\); "
    r"lowered (\d+) functions to HIR; "
    r"lowered (\d+) MIR bodies in (\d+) program passes; "
    r"checked (\d+) MIR bodies; emitted (\d+) LLVM functions"
)

build = subprocess.run(
    [sys.argv[1], "build", "--verbose"], capture_output=True, text=True
)
if build.returncode != 0:
    sys.exit(build.stderr)
reports = PATTERN.findall(build.stderr)
if len(reports) != 1:
    sys.exit(f"expected one work report, found {len(reports)}")
bodies, instances, hir, mir, passes, checked, llvm = map(int, reports[0])
work = dict(zip(BOUNDS, (bodies, instances, hir, mir, passes, checked, llvm)))
if bodies == 0 or llvm == 0:
    sys.exit(f"the edit was not rebuilt: {work}")
over = {name: (count, BOUNDS[name]) for name, count in work.items()
        if count > BOUNDS[name]}
if over:
    sys.exit("\n".join(
        f"{name}: {count} exceeds the recorded bound {bound}"
        for name, (count, bound) in over.items()))
print("work within bounds:", ", ".join(f"{n} {c}" for n, c in work.items()))
