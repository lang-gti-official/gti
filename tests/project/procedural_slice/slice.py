"""Verify a narrowed view at the worker boundary and in the caller."""
import os
from pathlib import Path
import re
import subprocess
import sys

source = Path("view.gti")
library = Path("slice.gti")


def check(case, steps, expected=None, limit=None, problem=None):
    reports = []
    for engine in ("interpreter", "aot"):
        output = Path(f"{case}-{engine}").resolve()
        command = [sys.argv[1], source, "-o", output]
        if limit:
            command += ["--constexpr-steps", str(limit)]
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
                   GTI_MACRO_DISABLE_REPLAY="1")
        run = subprocess.run(command, env=env, text=True, capture_output=True, timeout=30)
        log = run.stderr
        assert f"macro-execution engine={engine} steps={steps} " in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
            assert "macro-replay" not in log, log
        if expected is not None:
            assert run.returncode == 0, log
            assert subprocess.run([output], timeout=5).returncode == expected
        else:
            assert run.returncode == 65 and not output.exists() and problem in log, log
        reports.append([re.sub(r"engine=\w+", "", line) for line in log.splitlines()
                        if line.startswith("macro-execution ") or ": error[" in line
                        or ": note:" in line])
    assert reports[0] == reports[1], reports


check("first", 123, expected=23)
source.write_text(source.read_text().replace("1234", "1456"))
check("second", 123, expected=45)
check("refused", 79, limit=104, problem="failure=4 function=3 block=11 instruction=26")
check("paid", 82, limit=105, problem="failure=4 function=3 block=11 instruction=27")
library.write_text(library.read_text().replace(".substr(1u64,", ".substr(6u64,"))
check("past-end", 63, problem="Defined failure: index_out_of_bounds.")
