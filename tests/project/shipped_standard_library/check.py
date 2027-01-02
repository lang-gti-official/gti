"""Run a program with the archives beside this compiler, if its build made them.

The borrow checker proves every body again and publishes no function of a
package. An archive is therefore empty, and the program compiles the library
from source. The test builds no archive itself, because one takes ten seconds.
"""
from pathlib import Path
import re
import subprocess
import sys

EMPTY = "did not use the precompiled standard library: its archive holds no usable functions"

gti = Path(sys.argv[1]).resolve()
for profile in ("dev", "release"):
    archives = list(gti.parent.glob(f"precompiled-stdlib/packages/*/{profile}/std.gtilib"))
    if not archives:
        continue
    archive, = archives
    assert b"__gtilib_module_v1_" not in archive.read_bytes(), archive
    result = subprocess.run([gti, "run", "--profile", profile, "--verbose"], capture_output=True, text=True)
    log = result.stdout + result.stderr
    assert result.returncode == 42, (profile, result.returncode, log)
    assert re.search(re.escape(EMPTY) + r"$|" + re.escape(EMPTY) + ";", log, re.M), (profile, log)
    assert "precompiled standard-library functions" not in log, (profile, log)
