"""Exercise public numeric helpers and the consuming expected.value() path."""
import os
from pathlib import Path
import subprocess
import sys

library = Path("arithmetic.gti")
for overflow in (False, True):
    if overflow:
        library.write_text(library.read_text().replace("int8_t(7)", "int8_t(70)"))
    for engine in ("interpreter", "aot"):
        output = Path(f"example-{engine}-{overflow}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "numeric.gti", "-o", output], env=env,
                             capture_output=True, text=True, timeout=30)
        log = run.stderr
        assert "macro-restriction " not in log, log
        assert log.count("macro-execution ") == 1 and "macro-replay" not in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if overflow:
            assert run.returncode == 65 and not output.exists(), log
            assert "steps=256 failure=12 function=2 block=37 instruction=66" in log, log
            assert "The value of an expected holding an error was accessed." in log, log
            assert "arithmetic.gti:12:53: note: Evaluation stopped here." in log, log
        else:
            assert run.returncode == 0 and "steps=272 failure=0 sealed=1" in log, log
            assert subprocess.run([output], timeout=5).returncode == 42
