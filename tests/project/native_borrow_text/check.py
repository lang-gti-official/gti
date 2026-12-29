"""Exercise native text retention through execution and neighboring refusals."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 20 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
native = dict(os.environ, GTI_NATIVE_BORROW_CHECK="1", GTI_COMPILER_VALIDATION="0")
ordinary = dict(native, GTI_NATIVE_BORROW_CHECK="0")
positives = ("live", "forward", "last_use", "drop_live", "two_live", "branch_live")
negatives = ("clear", "move", "local_return", "forward_clear", "value_parameter",
             "drop_reads", "static", "two_first", "two_second", "indirect_mutation", "indirect_store")

def compile(name, options, environment):
    return subprocess.run([compiler, name + ".gti", *options],
                          capture_output=True, text=True, env=environment,
                          timeout=timeout)

baseline = compile("live", ["--emit-mir", "-o", "ordinary.mir"], ordinary)
assert baseline.returncode == 65 and "GTI-S2017" in baseline.stderr, baseline.stderr
for name in positives:
    for level in ("O0", "O3"):
        output = Path(name + "-" + level).resolve()
        result = compile(name, ["-" + level, "-o", str(output)], native)
        assert result.returncode == 0, (name, level, result.stderr)
        assert subprocess.run([str(output)], timeout=timeout).returncode == 0, name
for name in negatives:
    result = compile(name, ["--emit-mir", "-o", name + ".mir"], native)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode == 65 and errors and errors <= {
        "GTI-S2017", "GTI-S2045", "GTI-S2127",
        # The pointer's type cannot say that `set` keeps its second argument.
        *(["GTI-S2145"] if name == "indirect_store" else []),
    }, (name, result.returncode, result.stderr)
