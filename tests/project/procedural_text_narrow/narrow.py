"""Narrowing a text view (substr, remove_prefix, remove_suffix) changes its
range over immutable bytes: both macro engines charge the instruction, never
a step per byte of the result."""
import os
from pathlib import Path
import re
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "std::string_view v = \"hello world\"; std::string_view w = v.substr(6u64, 3u64); return w.size() == 3u64;"
record = os.environ.get("RECORD")


def compare(tag, code, steps, failure=0, *args):
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                             capture_output=True, text=True, env=env, timeout=60)
        log = run.stderr
        if record:
            print(tag, engine, re.findall(r"steps=\d+ failure=\d+", log)[:1], flush=True)
            continue
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            if failure == 4:
                assert "exceeded the compiler's bounded evaluation limit" in log, log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            elif failure == 6:
                assert "Integer overflow occurred" in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert record or diagnostics[0] == diagnostics[1], diagnostics



compare("substr", body, 115)
compare("substr-whole", "std::string_view v = \"hello world\"; std::string_view w = v.substr(0u64, 11u64); return w.size() == 11u64;", 112)
compare("substr-tail", "std::string_view v = \"hello world\"; std::string_view w = v.substr(6u64); return w.size() == 5u64;", 109)
compare("substr-empty", "std::string_view v = \"hello world\"; std::string_view w = v.substr(11u64, 0u64); return w.size() == 0u64;", 112)
compare("remove-prefix", "mut std::string_view v = \"hello world\"; v.remove_prefix(3u64); return v.size() == 8u64;", 82)
compare("remove-suffix", "mut std::string_view v = \"hello world\"; v.remove_suffix(3u64); return v.size() == 8u64;", 84)
compare("append", "std::string_view v = \"hello world\"; mut std::string s{}; s.append(v.substr(6u64, 3u64)); s.append(v.substr(0u64, 0u64)); return s.size() == 3u64;", 4148)
