"""Direct local conflicts must reach complete native judgment."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 30 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
native = dict(os.environ, GTI_NATIVE_BORROW_CHECK="1",
              GTI_COMPILER_VALIDATION="0", GTI_REGION_PROOF="1")

def compile(name, flags, env):
    return subprocess.run([compiler, name + ".gti", *flags], env=env,
                          capture_output=True, text=True, timeout=timeout)

for name in ("last_use", "branch_last_use", "field_disjoint"):
    for level in ("O0", "O3"):
        output = Path(name + "-" + level).resolve()
        result = compile(name, ["-" + level, "-o", str(output)], native)
        assert result.returncode == 0, (name, result.stderr)
        assert subprocess.run([str(output)], timeout=timeout).returncode == 0, name
for name in ("write", "exclusive_read", "branch_write", "loop_write", "field_write"):
    result = compile(name, ["--emit-mir", "-o", name + ".mir"], native)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode == 65 and errors == {"GTI-S2017"}, (name, result.stderr)
    assert "region-proof " in result.stderr and "verdict=rejected" in result.stderr, (name, result.stderr)
# These nearby lifetime/ancestry paths need refusal even if an earlier
# nondeferrable obligation prevents a complete native judgment.
for name in ("owner_move", "owner_drop", "derived_alias"):
    result = compile(name, ["--emit-mir", "-o", name + ".mir"], native)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode == 65 and errors == {"GTI-S2017"}, (name, result.stderr)
ordinary = compile("write", ["--emit-mir", "-o", "ordinary.mir"],
                   dict(native, GTI_NATIVE_BORROW_CHECK="0"))
assert ordinary.returncode == 65 and "GTI-S2017" in ordinary.stderr, ordinary.stderr
assert "region-proof " not in ordinary.stderr, ordinary.stderr
