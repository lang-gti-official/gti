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
    "function bodies analysed": 394,  # measured 315
    "generic instance analyses": 142,  # measured 113
    "functions lowered to HIR": 177,  # measured 141
    "MIR bodies lowered": 345,  # measured 276
    "MIR program passes": 4,  # measured 3
    "MIR bodies checked": 1024,  # measured 819
    "LLVM functions emitted": 201,  # measured 161
}
# With the toolchain's compiled standard library.
PRECOMPILED_BOUNDS = {
    "function bodies analysed": 309,  # measured 247
    "generic instance analyses": 63,  # measured 50
    "functions lowered to HIR": 102,  # measured 81
    "MIR bodies lowered": 253,  # measured 202
    "MIR program passes": 4,  # measured 2
    "MIR bodies checked": 540,  # measured 432
    "LLVM functions emitted": 100,  # measured 80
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
parts = dict(re.findall(r"^gti: work: (macro|constant|application) (.*)$",
                        build.stderr, re.M))
assert parts.keys() == {"macro", "constant", "application"}, build.stderr
work = dict(zip(BOUNDS, (bodies, instances, hir, mir, passes, checked, llvm)))
counts = {key: {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}
          for key, line in parts.items()}
for field, total in zip(("analysed", "generic", "hir", "mir", "passes", "checked"),
                        (bodies, instances, hir, mir, passes, checked)):
    assert sum(row[field] for row in counts.values()) == total, (field, counts)
assert counts["macro"]["prepared"] == counts["macro"]["images"] == 0, counts
if bodies == 0 or llvm == 0:
    sys.exit(f"the edit was not rebuilt: {work}")
precompiled = "precompiled standard-library functions" in build.stderr
bounds = PRECOMPILED_BOUNDS if precompiled else BOUNDS
over = {name: (count, bounds[name]) for name, count in work.items()
        if count > bounds[name]}
if over:
    sys.exit("\n".join(
        f"{name}: {count} exceeds the recorded bound {bound}"
        for name, (count, bound) in over.items()))
print("work within bounds:", ", ".join(f"{n} {c}" for n, c in work.items()))
