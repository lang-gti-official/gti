"""Verify the package query boundary through independent compiler processes."""

import os
from pathlib import Path
import re
import subprocess
import sys

for engine in ("interpreter", "aot"):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
               GTI_MACRO_DISABLE_REPLAY="1")
    output = Path("program-" + engine).resolve()
    run = subprocess.run([sys.argv[1], "main.gti", "-o", output], env=env,
                         capture_output=True, text=True, timeout=30)
    log = run.stderr
    assert run.returncode == 0, log
    assert subprocess.run([output], timeout=5).returncode == 42
    assert f"macro-execution engine={engine} steps=40 failure=0" in log, log
    assert "macro-replay" not in log, log
    if engine == "aot":
        ids = re.findall(r"^macro-input request=(\d+) queries=2 observations=0 ", log, re.M)
        assert len(ids) == 1 and f"macro-native request={ids[0]} calls=1 " in log, log
        assert "macro-run " not in log, log
    else:
        assert "macro-run " in log and "macro-input " not in log, log
