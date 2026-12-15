"""Differential coverage for native local pointer resolution and frame exit."""
import os
from pathlib import Path
import subprocess
import sys

library = Path("library.gti")
original = library.read_text()
body = "mut int z=42; unsafe { return read(&z)==42; }"
write = "mut int n=41; unsafe { int* p=&n; *p=42; } return n==42;"


def compare(tag, code, steps, failure=0, *args):
    library.write_text(original.replace(body, code))
    diagnostics = []
    for engine in ("interpreter", "aot"):
        path = Path(f"{tag}-{engine}").resolve()
        env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
                   GTI_TRACE_MACRO_UNITS="1")
        run = subprocess.run([sys.argv[1], "main.gti", "-o", path, *args],
                             capture_output=True, text=True, env=env, timeout=30)
        log = run.stderr
        assert run.returncode == (65 if failure else 0), log
        assert f"steps={steps} failure={failure} sealed={int(not failure)}" in log, log
        if engine == "aot":
            assert log.count("macro-native ") == 1 and "macro-run " not in log, log
        if failure:
            assert not path.exists() and "Evaluation stopped here." in log, log
            if failure == 4:
                assert "Constant MIR execution-step limit exceeded." in log, log
            elif failure == 5:
                assert "could not be evaluated during compilation" in log, log
            else:
                assert "outside the procedural constant-execution profile" in log, log
        else:
            assert subprocess.run([path], timeout=5).returncode == 42
        diagnostics.append([s for s in log.splitlines() if ": error[" in s or ": note:" in s])
    assert diagnostics[0] == diagnostics[1], diagnostics


compare("write", write, 60)
compare("form", write, 16, 4, "--constexpr-steps", "36")
compare("null", "unsafe { int* p=nullptr; return *p==42; }", 18, 3)
compare("identity", "mut int n=3; unsafe { int* p=&n; return p==&n; }", 56)
compare("distinct", "mut int n=1; mut int m=1; unsafe { return &n != &m; }", 56)
compare("stale", "int* p=stale(); int* q=stale(); return read(p)==12;", 39, 3)
compare("stale-equality", "int* p=stale(); return p==p;", 25, 5)
compare("null-check", "int* p=stale(); return p!=nullptr;", 58)
compare("live", body, 60)
