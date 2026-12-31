"""Run a program with the archives beside this compiler, if its build made them.

The new borrow checker proves every body again and publishes no function of a
package. An archive that it built is therefore empty, and the program compiles
the library from source. Only an archive that the earlier checker built has
functions, and only that checker binds them. What an archive holds says which
of the two built it: a compiler refuses the other's for its configuration, so an
empty one of the earlier checker fails here. The test builds no archive itself,
because one takes ten seconds. precompiled_standard_library binds the functions
of a small one in either case.
"""
import os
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
    earlier = b"__gtilib_module_v1_" in archive.read_bytes()
    env = dict(os.environ, GTI_NATIVE_BORROW_CHECK="0" if earlier else "1")
    result = subprocess.run([gti, "run", "--profile", profile, "--verbose"], capture_output=True, text=True, env=env)
    log = result.stdout + result.stderr
    assert result.returncode == 42, (profile, result.returncode, log)
    if earlier:
        assert "did not use the precompiled standard library" not in log, (profile, log)
        assert re.search(r"[1-9]\d* precompiled standard-library functions", log), (profile, log)
    else:
        assert re.search(re.escape(EMPTY) + r"$|" + re.escape(EMPTY) + ";", log, re.M), (profile, log)
        assert "precompiled standard-library functions" not in log, (profile, log)
