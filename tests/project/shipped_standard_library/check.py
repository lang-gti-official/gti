"""Run a program with the archives beside this compiler, if its build made them."""
from pathlib import Path
import re
import subprocess
import sys

gti = Path(sys.argv[1]).resolve()
for profile in ("dev", "release"):
    if not list(gti.parent.glob(f"precompiled-stdlib/packages/*/{profile}/std.gtilib")):
        continue
    result = subprocess.run([gti, "run", "--profile", profile, "--verbose"], capture_output=True, text=True)
    log = result.stdout + result.stderr
    assert result.returncode == 42, (profile, result.returncode, log)
    assert "did not use the precompiled standard library" not in log, (profile, log)
    assert re.search(r"[1-9]\d* precompiled standard-library functions", log), (profile, log)
