"""Exercise native erasure without observer callbacks or ignored diagnostics."""
import os
from pathlib import Path
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 30 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
environment = dict(os.environ, GTI_NATIVE_BORROW_CHECK="1", GTI_COMPILER_VALIDATION="0")
positives = ("span_live", "restore_read", "restore_mut", "restore_shared", "own_read_live")
negative_codes = {
    "span_clear": "GTI-S2017", "span_move": "GTI-S2017",
    "span_expiry": "GTI-S2017", "erase_readonly": "GTI-S2017",
    "kept_return": "GTI-S2017", "shared_to_mut": "GTI-S2017",
    "own_read_mutated": "GTI-S2017", "own_read_expired": "GTI-S2017",
    "restore_stored": "GTI-S2145", "restore_interior": "GTI-S2145",
    "destroy_reinitialize": "GTI-S2145",
}
for name in positives:
    for level in ("O0", "O3"):
        output = Path(name + "-" + level).resolve()
        result = subprocess.run([compiler, name + ".gti", "-" + level, "-o", str(output)],
                                env=environment, capture_output=True, text=True, timeout=timeout)
        assert result.returncode == 0, (name, level, result.stderr)
        assert subprocess.run([str(output)], timeout=timeout).returncode == 0, name
for name, expected in negative_codes.items():
    result = subprocess.run([compiler, name + ".gti", "--emit-mir", "-o", name + ".mir"],
                            env=environment, capture_output=True, text=True, timeout=timeout)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode == 65 and errors == {expected}, (name, result.stderr)
