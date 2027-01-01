"""Execute typed reference projections and preserve permission diagnostics."""
from pathlib import Path
import os
import re
import subprocess
import sys

compiler = str(Path(sys.argv[1]).resolve())
timeout = 30 * max(1, float(os.environ.get("GTI_TEST_TIME_SCALE") or "1"))
for name in ("offset", "nested", "mutable"):
    for level in ("O0", "O3"):
        output = Path(name + "-" + level).resolve()
        result = subprocess.run([compiler, name + ".gti", "-" + level, "-o", str(output)],
                                text=True, capture_output=True, timeout=timeout)
        assert result.returncode == 0, (name, level, result.stderr)
        assert subprocess.run([str(output)], timeout=timeout).returncode == 0, name
for name, expected in (("readonly", "GTI-S2000"),
                       ("outside_unsafe", "GTI-S2055"),
                       ("const_receiver", "GTI-S2000")):
    result = subprocess.run([compiler, name + ".gti", "--emit-mir", "-o", name + ".mir"],
                            text=True, capture_output=True, timeout=timeout)
    errors = set(re.findall(r"error\[(GTI-[A-Z][0-9]+)\]", result.stderr))
    assert result.returncode == 65 and errors == {expected}, (name, result.stderr)
