"""Text constructed by native helpers crosses both sides of a file query."""
import os
from pathlib import Path
import subprocess
import sys


def compare(tag, cost, expected, observations, limit=None):
    diagnostics = []
    for engine in ("interpreter", "aot"):
        output = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_TRACE_MACRO_UNITS="1",
                   GTI_MACRO_DISABLE_REPLAY="1")
        args = ["--constexpr-steps", str(limit)] if limit else []
        run = subprocess.run([sys.argv[1], "main.gti", "-o", output, *args], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if limit else 0), log
        assert f"steps={cost} failure={4 if limit else 0} sealed={0 if limit else 1}" in log, log
        if limit:
            assert not output.exists()
            assert "Constant MIR execution-step limit exceeded." in log, log
            assert "main.gti:3:44: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == expected
        assert "macro-replay" not in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
            assert f"queries={1 + observations} observations={observations} " in log, log
        diagnostics.append([line for line in log.splitlines()
                            if ": error[" in line or ": note:" in line])
    assert diagnostics[0] == diagnostics[1], diagnostics


compare("absent", 3353, 7, 1)
Path("mode.txt").write_text("green")
compare("green", 6627, 42, 1)
Path("mode.txt").write_text("black")
compare("edited", 6627, 7, 1)
compare("path-budget", 2894, None, 0, 2938)
compare("literal-budget", 5927, None, 1, 5975)
