"""Check indexed mutation, reference return, bulk charging and first failure."""
import os
from pathlib import Path
import subprocess
import sys


def compare(tag, steps, failure=0, limit=None):
    records = []
    for engine in ("interpreter", "aot"):
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        output = Path(f"{tag}-{engine}").resolve()
        flags = ["--constexpr-steps", str(limit)] if limit else []
        run = subprocess.run([sys.argv[1], "main.gti", "-o", output, *flags],
                             text=True, capture_output=True, env=env, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        assert "macro-replay" not in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not output.exists() and "main.gti:2:33: error[GTI-S2124]" in log, log
            stop = "main.gti:2:33" if tag == "bad-borrow" else "library.gti:6:8"
            assert f"{stop}: note: Evaluation stopped here." in log, log
        else:
            assert subprocess.run([output], timeout=5).returncode == 42
        records.append([line.replace(f"engine={engine}", "") for line in log.splitlines()
                        if line.startswith("macro-execution ") or ": error[" in line or ": note:" in line])
    assert records[0] == records[1], records


source = Path("library.gti")
original = source.read_text()
compare("success", 133)
compare("rebuild", 63, 4, 94)
source.write_text(original.replace("slots[1] = 42", "slots[4] = 42"))
compare("bad-borrow", 44, 5)
raw = original.replace("std::array<int, 4> slots{}", "int slots[4] = {}")
source.write_text(raw)
compare("local", 57)
compare("local-rebuild", 17, 4, 38)
source.write_text(raw.replace("slots[1] = 42", "slots[std::syntax::size(input) + 1u64] = 42"))
compare("one-past", 22, 5)
source.write_text(raw.replace("slots[1] = 42", "slots[int(std::syntax::size(input)) - 4] = 42"))
compare("negative", 23, 5)
source.write_text(Path("text.gti").read_text())
compare("text", 6124)
