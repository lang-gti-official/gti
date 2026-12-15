"""Exercise the implicit call edge and the live flag on the verified drop."""
import os
from pathlib import Path
import re
import subprocess
import sys


def compare(name, steps, failure, site, message, *flags):
    observations = []
    for engine in ("interpreter", "aot"):
        output = Path(f"{name}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", *flags, "-o", output],
                             env=env, capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"macro-execution engine={engine} steps={steps} failure={failure} " in log, log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert len(re.findall(r"^macro-native request=\d+ calls=1 ", log, re.M)) == 1, log
            assert "macro-run " not in log and "macro-replay" not in log, log
        if failure:
            assert not output.exists() and message in log, log
            assert f"{site}: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == 7
        observations.append([line for line in log.splitlines()
                             if ": note:" in line or ": error[" in line or line.startswith("help:")])
    assert observations[0] == observations[1], observations


compare("depth", 44, 4, "main.gti:2:31", "call depth exceeded", "--constexpr-depth", "2")
compare("step", 43, 4, "main.gti:2:31", "execution-step limit", "--constexpr-steps", "60")
compare("ok", 57, 0, "", "", "--constexpr-depth", "3")
guard, main = Path("guard.gti"), Path("main.gti")
guard.write_text(guard.read_text().replace("guard{3}", "guard{-1}"))
compare("destructor", 59, 7, "guard.gti:6:63", "Division by zero")
# An earlier syntax failure stops evaluation before the failing destructor.
main.write_text(main.read_text().replace("{7}", "{7,8}"))
compare("first", 49, 5, "guard.gti:11:81", "bad execution")
