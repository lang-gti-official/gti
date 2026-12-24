"""Compare successful and rejected recursive calls, including depth recovery."""
import os
from pathlib import Path
import re
import subprocess
import sys

for depth, steps, callee in [(64, 823, 3), (81, 1044, 2), (82, 1324, 0)]:
    diagnostics = []
    for engine in ("interpreter", "aot"):
        output = Path(f"count-{engine}-{depth}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", output,
                              "--constexpr-depth", str(depth)], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        if callee:
            assert run.returncode == 65 and not output.exists(), log
            assert "The constexpr call depth exceeded the compiler limit." in log, log
            assert f"failure=4 function={callee} block=1 instruction=0" in log, log
        else:
            assert run.returncode == 0, log
            assert subprocess.run([output], timeout=5).returncode == 42
        assert f"macro-execution engine={engine} steps={steps} " in log, log
        if engine == "aot":
            assert re.search(r"^macro-native request=\d+ calls=1 ", log, re.M), log
            assert "macro-run " not in log and "macro-replay" not in log, log
        diagnostics.append([line for line in log.splitlines() if ": error[" in line
                            or ": note:" in line or line.startswith("help:")])
    assert diagnostics[0] == diagnostics[1], diagnostics


# A signature-only edge fails at the call, after its inputs but before
# entering the unavailable body. The untaken branch must remain executable.
source = Path("conditional.gti")
for taken in (False, True):
    if taken:
        source.write_text(source.read_text().replace("{42}", "{42,0}"))
    for engine in ("interpreter", "aot"):
        output = Path(f"conditional-{taken}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], source, "-o", output], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert "macro-restriction unavailable-function" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if taken:
            assert run.returncode == 65 and not output.exists(), log
            assert "steps=15 failure=13 function=2 block=2 instruction=5" in log, log
            assert "error[GTI-S2124]: 'forbidden' is not constexpr." in log, log
            assert "runtime.gti:5:31: note: Evaluation stopped here." in log, log
        else:
            assert run.returncode == 0 and "steps=46 failure=0" in log, log
            assert subprocess.run([output], timeout=5).returncode == 42
